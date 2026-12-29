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
from vision import Layer, SPACE, Vision, branches, partition, try_encode


def _matrix_pair(nodes, i, values, conversions):
    first, second = nodes[i-1], nodes[i]
    x = first.output[0]
    # Standalone Add takes two halves. An unconverted product needs
    # mixed Add, so preserve that pairing even in Add -> Mul -> Add.
    if first.op_type == 'Mul':
        return second.op_type == 'Add' and x in second.input
    if first.op_type != 'Add' or second.op_type != 'Mul' or x not in second.input:
        return False
    y = second.output[0]
    if (y not in conversions and i + 1 < len(nodes)
            and nodes[i+1].op_type == 'Add' and y in nodes[i+1].input):
        return False

    # Add -> Mul can stay linked for broadcasts or when the ring
    # and one tile cannot fit. Match the 16-bit tile in sp.c.
    shape = values[x].type.tensor_type.shape
    if not 1 <= len(shape.dim) <= 6 or any(
            a not in values or values[a].type.tensor_type.shape != shape
            for a in (*first.input, *second.input, y)):
        return False
    *outer, cols = (d.dim_value for d in shape.dim)
    rows = math.prod(outer)
    if not 1 <= rows <= 8191 or not 1 <= cols <= 8191:
        return False
    width = min(cols, 127)
    height = min(rows, 127, 320 // width)
    return 2 * rows * cols <= SPACE - ((2 * width * height + 255) & ~255)


def _schedule(nodes, uses, formats, conversions):
    """Delay private chains until their consumer, keeping shared values in source order."""
    producer = {}
    for i, node in enumerate(nodes):
        if len(node.output) != 1:
            raise ValueError(f'expected a single result from {node.op_type}')
        x = node.output[0]
        # Explicit arithmetic fusion needs the unconverted fixed-point
        # operand next to its reader, even if the half operand came later.
        if uses[x] == 1 and (formats is None or (x not in conversions and formats[x].startswith('q'))):
            producer[x] = i

    # A private producer can move to its sole reader without crossing a
    # dependency. At joins keep the last incoming chain next to the join.
    # Both dequantizations belong to Add, so leave their image producers
    # in separate chains and keep the two port scales in source order.
    end = list(range(len(nodes)))
    for i in reversed(range(len(nodes))):
        node = nodes[i]
        parents = [producer[x] for x in node.input if x in producer]
        if not parents:
            continue
        if node.op_type == 'DequantizeLinear' and nodes[parents[0]].op_type not in ('Flatten', 'Reshape'):
            continue
        if node.op_type in ('Add', 'Mul') and all(nodes[j].op_type == 'DequantizeLinear' for j in parents):
            for j in parents:
                end[j] = end[i]
        else:
            end[max(parents)] = end[i]
    return [nodes[i] for i in sorted(range(len(nodes)), key=end.__getitem__)]


def stages(graph, formats, conversions, uses, values, fuse):
    # Do not erase an observable value or move an intermediate rounding point.
    constants = {t.name for t in graph.initializer}
    outputs = {v.name for v in graph.output}
    nodes = _schedule(graph.node, uses, formats, conversions)
    i = 0
    while i < len(nodes):
        node = nodes[i]
        x = node.output[0]
        i += 1
        if formats is None:
            # Explicit quantization boundaries are observable. A private
            # DQ -> Softmax -> Q sequence can be lowered as one SP graph.
            row = node.op_type in ('Flatten', 'Reshape')
            if row or node.op_type == 'DequantizeLinear':
                group = nodes[i-1:i+2+row]
                if ([n.op_type for n in group[row:]] == ['DequantizeLinear', 'Softmax', 'QuantizeLinear']
                        and all(uses[a.output[0]] == 1 and a.output[0] == b.input[0]
                                for a, b in zip(group, group[1:]))):
                    yield group
                    i += len(group) - 1
                    continue
            if node.op_type == 'DequantizeLinear':
                if uses[x] == 1 and i < len(nodes) and nodes[i].input[0] == x:
                    q = i
                    while (q < len(nodes) and nodes[q].op_type in
                           ('Sigmoid', 'HardSwish', 'LeakyRelu', 'Relu', 'Clip', 'Mul', 'Add', 'GlobalAveragePool')
                           and uses[nodes[q].output[0]] == 1 and nodes[q].input[0] == nodes[q-1].output[0]
                           and all(k in constants for k in nodes[q].input[1:] if k)):
                        q += 1
                    if (q < len(nodes) and nodes[q].op_type == 'QuantizeLinear'
                            and nodes[q].input[0] == nodes[q-1].output[0]):
                        yield nodes[i-1:q+1]
                        i = q+1
                        continue
                group = nodes[i-1:i+3]
                if (len(group) == 4 and group[1].op_type == 'DequantizeLinear'
                        and group[2].op_type in ('Add', 'Mul') and group[3].op_type == 'QuantizeLinear'
                        and all(uses[n.output[0]] == 1 for n in group[:3])
                        and {n.output[0] for n in group[:2]} == set(group[2].input)
                        and group[2].output[0] == group[3].input[0]):
                    # The channel multiplier occupies the second device port.
                    # Move its DQ with it so the scale always follows the data.
                    if (group[2].op_type == 'Mul'
                            and values[group[0].output[0]].type.tensor_type.shape
                            != values[group[2].output[0]].type.tensor_type.shape):
                        group = [group[1], group[0], *group[2:]]
                    yield group
                    i += 3
                    continue
            if node.op_type == 'QLinearConv' and uses[x] == 1 and i < len(nodes):
                flat = nodes[i]
                if (flat.op_type == 'Flatten' and flat.input[0] == x
                        and flat.output[0] in outputs and uses[flat.output[0]] == 1):
                    yield [node, flat]
                    i += 1
                    continue
            group = [node]
            if node.op_type in ('Flatten', 'Reshape', 'Transpose') and uses[x] == 1 and i < len(nodes):
                product = nodes[i]
                if (node.op_type == 'Transpose' and product.op_type == 'Reshape'
                        and product.input[0] == x and node.input[0] not in constants):
                    yield [node, product]
                    i += 1
                    continue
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
                    if i == len(nodes) or uses[x] != 1:
                        break
                    after = nodes[i]
                    if after.op_type == op and after.input[0] == x:
                        group.append(after)
                        x = after.output[0]
                        i += 1
            elif node.op_type == 'MatMul' and i < len(nodes) and uses[x] == 1:
                after = nodes[i]
                if ((node.input[1] in constants or len(group) == 2)
                        and after.op_type == 'Add' and x in after.input
                        and any(name in constants for name in after.input)):
                    group.append(after)
                    i += 1
            yield group
            continue
        if i < len(nodes) and uses[x] == 1 and x not in conversions:
            after = nodes[i]
            if ((node.op_type == 'MatMul' and after.op_type == 'Relu' and list(after.input) == [x]
                 and formats[x] == formats[after.output[0]])
                    or (fuse and formats[x].startswith('q') and _matrix_pair(nodes, i, values, conversions))):
                yield [node, after]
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


def _softmax(fragment, samples, *, half=False, propagate=False):
    from conv_onnx import _affine, scalar_affine
    from import_onnx import softmax_width
    from onnx import TensorProto

    # A private Flatten or constant Reshape presents a single contiguous
    # row. Keep the original shape on the incoming device link.
    graph = fragment.graph
    if len(graph.input) != 1:
        raise ValueError('expected one logits tensor and constant parameters')
    source = graph.input[0]
    dims = tuple(d.dim_value for d in source.type.tensor_type.shape.dim)
    result = tuple(d.dim_value for d in graph.output[0].type.tensor_type.shape.dim)
    row = graph.node[0].op_type in ('Flatten', 'Reshape')
    encoded = graph.node[-1].op_type == 'QuantizeLinear'
    op = graph.node[-2 if encoded else -1]
    version = fragment.opset_import[0].version
    axis = next((a.i for a in op.attribute if a.name == 'axis'), 1 if version < 13 else -1)
    dtype = TensorProto.UINT8 if encoded else TensorProto.FLOAT
    if (source.type.tensor_type.elem_type != dtype or graph.output[0].type.tensor_type.elem_type != dtype
            or not dims or min(dims) <= 0 or result != ((1, math.prod(dims)) if row else dims)):
        raise ValueError('expected Softmax preserving the logits or a single contiguous row')
    cols = softmax_width(result, axis, version)
    if row and cols != result[1]:
        raise ValueError('expected a reduction over the entire row')
    if encoded:
        constants = {t.name: t for t in graph.initializer}

        def affine(node):
            if (len(node.input) != 3 or any(x not in constants for x in node.input[1:])
                    or any(a.name != 'axis' for a in node.attribute)):
                raise ValueError('expected fixed scalar Softmax quantization')
            return scalar_affine(*(constants[x] for x in node.input[1:]))

        scale, zero = affine(graph.node[-3])
        if affine(graph.node[-1]) != (1/256, 0):
            raise ValueError('expected Softmax probability codes with scale 1/256 and zero point 0')
    elif not half:
        scale, zero = _affine(samples[source.name])
    if propagate:
        import numpy as np
        # Axis zero can contain multiple examples. Normalize each contiguous
        # reduction independently, retaining the ONNX output shape per example.
        logits = samples[source.name].reshape(-1, cols)
        exp = np.exp(logits - logits.max(axis=1, keepdims=True))
        probabilities = exp / exp.sum(axis=1, keepdims=True)
        samples[graph.output[0].name] = probabilities.reshape(-1, *result[1:])
    cmd = ['compile', 'softmax' if half else 'softmax-u8', *map(str, dims)]
    if not half:
        cmd.extend((format(scale, '.9g'), str(zero)))
    cmd.append('row' if row else f'cols={cols}')
    if encoded:
        cmd.append('u8')
    return cmd, None


def _code_ranges(graph, constants, values):
    """A code-preserving operation unifies the affines on all its edges."""
    from conv_onnx import scalar_affine
    from onnx import TensorProto

    links, scales = {}, {}

    def bind(name, params):
        if len(params) != 2 or not all(t in constants for t in params):
            raise ValueError(f'expected constant image quantization on {name!r}')
        scale, zero = (constants[t] for t in params)
        dtype = values[name].type.tensor_type.elem_type if name in values else None
        if dtype not in (TensorProto.UINT8, TensorProto.INT8):
            raise ValueError(f'expected a byte tensor on {name!r}')
        pair = scalar_affine(scale, zero, dtype)
        if scales.setdefault(name, pair) != pair:
            raise ValueError(f'conflicting quantization on {name!r}')

    for n in graph.node:
        if n.op_type in ('MaxPool', 'Concat', 'Flatten', 'Reshape', 'Pad', 'Transpose', 'Resize', 'Slice'):
            for x in n.input if n.op_type == 'Concat' else n.input[:1]:
                links.setdefault(x, []).append(n.output[0])
                links.setdefault(n.output[0], []).append(x)
    for a in graph.quantization_annotation:
        params = {e.key: e.value for e in a.quant_parameter_tensor_names}
        if (a.tensor_name not in links or len(a.quant_parameter_tensor_names) != 2
                or set(params) != {'SCALE_TENSOR', 'ZERO_POINT_TENSOR'}):
            raise ValueError('expected scale and zero point annotations')
        bind(a.tensor_name, [params['SCALE_TENSOR'], params['ZERO_POINT_TENSOR']])
    if not links:
        return scales
    for n in graph.node:
        if n.op_type in ('QLinearConv', 'DequantizeLinear') and n.input[0] in links:
            bind(n.input[0], n.input[1:3])
        if n.op_type in ('QLinearConv', 'QuantizeLinear') and n.output[0] in links:
            i = 6 if n.op_type == 'QLinearConv' else 1
            bind(n.output[0], n.input[i:i+2])
    pending = list(scales)
    while pending:
        x = pending.pop()
        for y in links.get(x, ()):
            if y not in scales:
                pending.append(y)
            if scales.setdefault(y, scales[x]) != scales[x]:
                raise ValueError(f'incompatible quantization across {x!r} and {y!r}')
    return scales


def _byte_unary(graph):
    """Lower one quantization interval, retaining every observed rounding boundary."""
    import numpy as np
    from onnx import TensorProto, helper, numpy_helper
    from conv_onnx import scalar_affine

    const = {t.name: t for t in graph.initializer}

    def port(value, node):
        t = value.type.tensor_type
        if (t.elem_type not in (TensorProto.UINT8, TensorProto.INT8)
                or len(node.input) != 3 or any(a.name != 'axis' for a in node.attribute)
                or any(v not in const for v in node.input[1:])):
            raise ValueError('expected byte tensors with constant scalar quantization')
        s, z = scalar_affine(*(const[v] for v in node.input[1:]), dtype=t.elem_type)
        return ('i8' if t.elem_type == TensorProto.INT8 else 'u8'), [format(s, '.9g'), str(z)]

    def scalar(name):
        t = const[name]
        if t.data_type != TensorProto.FLOAT or t.dims or t.data_location or t.external_data or t.HasField('segment'):
            raise ValueError('expected a scalar float32 constant')
        v = numpy_helper.to_array(t).item()
        if not math.isfinite(v):
            raise ValueError('expected a finite constant')
        return v

    if len(graph.input) != 1:
        raise ValueError('expected one byte input')
    src, dst = [[d.dim_value for d in p.type.tensor_type.shape.dim] for p in (graph.input[0], graph.output[0])]
    x, before = port(graph.input[0], graph.node[0])
    y, after = port(graph.output[0], graph.node[-1])
    ops = graph.node[1:-1]
    if len(ops) == 1 and ops[0].op_type == 'GlobalAveragePool':
        if len(src) != 4 or src[0] != 1 or dst != [*src[:2], 1, 1] or x != y or ops[0].attribute:
            raise ValueError('expected a global mean on one byte image')
        return ['compile', 'mean-'+x, *map(str, src[:0:-1]), *before, *after], None
    if src != dst or not src or min(src) <= 0:
        raise ValueError('expected a shape-preserving quantization interval')
    if x == y and not ops:
        return ['compile', 'join-'+x, *after, '0', str(len(src)), *before, *map(str, src)], None
    if (len(ops) == 1 and ops[0].op_type == 'Sigmoid' and x == y
            and after == ['0.00390625', '-128' if y == 'i8' else '0']):
        return ['compile', 'sigmoid-'+x, *before, *map(str, src)], None

    # A byte has a finite domain. Compile the actual expression for each
    # raw byte, then round once at QuantizeLinear. No samples are needed.
    v = np.arange(256, dtype='u1').view('i1' if x == 'i8' else 'u1').astype('f4')
    v = (v - int(before[1])) * np.float32(before[0])
    for op in ops:
        attrs = {a.name: helper.get_attribute_value(a) for a in op.attribute}
        if op.op_type == 'HardSwish':
            # ONNX HardSigmoid multiplies by its binary32 alpha before adding beta.
            v = v * np.clip(v * np.float32(1/6) + .5, 0, 1)
        elif op.op_type == 'LeakyRelu':
            v = np.where(v >= 0, v, v * attrs.pop('alpha', .01))
        elif op.op_type == 'Relu':
            v = np.maximum(v, 0)
        elif op.op_type == 'Clip':
            lo, hi = [scalar(k) if k else None for k in [*op.input[1:], '', ''][:2]]
            v = np.clip(v, lo, hi)
        elif op.op_type in ('Add', 'Mul'):
            k = scalar(op.input[1])
            v = v + k if op.op_type == 'Add' else v * k
        elif op.op_type == 'Sigmoid':
            e = np.exp(-np.abs(v))
            v = np.where(v < 0, e, 1) / (1+e)
        else:
            raise ValueError(f'unsupported byte operation {op.op_type}')
        if attrs or not np.isfinite(v).all():
            raise ValueError('unsupported attribute or nonfinite byte expression')
    lower = -128 if y == 'i8' else 0
    codes = np.clip(np.rint(v / np.float32(after[0])) + int(after[1]), lower, lower+255)
    data = codes.astype('i1' if y == 'i8' else 'u1').tobytes()
    return ['compile', 'lookup', x, *before, y, *after, *map(str, src)], data


def _byte_transform(graph, ranges):
    """A packed reshape preserves order. A rotation of contiguous axes
    transposes one matrix, ignoring unit dimensions on either side."""
    from onnx import TensorProto

    if len(graph.input) != 1:
        raise ValueError('expected one runtime byte tensor')
    x, y = graph.input[0].type.tensor_type, graph.output[0].type.tensor_type
    signed = x.elem_type == TensorProto.INT8
    src, dst = ([d.dim_value for d in t.shape.dim] for t in (x, y))
    if (not (signed or x.elem_type == TensorProto.UINT8) or y.elem_type != x.elem_type
            or not src or not dst or min(*src, *dst) <= 0 or math.prod(src) != math.prod(dst)):
        raise ValueError('expected static byte tensors of equal size and type')
    suffix = '-i8' if signed else '-u8'
    first = graph.node[0]
    cols = 1
    if first.op_type == 'Transpose':
        perm = next((a.ints for a in first.attribute if a.name == 'perm'), range(len(src)-1, -1, -1))
        if sorted(perm) != list(range(len(src))):
            raise ValueError('expected one entry per transpose axis')
        axes = [i for i, n in enumerate(src) if n != 1]
        order = [i for i in perm if src[i] != 1]
        if order != axes:
            split = axes.index(order[0])
            if order != axes[split:] + axes[:split]:
                raise ValueError('expected a transpose of two contiguous groups of axes')
            cols = math.prod(src[order[0]:])
    scale, zero = ranges.get(graph.output[0].name, (1, 0))
    return ['compile', 'transpose'+suffix, format(scale, '.9g'), str(zero),
            str(cols), str(len(src)), *map(str, src + dst)], None


def _encoded(fragment, values, ranges):
    from import_onnx import compile_args
    from onnx import TensorProto, helper

    graph = fragment.graph
    node = graph.node[0]
    if node.op_type in ('Transpose', 'Reshape', 'Flatten') and graph.node[-1].op_type != 'QuantizeLinear':
        return _byte_transform(graph, ranges)
    if node.op_type == 'Pad' and len(graph.node) == 1:
        from onnx import numpy_helper
        x = graph.input[0].type.tensor_type
        dims = [d.dim_value for d in x.shape.dim]
        args = {t.name: t for t in graph.initializer}
        attrs = {a.name: helper.get_attribute_value(a) for a in node.attribute}
        if (len(graph.input) != 1 or len(dims) != 4 or dims[0] != 1 or min(dims) <= 0
                or x.elem_type not in (TensorProto.INT8, TensorProto.UINT8)
                or attrs.pop('mode', b'constant') != b'constant' or attrs
                or len(node.input) not in (2, 3) or node.input[1] not in args
                or (len(node.input) == 3 and node.input[2] and node.input[2] not in args)):
            raise ValueError('expected a constant channel pad on a byte image')
        pads = numpy_helper.to_array(args[node.input[1]])
        fill = args.get(node.input[2]) if len(node.input) == 3 else None
        if (pads.shape != (8,) or (pads < 0).any() or pads[[0,2,3,4,6,7]].any()
                or (fill is not None and (fill.dims or fill.data_type != x.elem_type))):
            raise ValueError('expected nonnegative channel padding and a scalar code')
        scale, zero = ranges.get(node.output[0], (1, 0))
        value = 0 if fill is None else numpy_helper.to_array(fill).item()
        cmd = 'channels-i8' if x.elem_type == TensorProto.INT8 else 'channels-u8'
        return ['compile', cmd, *map(str, dims[:0:-1]), str(pads[1]), str(pads[5]),
                format(scale, '.9g'), str(zero), str(value)], None
    if node.op_type == 'Concat' and len(graph.node) == 1:
        from import_onnx import concat_args
        return concat_args(graph, fragment.opset_import[0].version, None, ranges.get(node.output[0], (1, 0)))
    if node.op_type in ('MaxPool', 'Resize', 'Slice') and len(graph.node) == 1:
        dims = [tuple(d.dim_value for d in v.type.tensor_type.shape.dim) for v in (*graph.input, *graph.output)]
        if len(graph.input) != 1 or node.input[0] != graph.input[0].name:
            raise ValueError('expected one runtime image')
        dtype = graph.input[0].type.tensor_type.elem_type
        if (len(dims) != 2 or dtype not in (TensorProto.INT8, TensorProto.UINT8)
                or graph.output[0].type.tensor_type.elem_type != dtype
                or any(len(d) != 4 or min(d) <= 0 for d in dims)):
            raise ValueError('expected statically shaped byte images')
        suffix = '-i8' if dtype == TensorProto.INT8 else '-u8'
        # Raw ONNX integer tensors have no implicit rescaling.
        scale, zero = ranges.get(node.output[0], (1, 0))
        q = [format(scale, '.9g'), str(zero)]
        attrs = {a.name: helper.get_attribute_value(a) for a in node.attribute}
        if node.op_type == 'Slice':
            from onnx import numpy_helper
            args = {t.name: numpy_helper.to_array(t) for t in graph.initializer}
            for key, name in zip(('starts', 'ends', 'axes', 'steps'), node.input[1:]):
                if name:
                    if name not in args or args[name].ndim != 1:
                        raise ValueError('expected constant slice vectors')
                    attrs[key] = args[name].tolist()
            starts, ends = attrs.get('starts', []), attrs.get('ends', [])
            axes = attrs.get('axes', range(len(starts)))
            steps = attrs.get('steps', [1] * len(starts))
            if (dims[0][0] != 1 or not len(starts) == len(ends) == len(axes) == len(steps)
                    or any(a < -4 or a >= 4 for a in axes) or len({a % 4 for a in axes}) != len(axes)
                    or any(s != 1 for s in steps)):
                raise ValueError('expected a unit-stride slice on one image')
            _, c, h, w = dims[0]
            start, count = 0, c
            for a, lo, hi in zip(axes, starts, ends):
                lo, hi, _ = slice(lo, hi).indices(dims[0][a])
                if a % 4 == 1:
                    start, count = lo, hi - lo
                elif lo or hi != dims[0][a]:
                    raise ValueError('expected full spatial and batch axes')
            if dims[1] != (1, count, h, w):
                raise ValueError('slice does not match the output')
            return ['compile', 'slice'+suffix, *map(str, (w, h, c, start, count)), *q], None
        if node.op_type == 'Resize':
            from import_onnx import reindex
            cmd, _ = reindex(graph, dims, attrs)
            return ['compile', 'resize'+suffix, *cmd[2:], *q], None
        kernel = attrs.pop('kernel_shape', [])
        strides = attrs.pop('strides', [1, 1])
        pad = attrs.pop('auto_pad', b'NOTSET')
        if (len(dims[0]) != 4 or dims[0][0] != 1 or kernel not in ([2, 2], [3, 3])
                or strides not in ([1, 1], [2, 2]) or pad not in (b'NOTSET', b'VALID', b'SAME_UPPER')
                or attrs.pop('pads', [0]*4) != [0]*4 or attrs.pop('ceil_mode', 0)
                or attrs.pop('dilations', [1, 1]) != [1, 1] or attrs.pop('storage_order', 0) or attrs):
            raise ValueError('expected a square byte max pool with stride one or two')
        _, c, h, w = dims[0]
        return ['compile', 'maxpool'+suffix, str(w), str(h), str(c), str(kernel[0]), str(strides[0]),
                str(int(pad == b'SAME_UPPER')), *q], None
    if graph.node[-1].op_type == 'QuantizeLinear':
        if len(graph.node) >= 3 and graph.node[-2].op_type == 'Softmax':
            return _softmax(fragment, None)
        if len(graph.node) == 4 and graph.node[1].op_type == 'DequantizeLinear':
            return compile_args(fragment, None)
        if node.op_type == 'DequantizeLinear':
            return _byte_unary(graph)
    if graph.node[0].op_type != 'QLinearConv':
        raise ValueError('expected a quantized image model, --formats or --calibrate')
    if len(graph.node) == 1:
        return compile_args(fragment, None)
    # A terminal Flatten may expose the logits of a pointwise projection
    # as a vector. Retain the original NCHW storage at the incoming link.
    target = graph.output[0].type.tensor_type
    logits = values[graph.node[0].output[0]]
    shape = [d.dim_value for d in logits.type.tensor_type.shape.dim]
    if (shape[2:] != [1, 1] or [d.dim_value for d in target.shape.dim] != shape[:2]):
        raise ValueError('expected one output vector of class codes')
    del graph.node[-1]
    graph.output[0].CopyFrom(logits)
    cmd, data = compile_args(fragment, None)
    signed = cmd[1] == 'conv-i8'
    end = 10 if signed else 12
    if cmd[2:4] != ['1', '1'] or cmd[end:] != ['1', '0', '1']:
        raise ValueError('expected a pointwise projection of a single pixel')
    return ['compile', 'classifier-i8' if signed else 'classifier', *cmd[2:end]], data


def _calibrated(fragment, operands, samples, positions, storage, propagate):
    """Return the command and the input and output storage kinds of the stage."""
    import numpy as np
    from conv_onnx import _affine
    from import_onnx import compile_args
    from quantize import fraction

    graph = fragment.graph
    op = graph.node[0].op_type
    y = graph.output[0].name
    if not operands:
        raise ValueError('expected a runtime operand')
    if graph.node[-1].op_type == 'Softmax':
        half = storage.get(operands[0], 'u8') != 'u8'
        stage = _softmax(fragment, samples, half=half, propagate=propagate)
        return stage, 'f16' if half else 'u8', 'f16'
    if op in ('Flatten', 'Conv', 'AveragePool', 'GlobalAveragePool'):
        return compile_args(fragment, None, calibration=samples), 'u8', 'u8'
    for x in operands:
        if op != 'Add' and x not in positions:
            positions[x] = fraction(samples[x])
    if op in ('Gemm', 'Transpose') or (op == 'MatMul' and len(operands) == 1):
        return compile_args(fragment, None, calibration=samples, positions=positions), 'q', 'q'
    if op == 'Relu':
        x = operands[0]
        samples[y] = np.maximum(samples[x], 0)
        positions[y] = positions[x]
    elif op in ('MatMul', 'Mul', 'Add') and len(operands) == 2:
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
            operation = {'MatMul': np.matmul, 'Mul': np.multiply, 'Add': np.add}[op]
            # Independent rows need no complete batch when paired one to
            # one or multiplied by a single shared matrix.
            paired = (left.ndim == right.ndim and rows[0] == rows[1] and len(left) == len(right)
                      and (op != 'MatMul' or rank > 2))
            if paired or (op == 'MatMul' and right.ndim == 2 and len(right) == rows[1]):
                samples[y] = operation(left, right)
            else:
                result = operation(examples(left, rows[0]), examples(right, rows[1]))
                samples[y] = result.reshape(-1, *result.shape[2:])
        if op == 'Add':
            # A residual between byte images can stay on the native Add path.
            dims = [tuple(d.dim_value for d in v.type.tensor_type.shape.dim) for v in graph.input]
            if (dims[0] == dims[1] and len(dims[0]) == 4 and dims[0][0] == 1
                    and any(storage.get(x) == 'u8' for x in operands)):
                cmd = ['compile', 'add-u8', *map(str, dims[0][:0:-1])]
                for x in (a, b, y):
                    scale, zero = _affine(samples[x])
                    cmd.extend((format(scale, '.9g'), str(zero)))
                return (cmd, None), 'u8', 'u8'
            positions[y] = fraction(samples[y])
            return compile_args(fragment, f'f16,f16,q{positions[y]}'), 'f16', 'q'
        positions[y] = fraction(samples[y])
        if op == 'MatMul':
            positions[y] = min(positions[y], positions[a] + positions[b])
    else:
        raise ValueError(f'unsupported calibrated stage {op}')
    return compile_args(fragment, ','.join(f'q{positions[x]}' for x in operands + [y])), 'q', 'q'


def _combine(compiler, stages, ports, uses):
    """Keep the linked operations if the device declines a combined job."""
    result, names, encoded, conversions = [], [], {}, {}
    for (cmd, data), args in zip(stages, ports, strict=True):
        # Write each private conversion directly to its final range.
        # A shared value must retain its own rounded buffer.
        if cmd[1] in ('join-u8', 'join-i8') and uses[args[-1]] == 1:
            conversions[args[-1]] = len(result)
        if cmd[1] in ('concat-u8', 'concat-i8') and any(x in conversions for x in args[:-1]):
            axis, rank = map(int, cmd[4:6])
            candidate = ['compile', 'join'+cmd[1][-3:], *cmd[2:6]]
            sources = []
            removed = []
            for i, x in enumerate(args[:-1]):
                dims = cmd[6+i*rank:6+(i+1)*rank]
                before = cmd[2:4]
                if x in conversions:
                    j = conversions[x]
                    source = result[j][0]
                    if source[2:4] != before or source[8:] != dims:
                        raise ValueError('incompatible conversion before concatenation')
                    before, x = source[6:8], names[j][0]
                    removed.append(j)
                candidate.extend([*before, *dims])
                sources.append(x)
            if all(d == '1' for d in cmd[6:6+axis]):
                model = try_encode(compiler, candidate, None)
                if model:
                    for j in removed:
                        result[j] = None
                    cmd, args = candidate, [*sources, args[-1]]
                    encoded[len(result)] = model
        # A positive affine preserves order through rounding and saturation.
        if (cmd[1] == 'maxpool-u8' and result and names[-1][-1] == args[0]
                and uses[args[0]] == 1 and result[-1][0][1] == 'conv'):
            previous, weights = result[-1]
            mode = {('2', '2', '0'): 'maxpool', ('3', '2', '1'): 'maxpool3'}.get(tuple(cmd[5:8]))
            if mode and (len(previous) == 12 or len(previous) == 15 and previous[14] == '1'):
                geometry = previous[12:] or ['3', '0', '1']
                candidate = [*previous[:12], *geometry, '1', mode]
                model = try_encode(compiler, candidate, weights)
                if model:
                    result[-1] = (candidate, weights)
                    names[-1] = [names[-1][0], args[-1]]
                    encoded[len(result)-1] = model
                    continue
        result.append((cmd, data))
        names.append(args)
    kept = [i for i, stage in enumerate(result) if stage is not None]
    return ([result[i] for i in kept], [names[i] for i in kept],
            {k: encoded[i] for k, i in enumerate(kept) if i in encoded})


def _images(compiler, stages, start, encoded):
    """Prefer a single launch, then a shared row band over channel splits."""
    payloads, banks, splits = [], {}, {}
    for i, (cmd, data) in enumerate(stages):
        if start + i in encoded:
            payloads.append(encoded.pop(start + i))
            continue
        if cmd[1] not in ('conv', 'conv-i8') or cmd[-1] in ('maxpool', 'maxpool3'):
            payloads.append(subprocess.check_output([compiler, *cmd], input=data))
            continue
        height = int(cmd[3])
        geometry = cmd[10 if cmd[1] == 'conv-i8' else 12:]
        kernel, stride = (int(geometry[0]), int(geometry[2])) if geometry else (3, 1)
        model = try_encode(compiler, cmd, data)
        if kernel in (1, 3) and kernel >= stride and (not model or len(sections_of(model)[7]) > 192):
            # Remove only whole strides, retaining the real bottom pad.
            rows = kernel + (height - kernel) % stride
            short = rows < height and try_encode(compiler, [*cmd[:3], str(rows), *cmd[4:]], data)
            if short and len(sections_of(short)[7]) == 192:
                if model:
                    splits[i] = model
                banks[i] = (height - rows, (height - rows) // stride)
                model = short
        if not model:
            raise ValueError('cannot encode convolution or its filter window')
        payloads.append(model)

    # A row bank needs a private neighbour. Keep the legal full-plane
    # splits if no such partition exists, without re-encoding them.
    if splits:
        layers = [Layer(sections_of(p), int(stages[i][0][3]) if i in banks else None)
                  for i, p in enumerate(payloads)]
        try:
            partition(layers)
        except ValueError:
            for i, full in splits.items():
                payloads[i] = full
                del banks[i]
    return payloads, banks


def _ports(compiler, payloads, operands, banks=()):
    """Compare every named tensor as the runtime does, ignoring local port names."""
    tensors = {}
    compact = []
    data = b''.join(part for p in payloads for part in (struct.pack('<I', len(p)), p))
    reports = subprocess.check_output([compiler, 'inspect'], input=data).decode('ascii').split('\n\n')
    for i, (names, report) in enumerate(zip(operands, reports, strict=True)):
        for name, line in zip(names, report.splitlines()[1:], strict=True):
            fields = dict(field.split('=') for field in line.split()[1:])
            if i in banks:
                sizes = fields['sizes'].split(',')
                # The source bank removed one stride per output row.
                sizes[1] = str(int(sizes[1]) + banks[i][name != names[0]])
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
        if not fields.items() <= tensors.setdefault(name, fields).items():
            raise ValueError(f'incompatible strip tensor for {name!r}')
    return tensors


def _fuse(compiler, payloads, ports, tensors, x, y, banks, add, stages, rgb):
    """Keep a single image chain inside the device. No value may escape early."""
    previous = x
    fmt = tensors[x]['format']
    for names in ports:
        if names[:-1] != [previous] or fmt not in ('2', '3') or tensors[names[-1]]['format'] != fmt:
            raise ValueError('fusion requires a linear chain of images with the same byte type')
        previous = names[-1]
    if previous != y:
        raise ValueError('fusion requires the final stage to be the model output')
    layers = []
    for i, payload in enumerate(payloads):
        fields = sections_of(payload)
        height = int(tensors[ports[i][0]]['sizes'].split(',')[1]) if i in banks else None
        layers.append(Layer(fields, height))
    for i in range(1, len(layers)-1):
        layers[i].split_filters(compiler, *stages[i])
    program = Vision()
    if len(layers) == 1:
        program.conv(layers[0].fields, 0, 0)
    else:
        program.chain(layers, add and add[1], secondary=bool(add and add[2]))
    if program.residual:
        y = add[0]
    input_scale, = struct.unpack_from('<I', layers[0].fields[1], 40)
    output = add[1] if program.residual else layers[-1].fields
    output_scale, = struct.unpack_from('<I', output[2], 40)
    result = program.compile(compiler, input_scale, output_scale, int(tensors[y]['rank']),
                             rgb=rgb, optional=not (banks or rgb))
    return result, y


def _external(compiler, result, tensors, x, y, rgb):
    if x in rgb:
        # The graph exposes NHWC. Inspect reports dimensions fastest first.
        w, h, c, *rest = tensors[x]['sizes'].split(',')
        tensors[x]['sizes'] = ','.join((c, w, h, *rest))
    for name, actual in _ports(compiler, [result], [[x, y]]).items():
        if not tensors[name].items() <= actual.items():
            raise ValueError('fusion changed the external image format')
        tensors[name] = actual
    if x in rgb:
        original = rgb.pop(x)
        tensors[original] = tensors.pop(x)
        x = original
    return [x, y]


def _lower(compiler, stages, ports, uses, fuse, rgb):
    """Join only private image edges. Preserve fan-out and typed queue ports."""
    encoded = {}
    if fuse:
        stages, ports, encoded = _combine(compiler, stages, ports, uses)
    payloads, banks, chains = [], {}, []
    start = 0
    while start < len(stages):
        end = start + 1
        kind = stages[start][0][1]
        if fuse and kind in ('conv', 'conv-i8'):
            classifier = 'classifier' if kind == 'conv' else 'classifier-i8'
            while (end < len(stages) and stages[end][0][1] in (kind, classifier)
                   and uses[ports[end-1][-1]] == 1 and ports[end][0] == ports[end-1][-1]):
                end += 1
        if end == start + 1 and start in encoded:
            payloads.append(encoded.pop(start))
        elif end == start + 1:
            cmd, data = stages[start]
            payloads.append(subprocess.check_output([compiler, *cmd], input=data))
        else:
            models, compact = _images(compiler, stages[start:end], start, encoded)
            payloads.extend(models)
            banks.update((start+i, size) for i, size in compact.items())
        chains.append((start, end))
        start = end
    tensors = _ports(compiler, payloads, ports, banks)
    merged, names = [], []
    # Placement is optional. Try each image region once, after constructing
    # and validating the unfused graph, so a visible branch remains usable.
    region_end = covered = 0
    chains = iter(chains)
    for start, end in chains:
        if start < covered:
            continue
        if fuse and start >= region_end:
            region_end = start
            images = ('conv', 'conv-i8', 'maxpool-u8', 'concat-u8', 'concat-i8')
            while region_end < len(stages) and stages[region_end][0][1] in images:
                region_end += 1
            region = slice(start, region_end)
            if (region_end > end and any(cmd[1] not in ('conv', 'conv-i8') for cmd, _ in stages[region])
                    and not any(start <= i < region_end for i in banks)
                    and (region_end == len(stages) or stages[region_end][0][1] not in ('classifier', 'classifier-i8'))):
                x, y = ports[start][0], ports[region_end-1][-1]
                result = branches(compiler, payloads[region], stages[region], ports[region],
                                  tensors, uses, x in rgb)
                if result is not None:
                    names.append(_external(compiler, result, tensors, x, y, rgb))
                    merged.append(result)
                    covered = region_end
                    continue
        # A filter bank can write a pool slice inside a graph. Keep split
        # boundary stages as their own graphs with full external ports.
        left, right = start, end
        while left + 1 < right and len(sections_of(payloads[left])[7]) > 192:
            left += 1
        while left + 1 < right and len(sections_of(payloads[right-1])[7]) > 192:
            right -= 1
        if any(i in banks and not (left <= i < right and left + 1 < right)
               for i in range(start, end)):
            raise ValueError('a short filter bank needs a fused image chain')
        single_rgb = (left + 1 == right and ports[left][0] in rgb and stages[left][0][1] == 'conv'
                      and len(sections_of(payloads[left])[7]) == 192)
        if left + 1 >= right and not single_rgb:
            merged.extend(payloads[start:end])
            names.extend(ports[start:end])
            continue
        merged.extend(payloads[start:left])
        names.extend(ports[start:left])
        x, y = ports[left][0], ports[right-1][-1]
        compact = {i-left for i in banks if left <= i < right}
        # The two Add ports use different correction fields. Consume a
        # private projection in place, preserving its original port.
        add = None
        if right == end < len(stages) and uses[y] == 1 and stages[end][0][1] in ('add-u8', 'add-i8'):
            operands = ports[end][:-1]
            if operands == [y, x] or (operands == [x, y] and stages[end][0][1] == 'add-i8'):
                add = ports[end][-1], sections_of(payloads[end]), operands[1] == y
        result, output = _fuse(compiler, payloads[left:right], ports[left:right], tensors, x, y,
                               compact, add, stages[left:right], x in rgb)
        if result is None:
            merged.extend(payloads[left:end])
            names.extend(ports[left:end])
            continue
        if output != y:
            next(chains)  # Add is now part of the preceding image graph.
        merged.append(result)
        names.append(_external(compiler, result, tensors, x, output, rgb))
        merged.extend(payloads[right:end])
        names.extend(ports[right:end])
    if rgb:
        raise ValueError('packed RGB needs a fused input convolution')
    return merged, names, tensors


def _distinct_inputs(compiler, payloads, ports, tensors, inputs):
    """The loader requires disjoint buffers within one job. Share a copy
    across later jobs that need the same producer twice. Application inputs
    already have distinct storage for every binding.
    """
    models, names, copies = [], [], set()
    for model, (*args, y) in zip(payloads, ports, strict=True):
        seen = Counter()
        for i, x in enumerate(args):
            seen[x] += 1
            if x in inputs or seen[x] == 1:
                continue
            alias = args[i] = (x, seen[x])
            if alias in copies:
                continue
            t = tensors[x]
            cmd = {'1': 'concat-axis', '2': 'concat-u8', '3': 'concat-i8', '5': 'concat-q'}.get(t['format'])
            if not cmd:
                raise ValueError(f'no device copy for repeated input {x!r}')
            dims = t['sizes'].split(',')[:int(t['rank'])]
            params = [t[k] for k in ('scale', 'zero', 'fraction') if k in t]
            copy = subprocess.check_output([compiler, 'compile', cmd, *params, '0', t['rank'], *dims[::-1]])
            if _ports(compiler, [copy], [[x, alias]]) != {x: t, alias: t}:
                raise ValueError(f'copy changed device tensor for {x!r}')
            copies.add(alias)
            models.append(copy)
            names.append([x, alias])
        models.append(model)
        names.append([*args, y])
    return models, names


def compile_sequence(model, formats, compiler, directory, calibration=None, *, fuse=False):
    from onnx import TensorProto, helper
    from import_onnx import checked_graph, compile_args

    if directory.exists():
        raise ValueError('choose a new sequence directory')
    graph = checked_graph(model, infer=True)
    if graph.quantization_annotation and (formats is not None or calibration is not None):
        raise ValueError('cannot override annotated image formats')
    constants = {t.name: t for t in graph.initializer}
    inputs = {v.name: [] for v in graph.input}
    if constants.keys() & inputs.keys():
        raise ValueError('overridable initializers are unsupported')
    if formats is None and calibration is None:
        from conv_onnx import fold_qdq_convs
        fold_qdq_convs(graph, constants)
    values = {v.name: v for v in (*graph.input, *graph.value_info, *graph.output)}
    names = list(inputs) + [x for n in graph.node for x in n.output]
    if not graph.node or any(x not in values for x in names):
        raise ValueError('expected statically inferred sequence tensors')
    dtype = None
    converted = {}
    if formats is not None:
        if calibration is not None:
            raise ValueError('choose calibration samples or explicit formats')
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
    elif calibration is not None:
        samples = _samples(calibration, inputs)
        for name, data in samples.items():
            shape = tuple(d.dim_value for d in values[name].type.tensor_type.shape.dim)
            if not shape or not data.ndim or data.shape[1:] != shape[1:]:
                raise ValueError(f'calibration shape does not match {name!r}')
        from conv_onnx import _affine
        from quantize import fraction

        positions, storage = {}, {}
        remaining = Counter(x for node in graph.node for x in node.input)

        def bind(x, kind):
            # Preserve the producer's native port for every other reader,
            # including graph outputs. Convert once per requested representation.
            source = storage.setdefault(x, kind)
            if kind == source:
                return x
            alias = (x, kind)
            if alias not in produced:
                # Only fixed point connects to both half and affine bytes.
                via = x
                if 'q' not in (source, kind):
                    via, source = bind(x, 'q'), 'q'
                if x not in positions:
                    positions[x] = fraction(samples[x])
                fixed = [f'q{positions[x]}']
                other = ['f16']
                if 'u8' in (source, kind):
                    scale, zero = _affine(samples[x])
                    other = ['u8', format(scale, '.9g'), str(zero)]
                dims = [str(d.dim_value) for d in values[x].type.tensor_type.shape.dim]
                args = fixed + other if source == 'q' else other + fixed
                commands.append((['compile', 'convert', *dims, *args], None))
                ports.append([via, alias])
                produced.add(alias)
            return alias
    produced, commands, ports = set(), [], []

    def convert(x):
        if x in relu_inputs:
            return
        # Publish one converted output for all readers, including graph outputs.
        dims = [str(d.dim_value) for d in values[x].type.tensor_type.shape.dim]
        commands.append((['compile', 'convert', *dims, dtype[x], converted[x]], None))
        # A tuple cannot collide with an ONNX name during port checks.
        ports.append([x, (x,)])
        produced.add(x)

    def reader(x):
        return (x,) if x in converted else x

    readers = Counter(x for node in graph.node for x in node.input)
    readers.update(v.name for v in graph.output)
    # A private converted input can be clamped before rounding. Keep
    # shared codes (including graph outputs) unchanged for other readers.
    relu_inputs = {n.input[0] for n in graph.node if n.op_type == 'Relu'
                   and n.input[0] in converted and readers[n.input[0]] == 1
                   and converted[n.input[0]] == dtype[n.output[0]] != 'f16'}
    ranges = _code_ranges(graph, constants, values) if dtype is None and calibration is None else {}
    rgb = {}
    conv_inputs = {n.input[0] for n in graph.node if n.op_type == 'QLinearConv'}
    for nodes in stages(graph, dtype, converted, readers, values, fuse):
        # A private NHWC -> NCHW permutation can be absorbed into the
        # first filter's source strides. Never change a shared tensor.
        n = nodes[0]
        if (fuse and formats is None and calibration is None and len(nodes) == 1 and n.op_type == 'Transpose'
                and n.input[0] in inputs and readers[n.input[0]] == readers[n.output[0]] == 1
                and n.output[0] in conv_inputs and values[n.input[0]].type.tensor_type.elem_type == TensorProto.UINT8
                and values[n.input[0]].type.tensor_type.shape.dim[-1].dim_value == 3
                and any(a.name == 'perm' and list(a.ints) == [0, 3, 1, 2] for a in n.attribute)):
            rgb[n.output[0]] = n.input[0]
            continue
        local = {x for n in nodes for x in n.output}
        args = [x for n in nodes for x in n.input if x and x not in local]
        operands = [x for x in args if x not in constants]
        y = nodes[-1].output[0]
        for x in operands:
            if x in converted and x not in produced:
                convert(x)
        # Runtime operands may repeat, but ONNX graph parameters must be unique.
        # Resolve physical copies after lowering, when port types are known.
        part = helper.make_graph(nodes, y, [values[x] for x in operands], [values[y]],
                                 [constants[x] for x in dict.fromkeys(args) if x in constants])
        uses = ((n, i) for n in part.node for i, x in enumerate(n.input)
                if x and x not in local and x not in constants)
        for port, (node, i) in enumerate(uses):
            x = operands[port]
            if x not in operands[:port]:
                continue
            alias = f'{x}_copy{port}'
            while alias in values or alias in constants:
                alias += '_'
            part.input[port].name = node.input[i] = alias
        fragment = helper.make_model(part, ir_version=model.ir_version, opset_imports=model.opset_import)
        if calibration is None:
            ports.append([reader(x) for x in operands] + [y])
        if calibration is None and dtype is None:
            cmd, data = _encoded(fragment, values, ranges)
        elif dtype is not None:
            stage_formats = [converted.get(x, dtype[x]) for x in operands] + [dtype[y]]
            if len(nodes) == 2 and nodes[0].op_type in ('Mul', 'Add'):
                stage_formats.insert(-1, dtype[nodes[0].output[0]])
            if (len(nodes) == 1 and nodes[0].op_type == 'Relu' and len(operands) == 1
                    and stage_formats[0] == stage_formats[-1] != 'f16'):
                x = operands[0]
                if x in relu_inputs:
                    stage_formats[0] = dtype[x]
                    ports[-1][0] = x
                elif y in converted:
                    stage_formats[-1] = converted[y]
                    ports[-1][-1] = reader(y)
            cmd, data = compile_args(fragment, ','.join(stage_formats))
        else:
            (cmd, data), kind, storage[y] = _calibrated(fragment, operands, samples, positions,
                                                         storage, remaining[y])
            ports.append([bind(x, kind) for x in operands] + [y])
            for name in operands:
                remaining[name] -= 1
                if not remaining[name]:
                    del samples[name]
        commands.append((cmd, data))
        produced.add(y)
        if y in converted and ports[-1][-1] == y:
            convert(y)

    if any(v.name not in produced for v in graph.output):
        raise ValueError('sequence outputs must come from a compiled stage')
    payloads, ports, tensors = _lower(compiler, commands, ports, readers, fuse, rgb)
    payloads, ports = _distinct_inputs(compiler, payloads, ports, tensors, inputs)
    # Build links after fusion, preserving order for branches and shared inputs.
    sources, edges = {}, []
    for slot, (*args, y) in enumerate(ports):
        for port, x in enumerate(args):
            if x in sources:
                edges.append([sources[x], 0, slot, port])
            else:
                inputs[x].append([slot, port])
        sources[y] = slot
    if any(not bindings for bindings in inputs.values()):
        raise ValueError('expected every sequence input to have a consumer')
    outputs = {v.name: [sources[reader(y.name)], 0] for v, y in zip(model.graph.output, graph.output)}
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
