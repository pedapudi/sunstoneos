"""Lower static ONNX dataflow to existing SunstoneOS queue edges."""
from collections import Counter
import json
import math
import struct
import subprocess
from tempfile import TemporaryDirectory
from pathlib import Path

from graph_pack import PAGE, inspect, pack


def stages(graph, formats):
    # Do not erase an observable value or move an intermediate rounding point.
    uses = Counter(x for n in graph.node for x in n.input)
    uses.update(v.name for v in graph.output)
    i = 0
    while i < len(graph.node):
        node = graph.node[i]
        if len(node.output) != 1:
            raise ValueError(f'expected a single result from {node.op_type}')
        x = node.output[0]
        i += 1
        if node.op_type == 'MatMul' and i < len(graph.node) and uses[x] == 1:
            relu = graph.node[i]
            if (relu.op_type == 'Relu' and list(relu.input) == [x]
                    and formats[relu.output[0]] == formats[x]):
                yield [node, relu]
                i += 1
                continue
        yield [node]


def compile_sequence(model, formats, compiler, directory):
    from onnx import helper
    from import_onnx import checked_graph, compile_args

    if directory.exists():
        raise ValueError('choose a new sequence directory')
    graph = checked_graph(model, infer=True)
    constants = {t.name: t for t in graph.initializer}
    inputs = {v.name: [] for v in graph.input}
    if constants.keys() & inputs.keys():
        raise ValueError('overridable initializers are unsupported')
    values = {v.name: v for v in (*graph.input, *graph.value_info, *graph.output)}
    names = list(inputs) + [x for n in graph.node for x in n.output]
    if not graph.node or any(x not in values for x in names):
        raise ValueError('expected statically inferred sequence tensors')
    parts = formats.split(',')
    if len(parts) != len(names):
        raise ValueError('expected a format for each tensor in order ' + ', '.join(names))
    dtype = dict(zip(names, parts))
    produced, edges, payloads = {}, [], []
    for slot, nodes in enumerate(stages(graph, dtype)):
        args = [x for x in nodes[0].input if x]
        operands = [x for x in args if x not in constants]
        y = nodes[-1].output[0]
        for port, x in enumerate(operands):
            if x in inputs:
                inputs[x].append([slot, port])
            else:
                edges.append([produced[x], 0, slot, port])
        # Runtime operands may repeat, but ONNX graph parameters must be unique.
        # Give each external port a separate binding. Device buffers within
        # one graph cannot alias, so one internal edge cannot feed both ports.
        part = helper.make_graph(nodes, y, [values[x] for x in operands], [values[y]],
                                 [constants[x] for x in dict.fromkeys(args) if x in constants])
        if len(set(operands)) < len(operands):
            if len(operands) != 2 or operands[0] not in inputs:
                raise ValueError('duplicate internal operand needs two disjoint device buffers')
            alias = operands[0] + '_copy'
            while alias in values or alias in constants:
                alias += '_'
            part.input[1].name = part.node[0].input[1] = alias
        fragment = helper.make_model(part, ir_version=model.ir_version, opset_imports=model.opset_import)
        cmd, data = compile_args(fragment, ','.join(dtype[x] for x in operands + [y]))
        payloads.append(subprocess.check_output([compiler, *cmd], input=data))
        produced[y] = slot

    if any(v.name not in produced for v in graph.output):
        raise ValueError('sequence outputs must come from a compiled stage')
    outputs = {v.name: [produced[y.name], 0] for v, y in zip(model.graph.output, graph.output)}
    # The queue accepts binary16 and signed 16-bit fixed point on these paths.
    sizes = {x: 2 * math.prod(d.dim_value for d in values[x].type.tensor_type.shape.dim)
             for x in inputs}
    plan = dict(inputs=inputs, input_bytes=sizes, outputs=outputs, edges=edges)
    count = len(payloads)
    with TemporaryDirectory(dir=directory.parent) as tmp:
        root = Path(tmp)
        path = root / 'models.region'
        path.write_bytes(pack(count, payloads))
        sizes = inspect(compiler, path)
        npu = dict(slots=count, graphs=count, links=len(edges), sequences=int(count > 1), in_flight=2)
        for key in ('graph_bytes', 'tensor_bytes'):
            npu[key] = -(-sizes[key] // PAGE) * PAGE
        for name, content in [('npu', npu), ('plan', plan)]:
            (root / (name + '.json')).write_text(json.dumps(content, indent=2) + '\n')
        if edges:
            rows = ''.join('    {' + ', '.join(map(str, edge)) + '},\n' for edge in edges)
            (root / 'edges.c').write_text(
                '#include "sunstone_npu_queue.h"\n'
                'static const struct ss_npu_queue_edge edges[] = {\n' + rows + '};\n'
                'const struct ss_npu_queue_edges ss_npu_queue_edges = {edges, sizeof edges / sizeof *edges};\n')
        root.rename(directory)


def emulate(directory, compiler, inputs):
    """Run the emitted pack with raw input bytes by ONNX name, returning named output bytes."""
    plan = json.loads((directory / 'plan.json').read_text())
    path = directory / 'models.region'
    count = inspect(compiler, path)['registrations']
    region = path.read_bytes()
    ports = [{} for _ in range(count)]

    def bind(slot, port, value):
        if not 0 <= slot < count or port < 0 or port in ports[slot]:
            raise ValueError('invalid or duplicate input binding')
        ports[slot][port] = value

    for name, destinations in plan['inputs'].items():
        if name not in inputs or memoryview(inputs[name]).nbytes != plan['input_bytes'][name]:
            raise ValueError(f'expected {plan["input_bytes"][name]} bytes for {name!r}')
        for slot, port in destinations:
            bind(slot, port, bytes(inputs[name]))
    for src, output, dst, port in plan['edges']:
        if output or not 0 <= src < dst:
            raise ValueError('expected a forward link from output 0')
        bind(dst, port, src)
    results = []
    with TemporaryDirectory() as tmp:
        graph = Path(tmp) / 'stage.nb'
        for slot, args in enumerate(ports):
            offset, size = struct.unpack_from('<QQ', region, 16 + slot * 16)
            if not size or set(args) != set(range(len(args))):
                raise ValueError('expected one complete graph with contiguous input ports per stage')
            graph.write_bytes(region[offset:offset + size])
            data = b''.join(results[x] if isinstance(x, int) else x for _, x in sorted(args.items()))
            results.append(subprocess.check_output([compiler, 'emulate', graph], input=data))
    if any(port or not 0 <= slot < count for slot, port in plan['outputs'].values()):
        raise ValueError('expected a stage output at port 0')
    return {name: results[slot] for name, (slot, _) in plan['outputs'].items()}
