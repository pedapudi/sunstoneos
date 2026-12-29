"""Lower static ONNX dataflow to existing SunstoneOS queue edges."""
from collections import Counter
import json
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
    import onnx
    from onnx import helper
    from import_onnx import _canonical_graph, checked_graph, compile_args

    if directory.exists():
        raise ValueError('choose a new sequence directory')
    checked_graph(model)
    # Inference fills in internal values, including outputs of removed aliases.
    graph = _canonical_graph(onnx.shape_inference.infer_shapes(model, strict_mode=True).graph)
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
        part = helper.make_graph(nodes, y, [values[x] for x in operands], [values[y]],
                                 [constants[x] for x in dict.fromkeys(args) if x in constants])
        fragment = helper.make_model(part, ir_version=model.ir_version, opset_imports=model.opset_import)
        cmd, data = compile_args(fragment, ','.join(dtype[x] for x in operands + [y]))
        payloads.append(subprocess.check_output([compiler, *cmd], input=data))
        produced[y] = slot

    if any(v.name not in produced for v in graph.output):
        raise ValueError('sequence outputs must come from a compiled stage')
    outputs = {v.name: [produced[y.name], 0] for v, y in zip(model.graph.output, graph.output)}
    plan = dict(inputs=inputs, outputs=outputs, edges=edges)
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
        root.rename(directory)


def emulate(directory, compiler, inputs):
    """Run the emitted pack with raw input bytes by ONNX name, returning named output bytes."""
    plan = json.loads((directory / 'plan.json').read_text())
    path = directory / 'models.region'
    count = inspect(compiler, path)['registrations']
    region = path.read_bytes()
    ports = [{} for _ in range(count)]
    for name, destinations in plan['inputs'].items():
        for slot, port in destinations:
            ports[slot][port] = bytes(inputs[name])
    results = []
    for src, _, dst, port in plan['edges']:
        ports[dst][port] = src
    with TemporaryDirectory() as tmp:
        graph = Path(tmp) / 'stage.nb'
        for slot, args in enumerate(ports):
            offset, size = struct.unpack_from('<QQ', region, 16 + slot * 16)
            graph.write_bytes(region[offset:offset + size])
            data = b''.join(results[x] if isinstance(x, int) else x for _, x in sorted(args.items()))
            results.append(subprocess.check_output([compiler, 'emulate', graph], input=data))
    return {name: results[slot] for name, (slot, _) in plan['outputs'].items()}
