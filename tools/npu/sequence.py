"""Lower static ONNX dataflow to existing SunstoneOS queue edges."""
from collections import Counter
import json
import math
import re
import struct
import subprocess
from tempfile import TemporaryDirectory
from pathlib import Path

from graph_pack import PAGE, inspect, pack, sections_of
from vision import Vision


def stages(graph, formats, conversions=()):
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
            if node.op_type in ('Flatten', 'Reshape', 'Transpose') and uses[x] == 1 and i < len(graph.node):
                product = graph.node[i]
                if node.op_type != 'Transpose' and product.op_type == 'Softmax' and product.input[0] == x:
                    yield [node, product]
                    i += 1
                    continue
                if ((node.op_type == 'Flatten' and product.op_type in ('Gemm', 'MatMul')
                     and product.input[0] == x and product.input[1] in constants)
                    or (node.op_type == 'Transpose' and node.input[0] in constants
                        and product.op_type == 'MatMul' and product.input[1] == x)):
                    group.append(product)
                    i += 1
                    node, x = product, product.output[0]
            if node.op_type == 'Conv':
                for op in ('Relu', 'MaxPool'):
                    if i == len(graph.node) or uses[x] != 1:
                        break
                    after = graph.node[i]
                    if after.op_type == op and after.input[0] == x:
                        group.append(after)
                        x = after.output[0]
                        i += 1
            elif node.op_type == 'MatMul' and i < len(graph.node) and uses[x] == 1:
                after = graph.node[i]
                if ((node.input[1] in constants or len(group) == 2)
                        and after.op_type == 'Add' and x in after.input
                        and any(name in constants for name in after.input)):
                    group.append(after)
                    i += 1
            yield group
            continue
        if node.op_type == 'MatMul' and i < len(graph.node) and uses[x] == 1:
            relu = graph.node[i]
            if (relu.op_type == 'Relu' and list(relu.input) == [x]
                    and x not in conversions and formats[x] == formats[relu.output[0]]):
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
    if graph.node[-1].op_type == 'Softmax':
        from conv_onnx import _affine
        from import_onnx import softmax_width
        from onnx import TensorProto
        # The queue link keeps the producer's shape and exact affine.
        # An exclusive Flatten or constant Reshape can present its bytes
        # as one row to the reduction without adding a copy.
        if len(graph.input) != 1:
            raise ValueError('expected one logits tensor and a constant shape')
        source = graph.input[0]
        dims = tuple(d.dim_value for d in source.type.tensor_type.shape.dim)
        result = tuple(d.dim_value for d in graph.output[0].type.tensor_type.shape.dim)
        row = op != 'Softmax'
        default = 1 if fragment.opset_import[0].version < 13 else -1
        axis = next((a.i for a in graph.node[-1].attribute if a.name == 'axis'), default)
        if (source.type.tensor_type.elem_type != TensorProto.FLOAT or not dims or min(dims) <= 0
                or result != ((1, math.prod(dims)) if row else dims)):
            raise ValueError('expected Softmax preserving the logits or a single contiguous row')
        cols = softmax_width(result, axis, fragment.opset_import[0].version)
        if row and cols != result[1]:
            raise ValueError('expected a reduction over the entire row')
        scale, zero = _affine(samples[source.name])
        cmd = ['compile', 'softmax-u8', *map(str, dims), format(scale, '.9g'), str(zero)]
        cmd.append('row' if row else f'cols={cols}')
        return cmd, None
    if op in ('Flatten', 'Conv'):
        return compile_args(fragment, None, calibration=samples)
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


def _downsample(point, depth):
    # The calibrated Conv command has normalized pads and verified groups.
    if (point[1] != 'conv' or point[12:] != ['1', '0', '1']
            or depth[1] != 'conv' or len(depth) != 16 or depth[12] != '3'
            or depth[14:] != ['2', depth[4]] or depth[4] == '1'
            or depth[2:5] != [point[2], point[3], point[5]]):
        return False
    pad = depth[13].split(',')
    return pad[:2] in (['1'], ['1', '1'])


def _ports(compiler, payloads, operands, banks=()):
    """Compare every named tensor as the runtime does, ignoring local port names."""
    tensors = {}
    compact = []
    with TemporaryDirectory() as tmp:
        path = Path(tmp) / 'stage.nb'
        for i, (payload, names) in enumerate(zip(payloads, operands, strict=True)):
            path.write_bytes(payload)
            report = subprocess.check_output([compiler, 'inspect', path], text=True)
            for name, line in zip(names, report.splitlines()[1:], strict=True):
                fields = dict(field.split('=') for field in line.split()[1:])
                if i in banks:
                    height = banks[i] if name == names[0] else banks[i] // 2
                    sizes = fields['sizes'].split(',')
                    sizes[1] = str(height)
                    fields['sizes'] = ','.join(sizes)
                    fields['bytes'] = str(math.prod(map(int, sizes)))
                    del fields['allocation']
                    compact.append((name, fields))
                    continue
                if 'allocation' not in fields or tensors.setdefault(name, fields) != fields:
                    raise ValueError(f'incompatible device tensor for {name!r}')
    # A short depthwise bank supplies filters only. The adjacent full
    # tensors must still agree on every dimension and the exact affine.
    for name, fields in compact:
        if not fields.items() <= tensors.get(name, {}).items():
            raise ValueError(f'incompatible strip tensor for {name!r}')
    return tensors


