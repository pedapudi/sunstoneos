"""Lower static ONNX dataflow to existing SunstoneOS queue edges."""
from collections import Counter
import json
import struct
import subprocess
from tempfile import TemporaryDirectory
from pathlib import Path

from graph_pack import PAGE, inspect, pack, sections_of
from vision import Vision


def stages(graph, formats):
    # Do not erase an observable value or move an intermediate rounding point.
    uses = Counter(x for n in graph.node for x in n.input)
    uses.update(v.name for v in graph.output)
    constants = {t.name for t in graph.initializer}
    i = 0
    while i < len(graph.node):
        node = graph.node[i]
        if len(node.output) != 1:
            raise ValueError(f'expected a single result from {node.op_type}')
        x = node.output[0]
        i += 1
        if formats is None:
            group = [node]
            if node.op_type in ('Flatten', 'Transpose') and uses[x] == 1 and i < len(graph.node):
                product = graph.node[i]
                if ((node.op_type == 'Flatten' and product.op_type in ('Gemm', 'MatMul')
                     and product.input[0] == x and product.input[1] in constants)
                    or (node.op_type == 'Transpose' and node.input[0] in constants
                        and product.op_type == 'MatMul' and product.input[1] == x)):
                    group.append(product)
                    i += 1
                    node, x = product, product.output[0]
            if i < len(graph.node) and uses[x] == 1:
                after = graph.node[i]
                if ((node.op_type == 'Conv' and after.op_type == 'Relu' and after.input[0] == x)
                        or (node.op_type == 'MatMul' and (node.input[1] in constants or len(group) == 2)
                            and after.op_type == 'Add' and x in after.input
                            and any(name in constants for name in after.input))):
                    group.append(after)
                    i += 1
            yield group
            continue
        if node.op_type == 'MatMul' and i < len(graph.node) and uses[x] == 1:
            relu = graph.node[i]
            if (relu.op_type == 'Relu' and list(relu.input) == [x]
                    and formats[relu.output[0]] == formats[x]):
                yield [node, relu]
                i += 1
                continue
        yield [node]


def _samples(path, inputs):
    import numpy as np

    data = np.load(path, allow_pickle=False)
    if isinstance(data, np.ndarray):
        if len(inputs) != 1:
            raise ValueError('supply an .npz archive keyed by ONNX input name')
        arrays = {next(iter(inputs)): data}
    else:
        with data:
            if set(data.files) != set(inputs):
                raise ValueError('expected one calibration array per input')
            arrays = {name: data[name] for name in inputs}
    if any(x.dtype != np.float32 or not x.size or not np.isfinite(x).all() for x in arrays.values()):
        raise ValueError('expected finite float32 calibration samples')
    return arrays


def _calibrated(fragment, operands, samples, positions):
    import numpy as np
    from import_onnx import compile_args
    from quantize import fraction

    graph = fragment.graph
    op = graph.node[0].op_type
    y = graph.output[0].name
    if not operands:
        raise ValueError('expected a runtime operand')
    if op in ('Flatten', 'Conv'):
        # UINT8 saturation at zero implements a private ReLU when calibration
        # uses only the nonnegative part of the convolution output.
        relu = op == 'Conv' and len(graph.node) == 2
        if relu:
            graph.node[0].output[0] = y
            del graph.node[1]
        return compile_args(fragment, None, calibration=samples, relu=relu)
    for x in operands:
        if x not in positions:
            positions[x] = fraction(samples[x])
    if op in ('Gemm', 'Transpose') or (op == 'MatMul' and len(operands) == 1):
        return compile_args(fragment, None, calibration=samples, positions=positions)
    if op == 'Relu':
        x = operands[0]
        samples[y] = np.maximum(samples[x], 0)
        positions[y] = positions[x]
    elif op in ('MatMul', 'Mul') and len(operands) == 2:
        a, b = operands
        left, right = samples[a], samples[b]
        # Calibration concatenates examples along axis zero. Restore their
        # boundaries before broadcasting, keeping the sample axis outermost
        # even when ONNX right-aligns operands of different ranks.
        rank = max(left.ndim, right.ndim)
        rows = [v.type.tensor_type.shape.dim[0].dim_value for v in graph.input]

        def examples(data, count):
            if not count or len(data) % count:
                raise ValueError(f'{op} calibration needs complete tensors')
            padding = (1,) * (rank - data.ndim)
            return data.reshape(-1, *padding, count, *data.shape[1:])

        with np.errstate(over='raise', invalid='raise'):
            operation = np.matmul if op == 'MatMul' else np.multiply
            # Independent rows need no complete batch when paired one to
            # one or multiplied by a single shared matrix.
            paired = (left.ndim == right.ndim and rows[0] == rows[1] and len(left) == len(right)
                      and (op == 'Mul' or rank > 2))
            if paired or (op == 'MatMul' and right.ndim == 2 and len(right) == rows[1]):
                samples[y] = operation(left, right)
            else:
                result = operation(examples(left, rows[0]), examples(right, rows[1]))
                samples[y] = result.reshape(-1, *result.shape[2:])
        positions[y] = fraction(samples[y])
        if op == 'MatMul':
            positions[y] = min(positions[y], positions[a] + positions[b])
    else:
        raise ValueError(f'unsupported calibrated stage {op}')
    return compile_args(fragment, ','.join(f'q{positions[x]}' for x in operands + [y]))