def _fuse(compiler, payloads, ports, tensors, x, y, banks):
    """Keep a single image chain inside the device. No value may escape early."""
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
        if i in banks:
            continue
        fields = sections_of(payload)
        if not i:
            input_scale, = struct.unpack_from('<I', fields[1], 40)
        dst = 0
        a, b = ports[i]
        depth = sections_of(payloads[i+1]) if i + 1 in banks else None
        if depth:
            b = ports[i+1][-1]
        if i and i + 1 < len(payloads) and int(tensors[b]['bytes']) > src:
            dst = (src + int(tensors[a]['bytes']) + 255) & ~255
        if depth:
            if not program.strips(fields, depth, src, dst):
                raise ValueError('strip pair exceeds image cache')
            src = dst
        else:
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
    converted = {}
    if calibration is None:
        parts = formats.split(',')
        if len(parts) != len(names):
            raise ValueError('expected a format for each tensor in order ' + ', '.join(names))
        dtype = dict(zip(names, parts))
        for x, fmt in dtype.items():
            if '>' not in fmt:
                continue
            if not re.fullmatch(r'f16>q[0-9]+|q[0-9]+>f16', fmt):
                raise ValueError(f'expected f16>qN or qN>f16 for {x!r}')
            dtype[x], converted[x] = fmt.split('>')
    else:
        samples = _samples(calibration, inputs)
        for name, data in samples.items():
            shape = tuple(d.dim_value for d in values[name].type.tensor_type.shape.dim)
            if not shape or not data.ndim or data.shape[1:] != shape[1:]:
                raise ValueError(f'calibration shape does not match {name!r}')
        positions = {}
        remaining = Counter(x for node in graph.node for x in node.input)
    produced, edges, payloads, ports = {}, [], [], []

    def connect(x, slot, port):
        if x in produced:
            edges.append([produced[x], 0, slot, port])
        else:
            inputs[x].append([slot, port])

    def convert(x):
        # Publish one converted output for all readers, including graph outputs.
        slot = len(payloads)
        connect(x, slot, 0)
        dims = [str(d.dim_value) for d in values[x].type.tensor_type.shape.dim]
        payloads.append(subprocess.check_output([compiler, 'compile', 'convert', *dims, dtype[x], converted[x]]))
        # A tuple cannot collide with an ONNX name during port checks.
        ports.append([x, (x,)])
        produced[x] = slot

    def reader(x):
        return (x,) if x in converted else x

    groups = list(stages(graph, dtype, converted))
    tail = graph.node[-1].op_type == 'Softmax'
    end = len(groups) - tail
    banks = {}
    previous = None
    for nodes in groups:
        local = {x for n in nodes for x in n.output}
        args = [x for n in nodes for x in n.input if x and x not in local]
        operands = [x for x in args if x not in constants]
        y = nodes[-1].output[0]
        for x in operands:
            if x in converted and x not in produced:
                convert(x)
        slot = len(payloads)
        for port, x in enumerate(operands):
            connect(x, slot, port)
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
            if x in produced:
                raise ValueError('duplicate internal operand needs disjoint device buffers')
            alias = f'{x}_copy{port}'
            while alias in values or alias in constants:
                alias += '_'
            part.input[port].name = node.input[i] = alias
        fragment = helper.make_model(part, ir_version=model.ir_version, opset_imports=model.opset_import)
        ports.append([reader(x) for x in operands] + [y])
        if calibration is None:
            stage_formats = [converted.get(x, dtype[x]) for x in operands] + [dtype[y]]
            cmd, data = compile_args(fragment, ','.join(stage_formats))
        else:
            if nodes[-1].op_type == 'Softmax' and remaining[y]:
                raise ValueError('calibrated Softmax must be a terminal stage')
            cmd, data = _calibrated(fragment, operands, samples, positions)
            for name in operands:
                remaining[name] -= 1
                if not remaining[name]:
                    del samples[name]
        # Only interior steps address the external scratch pool. Calibrate
        # the entire image, then lower just one filter window for the bank.
        payload = None
        if fuse and 2 <= slot < end - 1 and _downsample(previous, cmd):
            bank = subprocess.check_output([compiler, *cmd[:3], cmd[12], *cmd[4:]], input=data)
            if Vision.strip_size(sections_of(payloads[-1]), sections_of(bank), linear=True):
                banks[slot] = int(cmd[3])
                payload = bank
        previous = cmd
        payloads.append(payload or subprocess.check_output([compiler, *cmd], input=data))
        produced[y] = slot
        if y in converted:
            convert(y)

    if any(v.name not in produced for v in graph.output):
        raise ValueError('sequence outputs must come from a compiled stage')
    outputs = {v.name: [produced[y.name], 0] for v, y in zip(model.graph.output, graph.output)}
    tensors = _ports(compiler, payloads, ports, banks)
    if any(not bindings for bindings in inputs.values()):
        raise ValueError('expected every sequence input to have a consumer')
    if fuse:
        if len(graph.input) != 1 or len(graph.output) != 1:
            raise ValueError('fusion requires one image input and one output')
        x, y = graph.input[0].name, graph.output[0].name
        # The final SP reduction runs as a separate resident graph. Its
        # input must be the exact logits port checked by _ports above.
        if tail:
            if not end or ports[-1] != [ports[end-1][-1], y]:
                raise ValueError('fusion requires image logits feeding the final Softmax')
            y = ports[-1][0]
        payloads[:end] = [_fuse(compiler, payloads[:end], ports[:end], tensors, x, y, banks)]
        edges = [[0, 0, 1, 0]] if tail else []
        outputs = {model.graph.output[0].name: [int(tail), 0]}
    sizes = {x: int(tensors[x]['bytes']) for x in inputs}
    plan = dict(inputs=inputs, input_bytes=sizes, outputs=outputs, edges=edges,
                input_formats={x: tensors[x] for x in inputs},
                output_formats={v.name: tensors[reader(y.name)] for v, y in zip(model.graph.output, graph.output)})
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