def _ports(compiler, payloads, operands):
    """Compare every named tensor as the runtime does, ignoring local port names."""
    tensors = {}
    with TemporaryDirectory() as tmp:
        path = Path(tmp) / 'stage.nb'
        for payload, names in zip(payloads, operands, strict=True):
            path.write_bytes(payload)
            report = subprocess.check_output([compiler, 'inspect', path], text=True)
            for name, line in zip(names, report.splitlines()[1:], strict=True):
                fields = dict(field.split('=') for field in line.split()[1:])
                if 'allocation' not in fields or tensors.setdefault(name, fields) != fields:
                    raise ValueError(f'incompatible device tensor for {name!r}')
    return tensors


def _fuse(compiler, payloads, ports, tensors, graph):
    """Keep a single image chain inside the device. No value may escape early."""
    if len(graph.input) != 1 or len(graph.output) != 1:
        raise ValueError('fusion requires one image input and one output')
    x, y = graph.input[0].name, graph.output[0].name
    previous = x
    for names in ports:
        if (names[:-1] != [previous] or tensors[previous]['format'] != '2'
                or tensors[names[-1]]['format'] != '2'):
            raise ValueError('fusion requires a linear chain of UINT8 image stages')
        previous = names[-1]
    if previous != y:
        raise ValueError('fusion requires the final stage to be the model output')
    if len(payloads) == 1:
        return payloads[0]

    # Only the immediate predecessor is live. Place the result before it
    # when it fits, otherwise just after it. External ports are separate.
    program = Vision()
    src = 0
    for i, payload in enumerate(payloads):
        fields = sections_of(payload)
        if not i:
            input_scale, = struct.unpack_from('<I', fields[1], 40)
        dst = 0
        a, b = ports[i]
        if i and i + 1 < len(payloads) and int(tensors[b]['bytes']) > src:
            dst = (src + int(tensors[a]['bytes']) + 255) & ~255
        src = program.conv(fields, src, dst, reuse=True)
    output_scale, = struct.unpack_from('<I', fields[2], 40)
    result = program.compile(compiler, input_scale, output_scale, int(tensors[y]['rank']))
    if _ports(compiler, [result], [[x, y]]) != {x: tensors[x], y: tensors[y]}:
        raise ValueError('fusion changed the external image format')
    return result


def compile_sequence(model, formats, compiler, directory, calibration=None, *, fuse=False):
    from onnx import helper
    from import_onnx import checked_graph, compile_args

    if fuse and calibration is None:
        raise ValueError('image fusion needs calibration samples')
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
    dtype = None
    if calibration is None:
        parts = formats.split(',')
        if len(parts) != len(names):
            raise ValueError('expected a format for each tensor in order ' + ', '.join(names))
        dtype = dict(zip(names, parts))
    else:
        samples = _samples(calibration, inputs)
        for name, data in samples.items():
            shape = tuple(d.dim_value for d in values[name].type.tensor_type.shape.dim)
            if not shape or not data.ndim or data.shape[1:] != shape[1:]:
                raise ValueError(f'calibration shape does not match {name!r}')
        positions = {}
        remaining = Counter(x for node in graph.node for x in node.input)
    produced, edges, payloads, ports = {}, [], [], []
    for slot, nodes in enumerate(stages(graph, dtype)):
        local = {x for n in nodes for x in n.output}
        args = [x for n in nodes for x in n.input if x and x not in local]
        operands = [x for x in args if x not in constants]
        y = nodes[-1].output[0]
        for port, x in enumerate(operands):
            if x in inputs:
                inputs[x].append([slot, port])
            else:
                edges.append([produced[x], 0, slot, port])
        # Runtime operands may repeat, but ONNX graph parameters must be unique.
        # Give each external port a separate binding. Device buffers within
        # one graph cannot alias, so one internal edge cannot feed multiple ports.
        part = helper.make_graph(nodes, y, [values[x] for x in operands], [values[y]],
                                 [constants[x] for x in dict.fromkeys(args) if x in constants])
        uses = ((n, i) for n in part.node for i, x in enumerate(n.input)
                if x and x not in local and x not in constants)
        for port, (node, i) in enumerate(uses):
            x = operands[port]
            if x not in operands[:port]:
                continue
            if x not in inputs:
                raise ValueError('duplicate internal operand needs disjoint device buffers')
            alias = f'{x}_copy{port}'
            while alias in values or alias in constants:
                alias += '_'
            part.input[port].name = node.input[i] = alias
        fragment = helper.make_model(part, ir_version=model.ir_version, opset_imports=model.opset_import)
        ports.append(operands + [y])
        if calibration is None:
            cmd, data = compile_args(fragment, ','.join(dtype[x] for x in ports[-1]))
        else:
            cmd, data = _calibrated(fragment, operands, samples, positions)
            for name in operands:
                remaining[name] -= 1
                if not remaining[name]:
                    del samples[name]
        payloads.append(subprocess.check_output([compiler, *cmd], input=data))
        produced[y] = slot

    if any(v.name not in produced for v in graph.output):
        raise ValueError('sequence outputs must come from a compiled stage')
    outputs = {v.name: [produced[y.name], 0] for v, y in zip(model.graph.output, graph.output)}
    tensors = _ports(compiler, payloads, ports)
    if any(not bindings for bindings in inputs.values()):
        raise ValueError('expected every sequence input to have a consumer')
    if fuse:
        payloads = [_fuse(compiler, payloads, ports, tensors, graph)]
        edges = []
        outputs = {model.graph.output[0].name: [0, 0]}
    sizes = {x: int(tensors[x]['bytes']) for x in inputs}
    plan = dict(inputs=inputs, input_bytes=sizes, outputs=outputs, edges=edges,
                input_formats={x: tensors[x] for x in inputs},
                output_formats={v.name: tensors[y.name] for v, y in zip(model.graph.output, graph.output)})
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
