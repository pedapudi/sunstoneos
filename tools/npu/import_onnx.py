#!/usr/bin/env python3
"""Compile a static ONNX graph to an A733 network binary on stdout."""
import argparse
import math
import os
from pathlib import Path
import subprocess

CACHE = Path(os.environ.get('SUNSTONE_CACHE', '~/.cache/sunstoneos')).expanduser()
GLU = ('Split', 'Sigmoid', 'Mul')
SWISH = (('Sigmoid', 'Mul'), ('Swish',))
HALF_ACT = (('Sigmoid',), ('Tanh',))
DEEP = ('Mul', 'Add', 'Mul', 'Relu')
RELATIVE = ('Pad', 'Reshape', 'Slice', 'Reshape', 'Slice')
FORMATS = {
    RELATIVE: ('f32,f32',),
    **dict.fromkeys(HALF_ACT, ('f16,f16', 'f16,qO', 'qI,qO with positions 0..15')),
    **dict.fromkeys(SWISH, ('qI,qO with positions 0..15',)),
    ('Reciprocal',): ('f16,f16', *(f'q{i},q15' for i in range(16))),
    ('Floor',): ('f16,f16',),
    ('Exp',): ('f16,f16',),
    ('Sin',): ('f16,f16',),
    ('Gather',): ('f16,f16',),
    ('MaxPool',): ('f16,f16',),
    ('GlobalMaxPool',): ('f16,f16',),
    ('AveragePool',): ('qI,qO',),
    ('GlobalAveragePool',): ('qI,qO',),
    ('Resize',): ('f16,f16',),
    ('Concat',): ('the same f16 or qN on every port',),
    ('Pad',): ('qF,qF for equal positions',),
    ('Relu',): ('qF,qF for equal positions', 'f16,qO', 'qI,f16'),
    ('Add',): ('f16,f16,qY',),
    ('Sub',): ('f16,f16,qY',),
    ('Mul',): ('qA,qB,qY',),
    ('Mul', 'Add'): ('qX,qZ,f16,qM,qY',),
    ('Add', 'Mul'): ('f16,f16,qW,qM,qY',),
    ('MatMul',): ('qA,qB,qY (0 <= A + B - Y <= 126)',),
    ('MatMul', 'Relu'): ('qA,qB,qY (0 <= A + B - Y <= 126)',),
    ('Softmax',): ('f16,f16',),
    ('LayerNormalization',): ('qI,qO with I from 1 to 15 and O from 1 to 31',),
    GLU: ('qI,qO from q0 through q15',),
    DEEP: ('q13,q12,q13,q10',),
}


def layernorm(graph, shape, attrs):
    import numpy as np
    from onnx import numpy_helper

    node = graph.node[0]
    epsilon = float(np.float32(1e-5))
    if attrs.get('epsilon', epsilon) != epsilon or attrs.get('stash_type', 1) != 1:
        raise ValueError('LayerNormalization requires epsilon 1e-5 and float32 statistics')
    cols = shape[-1]
    # Bound scalar expansion by the hardware's 13-bit column field.
    if cols > 8191:
        raise ValueError('LayerNormalization columns must fit 13 bits')
    params = {t.name: t for t in graph.initializer}
    if (len(graph.input) != 1 or node.input[0] != graph.input[0].name
            or set(filter(None, node.input[1:])) != params.keys()):
        raise ValueError('expected constant LayerNormalization scale and bias shared across rows')
    # ONNX takes gamma then beta. The compiler reads beta first.
    gamma = numpy_helper.to_array(params[node.input[1]])
    beta = (numpy_helper.to_array(params[node.input[2]]) if len(node.input) > 2 and node.input[2]
            else np.zeros_like(gamma))
    vectors = [beta, gamma]
    if not all(np.isfinite(v).all() for v in vectors):
        raise ValueError('LayerNormalization scale and bias must be finite')
    # One affine vector applies to every row. Preserve rank to check ONNX broadcasting.
    row = (1,) * (len(shape) - 1) + (cols,)
    return b''.join(np.broadcast_to(v, row).astype('<f4').tobytes() for v in vectors)


def check_glu(graph, shapes):
    from onnx import numpy_helper

    split, sigmoid, mul = graph.node
    (rows, cols), output = shapes
    if (cols % 2 or output != (rows, cols // 2) or len(split.output) != 2
            or split.input[0] != graph.input[0].name or list(sigmoid.input) != [split.output[1]]
            or set(mul.input) != {split.output[0], sigmoid.output[0]}):
        raise ValueError('expected GLU a * Sigmoid(b) with two equal column halves a and b')
    # Before opset 13, Split sizes were attributes, not inputs.
    for attr in split.attribute:
        if ((attr.name == 'split' and list(attr.ints) != [cols // 2] * 2) or
                (attr.name == 'num_outputs' and attr.i != 2)):
            raise ValueError('expected two equal Split outputs')
    # Split without a sizes input divides the columns equally.
    if len(split.input) == 1 and not graph.initializer:
        return
    if len(graph.initializer) != 1 or list(split.input[1:]) != [graph.initializer[0].name]:
        raise ValueError('expected one constant Split sizes vector')
    sizes = graph.initializer[0]
    if tuple(sizes.dims) != (2,) or numpy_helper.to_array(sizes).tolist() != [cols // 2, cols // 2]:
        raise ValueError('expected two constant split sizes of COLS/2')


def relative_shift(graph, shapes):
    """Check the zero-left-pad and two crops of the FP32 score plane."""
    from onnx import TensorProto, helper, numpy_helper

    if len(graph.input) != 1:
        raise ValueError('expected one relative-shift input')
    (heads, frames, width), output = shapes
    if width != 2 * frames - 1 or output != (heads, frames, frames):
        raise ValueError('expected relative shift [H,T,2T-1] to [H,T,T]')
    params = {t.name: t for t in graph.initializer}
    expected = (([0, 0, 1, 0, 0, 0], 0.), ([heads, 2 * frames, frames],),
                ([1], [2 * frames], [1]), ([heads, frames, width],), ([0], [frames], [2]))
    source = graph.input[0].name
    for node, values in zip(graph.node, expected):
        attrs = {a.name: helper.get_attribute_value(a) for a in node.attribute}
        if (attrs and (node.op_type != 'Pad' or attrs != {'mode': b'constant'})
                or len(node.input) != 1 + len(values) or node.input[0] != source):
            raise ValueError('expected consecutive relative-shift operations')
        for name, value in zip(node.input[1:], values):
            tensor = params.get(name)
            dtype = TensorProto.FLOAT if isinstance(value, float) else TensorProto.INT64
            if tensor is None or tensor.data_type != dtype or numpy_helper.to_array(tensor).tolist() != value:
                raise ValueError(f'unexpected {node.op_type} parameter {name!r}')
        source = node.output[0]
    return ['compile', 'relative-shift', str(heads), str(frames)], None


def reindex(graph, shapes, attrs, position=None):
    from onnx import TensorProto, numpy_helper

    node = graph.node[0]
    params = {t.name: t for t in graph.initializer}
    if (len(graph.input) != 1 or node.input[0] != graph.input[0].name
            or params.keys() != {name for name in node.input[1:] if name}):
        raise ValueError(f'{node.op_type} requires one data input and constant parameters')

    def constant(position, dims, *types):
        tensor = params.get(node.input[position]) if position < len(node.input) else None
        if tensor is None or tensor.data_type not in types or tuple(tensor.dims) != dims:
            dtype = ' or '.join(TensorProto.DataType.Name(t) for t in types)
            raise ValueError(f'expected constant {dtype} of shape {dims} at {node.op_type} input {position}')
        return numpy_helper.to_array(tensor)

    source, output = shapes
    if node.op_type == 'Gather':
        axis = attrs.get('axis', 0)
        if axis < 0:
            axis += len(source)
        dims = tuple(params[node.input[1]].dims)
        if not 0 <= axis < len(source) or output != source[:axis] + dims + source[axis + 1:]:
            raise ValueError('expected Gather to replace the selected axis with the index shape')
        rows = source[axis]
        indices = constant(1, dims, TensorProto.INT64, TensorProto.INT32)
        # Preserve negative ONNX indices. Check the range before narrowing to int32.
        limit = min(rows, 2**31)
        if (indices < -limit).any() or (indices >= limit).any():
            raise ValueError('Gather indices must fit signed int32 and select valid rows')
        args = ['compile', 'gather-axis', str(axis), str(len(source)), *map(str, source + dims)]
        return args, indices.astype('<i4').tobytes()

    batch, channels, height, width = source
    if batch != 1:
        raise ValueError('expected one NCHW image')
    if node.op_type == 'Pad':
        axes = list(range(4))
        if len(node.input) >= 4 and node.input[3]:
            dims = tuple(params[node.input[3]].dims)
            if len(dims) != 1:
                raise ValueError('expected a vector of Pad axes')
            axes = constant(3, dims, TensorProto.INT32, TensorProto.INT64).tolist()
            if any(i < -4 or i >= 4 for i in axes):
                raise ValueError('invalid Pad axis')
            axes = [i % 4 for i in axes]
        pads = constant(1, (2 * len(axes),), TensorProto.INT64).tolist()
        starts, ends = [0] * 4, [0] * 4
        for i, axis in enumerate(axes):
            starts[axis], ends[axis] = pads[i], pads[i + len(axes)]
        if (attrs.get('mode', b'constant') != b'constant' or len(set(axes)) != len(axes)
                or any(starts[:2] + ends[:2])
                or output != tuple(d + a + b for d, a, b in zip(source, starts, ends))):
            raise ValueError('expected constant spatial Pad with matching output shape')
        code = 0
        if len(node.input) >= 3 and node.input[2]:
            value = constant(2, (), TensorProto.FLOAT).item()
            try:
                code = round(math.ldexp(value, position))
            except OverflowError as exc:
                raise ValueError('Pad value exceeds fixed-point range') from exc
            if not -32768 <= code <= 32767:
                raise ValueError('Pad value exceeds fixed-point range')
        args = [width, height, channels, position, *starts[2:], *ends[2:], code]
        return ['compile', 'pad', *map(str, args)], None
    else:
        attrs.setdefault('mode', b'nearest')
        axes = attrs.pop('axes', [0, 1, 2, 3])
        if (attrs != dict(mode=b'nearest', coordinate_transformation_mode=b'asymmetric', nearest_mode=b'floor')
                or not axes or any(i < -4 or i >= 4 for i in axes)
                or len({i % 4 for i in axes}) != len(axes) or source[:2] != output[:2]
                or max(*source[2:], *output[2:]) > 65535):
            raise ValueError('expected spatial nearest Resize with asymmetric coordinates and floor rounding')
        if node.input[1]:
            constant(1, (0,), TensorProto.FLOAT)
        expected = list(source)
        if len(node.input) == 4 and node.input[3]:
            if node.input[2]:
                constant(2, (0,), TensorProto.FLOAT)
            for axis, size in zip(axes, constant(3, (len(axes),), TensorProto.INT64)):
                expected[axis] = int(size)
        else:
            for axis, scale in zip(axes, constant(2, (len(axes),), TensorProto.FLOAT).tolist()):
                if not 0 < scale < float('inf') or (axis % 4 < 2 and scale != 1):
                    raise ValueError('expected positive spatial Resize scales')
                # Rounding the output size down can change which pixels the
                # scale selects. Only substitute sizes for equivalent scales.
                num, den = scale.as_integer_ratio()
                n = source[axis]
                m = expected[axis] = n * num // den
                if m != output[axis] or (n * num != m * den and
                        any(x * den // num != x * n // m for x in range(m))):
                    raise ValueError('Resize scales must select the same pixels as the output sizes')
        if tuple(expected) != output:
            raise ValueError('Resize sizes must match the output tensor')
        return ['compile', 'resize', *map(str, (width, height, channels, output[3], output[2]))], None
    return ['compile', node.op_type.lower(), str(width), str(height), str(channels)], None


def _canonical_graph(graph):
    """Inline tensor constants and propagate aliases without changing the caller's model."""
    if not any(n.op_type in ('Constant', 'Identity') or '' in n.output for n in graph.node):
        return graph
    from copy import deepcopy
    graph = deepcopy(graph)
    aliases = {}
    removed = set()
    nodes = []
    for node in graph.node:
        while node.output and not node.output[-1]:
            node.output.pop()
        for i, name in enumerate(node.input):
            node.input[i] = aliases.get(name, name)
        if node.op_type == 'Identity':
            aliases[node.output[0]] = node.input[0]
        elif node.op_type == 'Constant' and len(node.attribute) == 1 and node.attribute[0].name == 'value':
            tensor = graph.initializer.add()
            tensor.CopyFrom(node.attribute[0].t)
            tensor.name = node.output[0]
        else:
            nodes.append(node)
            continue
        removed.add(node.output[0])
    del graph.node[:]
    graph.node.extend(nodes)
    for value in graph.output:
        value.name = aliases.get(value.name, value.name)
    outputs = {v.name for v in graph.output}
    keep = [v for v in graph.value_info if v.name not in removed and v.name not in outputs]
    del graph.value_info[:]
    graph.value_info.extend(keep)
    return graph


def checked_graph(model, infer=False):
    import onnx

    graph = model.graph
    if (model.functions or model.training_info or graph.sparse_initializer
            or (graph.quantization_annotation and not infer)
            or len(model.opset_import) != 1 or model.opset_import[0].domain or any(n.domain for n in graph.node)
            or not 1 <= model.opset_import[0].version <= onnx.defs.onnx_opset_version()):
        raise ValueError('expected a static graph in a known default ONNX opset')
    if not graph.input or not graph.output:
        raise ValueError('expected runtime inputs and outputs')
    # Validate names and inferred types before eliminating aliases or rewriting constants.
    onnx.checker.check_model(model, full_check=not infer)
    if infer:
        graph = onnx.shape_inference.infer_shapes(model, check_type=True, strict_mode=True).graph
    return _canonical_graph(graph)


def softmax_width(shape, axis, version):
    """Return the contiguous reduction width, preserving logical ranks."""
    if not -len(shape) <= axis < len(shape):
        raise ValueError('Softmax axis outside input')
    axis %= len(shape)
    # Earlier opsets normalize the flattened suffix. Since opset 13
    # following dimensions must be singleton for the same contiguous read.
    if version >= 13 and any(d != 1 for d in shape[axis + 1:]):
        raise ValueError('Softmax needs contiguous rows')
    return math.prod(shape[axis:])


def quantized_binary(graph, shapes, dtype):
    from onnx import TensorProto
    from conv_onnx import scalar_affine

    a, b, binary, out = graph.node
    # The Add descriptor centers its two ports differently.
    # Keep each affine with its declared input even if the DQs are reversed.
    if len(graph.input) == 2 and a.input and a.input[0] != graph.input[0].name:
        a, b = b, a
    params = {t.name: t for t in graph.initializer}
    channel = binary.op_type == 'Mul' and shapes[1] == (*shapes[0][:2], 1, 1) and shapes[1] != shapes[0]
    if (len(graph.input) != 2 or len(graph.output) != 1 or shapes[0] != shapes[-1] or shapes[0][0] != 1
            or (not channel and shapes[1] != shapes[0])
            or any(n.attribute for n in graph.node)
            or any(len(n.input) != 3 for n in (a, b, out))
            or [a.input[0], b.input[0]] != [t.name for t in graph.input]
            or set(binary.input) != {a.output[0], b.output[0]}
            or out.input[0] != binary.output[0] or out.output[0] != graph.output[0].name
            or {name for node in (a, b, out) for name in node.input[1:]} != params.keys()):
        raise ValueError('expected compatible byte images, private dequantizations, Add or Mul and quantization')
    _, c, h, w = shapes[0]
    kind = binary.op_type.lower() + ('-i8' if dtype == TensorProto.INT8 else '-u8')
    args = ['compile', kind, str(w), str(h), str(c)]
    for node in (a, b, out):
        s, z = scalar_affine(*(params[name] for name in node.input[1:]), dtype=dtype)
        args.extend((format(s, '.9g'), str(z)))
    if channel:
        args.append('channel')
    return args, b''


def concat_args(graph, version, formats, affine=(1, 0)):
    from onnx import TensorProto

    node = graph.node[0]
    if (graph.initializer or not 1 <= len(graph.input) <= 8 or len(graph.output) != 1
            or list(node.input) != [v.name for v in graph.input] or node.output[0] != graph.output[0].name):
        raise ValueError('expected one to eight runtime Concat inputs in graph order and one output')
    ports = [v.type.tensor_type for v in (*graph.input, *graph.output)]
    dtype = ports[0].elem_type
    if any(v.elem_type != dtype for v in ports):
        raise ValueError('Concat must preserve the tensor type')
    if dtype in (TensorProto.INT8, TensorProto.UINT8) and formats is None:
        # Raw integer tensors have no implicit rescaling.
        scale, zero = affine
        cmd = ['concat-i8' if dtype == TensorProto.INT8 else 'concat-u8', format(scale, '.9g'), str(zero)]
    else:
        parts = (formats or '').split(',')
        fmt = parts[0]
        if (dtype != TensorProto.FLOAT or parts != [fmt] * len(ports)
                or (fmt != 'f16' and (not fmt.startswith('q') or not -2**31 <= int(fmt[1:]) < 2**31))):
            raise ValueError('expected the same f16 or qN format on every float Concat port')
        cmd = ['concat-axis'] if fmt == 'f16' else ['concat-q', fmt[1:]]
    shapes = [tuple(d.dim_value for d in v.shape.dim) for v in ports]
    rank = len(shapes[0])
    axis = next((a.i for a in node.attribute if a.name == 'axis'), 1)
    if (not 1 <= rank <= 6 or not (-rank if version >= 11 else 0) <= axis < rank
            or any(len(s) != rank or min(s) <= 0 for s in shapes)):
        raise ValueError('expected static Concat tensors of equal rank and a valid axis')
    axis %= rank
    expected = list(shapes[0])
    expected[axis] = sum(s[axis] for s in shapes[:-1])
    if tuple(expected) != shapes[-1] or any(
            s[j] != expected[j] for s in shapes[:-1] for j in range(rank) if j != axis):
        raise ValueError('Concat inputs must agree outside the selected axis and sum to the output')
    return ['compile', *cmd, str(axis), str(rank),
            *(str(d) for shape in shapes[:-1] for d in shape)], None


def compile_args(model, formats, affine=None, calibration=None, weight_scales=None, *, positions=None):
    import onnx

    graph = checked_graph(model)
    ops = tuple(node.op_type for node in graph.node)
    chain = ops == ('Conv', 'Relu', 'Conv', 'Relu')
    qbinary = (len(ops) == 4 and ops[:2] == ('DequantizeLinear', 'DequantizeLinear')
               and ops[2] in ('Add', 'Mul') and ops[3] == 'QuantizeLinear')
    qlinear = ops == ('QLinearConv',)
    quantized = qlinear or qbinary
    conv = qlinear or chain or ops in (('Conv',), ('Conv', 'Conv'), ('Conv', 'Relu'),
                            ('Conv', 'MaxPool'), ('Conv', 'Relu', 'MaxPool'))
    classifier = isinstance(calibration, dict) and ops in (
        ('Flatten', 'Gemm'), ('Flatten', 'MatMul'), ('Flatten', 'MatMul', 'Add'))
    dense = (classifier or ops in (('MatMul', 'Add'), ('Transpose', 'MatMul', 'Add'), ('Gemm',))
             or (ops in (('MatMul',), ('Transpose', 'MatMul')) and len(graph.input) == 1))
    product = not dense and ops in (('MatMul',), ('MatMul', 'Relu'))
    binary = ops in (('Add',), ('Sub',), ('Mul',))
    arithmetic = ops in (('Mul', 'Add'), ('Add', 'Mul'))
    average = ops in (('AveragePool',), ('GlobalAveragePool',))
    pool = average or ops in (('MaxPool',), ('GlobalMaxPool',))
    image = ops in (('Pad',), ('Resize',))
    remap = image or ops in (('Gather',), RELATIVE)
    if not (qbinary or conv or dense or ops in FORMATS):
        raise ValueError(f"unsupported ONNX graph: {' → '.join(ops)}")
    # Early Add, Mul, Sub and Gemm use explicit broadcasting attributes.
    # The Pad and Resize lowerings consume the later input-form parameters.
    version = model.opset_import[0].version
    if (version < 7 and set(ops) & {'Add', 'Sub', 'Mul', 'Gemm'}) or (version < 11 and 'Pad' in ops):
        raise ValueError('unsupported legacy broadcasting or padding schema')
    inputs = [v.name for v in graph.input]
    dtype = onnx.TensorProto.INT64 if ops == GLU else onnx.TensorProto.FLOAT
    if any(t.data_location or t.external_data or t.HasField('segment') or t.name in inputs
           or (not (remap or quantized) and t.data_type != dtype) for t in graph.initializer):
        raise ValueError('expected inline constants of the operator parameter type')
    if quantized:
        if any(v is not None for v in (formats, affine, calibration, weight_scales)):
            raise ValueError('quantized graph uses the quantization parameters in the model')
    elif conv:
        if not affine and calibration is None:
            raise ValueError('Conv requires --affine or --calibrate FILE')
        if weight_scales is not None:
            raise ValueError('--weight-scales applies only to dense projections')
    elif dense:
        if calibration is None:
            raise ValueError('a dense projection requires --calibrate FILE')
    elif product:
        parts = (formats or '').split(',')
        if len(parts) != 3 or any(not q.startswith('q') or not -2**31 <= int(q[1:]) < 2**31 for q in parts):
            raise ValueError('MatMul requires three signed fixed-point positions')
        a, b, y = (int(q[1:]) for q in parts)
        if not 0 <= a + b - y <= 126:
            raise ValueError('MatMul requires a normal binary32 multiplier no greater than one')
    elif binary or arithmetic:
        parts = (formats or '').split(',')
        expected = FORMATS[ops][0].split(',')
        fixed = [q for q, fmt in zip(parts, expected) if fmt != 'f16']
        if (len(parts) != len(expected) or graph.initializer or len(graph.input) != len(ops) + 1
                or any(q != 'f16' for q, fmt in zip(parts, expected) if fmt == 'f16')
                or any(not q.startswith('q') or not -2**31 <= int(q[1:]) < 2**31 for q in fixed)):
            raise ValueError(f"{'-'.join(ops)} requires --formats {FORMATS[ops][0]}")
    elif average and calibration is not None:
        if formats is not None or affine is not None or weight_scales is not None:
            raise ValueError('calibrated AveragePool takes only image samples')
    elif average:
        parts = (formats or '').split(',')
        if len(parts) != 2 or any(not q.startswith('q') or not -2**31 <= int(q[1:]) < 2**31 for q in parts):
            raise ValueError('AveragePool requires two fixed-point positions')
    elif ops in (('Relu',), ('Pad',)):
        parts = (formats or '').split(',')
        if ops == ('Relu',) and len(parts) == 2 and parts.count('f16') == 1:
            side = parts.index('f16')
            fixed = parts[1 - side]
            if (graph.initializer or not fixed.startswith('q') or
                    not 0 <= int(fixed[1:]) <= (126 if side else 112)):
                raise ValueError('ReLU needs a supported binary16 conversion')
        elif (len(parts) != 2 or parts[0] != parts[1] or not parts[0].startswith('q')
              or (graph.initializer and not remap)
              or not -2**31 <= int(parts[0][1:]) < 2**31):
            raise ValueError(f'{ops[0]} requires matching signed 32-bit fixed-point positions')
    elif ops in SWISH + HALF_ACT:
        parts = (formats or '').split(',')
        fixed = {f'q{i}' for i in range(16)}
        if (graph.initializer or len(parts) != 2 or
                not (set(parts) <= fixed or (ops in HALF_ACT and parts[0] == 'f16'
                                             and parts[1] in fixed | {'f16'}))):
            raise ValueError(f"expected {' or '.join(FORMATS[ops])}")
    elif ops in (GLU, ('LayerNormalization',)):
        parts = (formats or '').split(',')
        lo, hi = (0, 15) if ops == GLU else (1, 31)
        if (len(parts) != 2 or parts[0] not in {f'q{i}' for i in range(lo, 16)}
                or parts[1] not in {f'q{i}' for i in range(lo, hi + 1)}):
            raise ValueError(f'expected input q{lo}..q15 and output q{lo}..q{hi}')
    elif ops == ('Concat',):
        if affine is not None or calibration is not None or weight_scales is not None:
            raise ValueError('Concat copies codes without recalibration')
        return concat_args(graph, version, formats)
    elif formats not in FORMATS[ops]:
        raise ValueError(f"{'-'.join(ops)} requires --formats {' or '.join(FORMATS[ops])}")
    elif graph.initializer and not remap and ops not in (GLU, ('LayerNormalization',)):
        raise ValueError('expected graph inputs without constants')

    rank = 4 if qbinary or conv or pool or image else 3 if ops == RELATIVE else 2

    if product:
        if len(inputs) != 2 or graph.initializer:
            raise ValueError('MatMul requires two runtime operands')
        rank = None

    if binary or arithmetic or ops in (
            ('Softmax',), ('LayerNormalization',), ('Relu',), *HALF_ACT, *SWISH,
            ('Floor',), ('Exp',), ('Sin',), ('Reciprocal',)):
        rank = len(graph.input[0].type.tensor_type.shape.dim)
        if not 1 <= rank <= 6:
            raise ValueError('expected a tensor with one to six NBG dimensions')

    element = onnx.TensorProto.UINT8 if quantized else onnx.TensorProto.FLOAT
    if quantized and graph.input[0].type.tensor_type.elem_type == onnx.TensorProto.INT8:
        element = onnx.TensorProto.INT8

    def shape(value):
        tensor = value.type.tensor_type
        dims = tuple(d.dim_value for d in tensor.shape.dim)
        valid_rank = 2 <= len(dims) <= 6 if product else len(dims) == rank
        if classifier and value.name == inputs[0]:
            valid_rank = len(dims) == 4
        if binary or ops == ('Gather',):
            valid_rank = 1 <= len(dims) <= 6
        if tensor.elem_type != element or not valid_rank or min(dims) <= 0:
            expected = 'rank 2 to 6' if product else 'rank 1 to 6' if binary or ops == ('Gather',) else f'rank {rank}'
            kind = onnx.TensorProto.DataType.Name(element).lower() if quantized else 'float32'
            raise ValueError(f'expected a static {expected} {kind} tensor for {value.name!r}')
        return dims

    shapes = [shape(v) for v in (*graph.input, *graph.output)]
    if qbinary:
        return quantized_binary(graph, shapes, element)
    if conv:
        from conv_onnx import convolution
        return convolution(graph, shapes, affine, shape, chain=chain, calibration=calibration)
    if len(graph.output) != 1 or list(graph.node[-1].output) != [graph.output[0].name]:
        raise ValueError('final result must match the graph output')
    if ops == RELATIVE:
        return relative_shift(graph, shapes)
    if dense:
        from quantize import linear
        return linear(graph, shapes, shape, calibration, weight_scales, positions)
    # All supported intermediates have the final output's shape, including both Split halves.
    intermediates = {name for node in graph.node[:-1] for name in node.output}
    for value in graph.value_info:
        if value.name not in intermediates or shape(value) != shapes[-1]:
            raise ValueError('expected an intermediate with the output shape and type')
        intermediates.remove(value.name)
    first = graph.node[0]
    attrs = {a.name: onnx.helper.get_attribute_value(a) for a in first.attribute}
    if binary:
        from numpy import broadcast_shapes
        left, right, output = shapes
        if ((list(first.input) != inputs and (ops == ('Sub',) or list(first.input) != inputs[::-1]))
                or output != broadcast_shapes(left, right)):
            raise ValueError('expected compatible pointwise operands and broadcast output')
        args = ['compile', first.op_type.lower(), *map(str, left)]
        if left != right:
            args.extend(['x', *map(str, right)])
        return args + fixed, None
    if pool:
        if len(inputs) != 1 or list(first.input) != inputs or graph.initializer:
            raise ValueError('pooling requires one runtime image')
        (batch, channels, h, w), output = shapes
        kh, kw = (h, w) if ops[0].startswith('Global') else attrs['kernel_shape']
        sh, sw = attrs.get('strides', [1, 1])
        if (batch != 1 or not 1 <= kw <= w or not 1 <= kh <= h or sh != sw or sh not in (1, 2)
                or attrs.get('auto_pad', b'NOTSET') not in (b'NOTSET', b'VALID')
                or any(attrs.get('pads', [])) or attrs.get('ceil_mode', 0)
                or attrs.get('dilations', [1, 1]) != [1, 1]
                or output != (1, channels, 1 + (h - kh) // sh, 1 + (w - kw) // sw)):
            raise ValueError('expected valid NCHW pooling with equal spatial strides and floor output size')
        if average and calibration is not None:
            from conv_onnx import average_pool
            return average_pool(first, shapes[0], kh, kw, sh, calibration)
        if not average and (kw != kh or kw not in (2, 3)):
            raise ValueError('MaxPool requires a 2x2 or 3x3 kernel')
        params = [kw, kh, sw, *(q[1:] for q in parts)] if average else [kw, sw]
        return ['compile', 'avgpool' if average else 'maxpool', *map(str, (w, h, channels, *params))], None
    if remap:
        return reindex(graph, shapes, attrs, int(parts[0][1:]) if ops == ('Pad',) else None)
    if ops == ('Softmax',):
        if shapes[0] != shapes[1] or list(first.input) != inputs:
            raise ValueError('Softmax must preserve the input shape')
        cols = softmax_width(shapes[0], attrs.get('axis', 1 if version < 13 else -1), version)
        return ['compile', 'softmax', *map(str, shapes[0]), f'cols={cols}'], None
    default_axis = 0 if ops == GLU else -1
    if attrs.get('axis', default_axis) not in (-1, len(shapes[0]) - 1):
        raise ValueError('expected operation over the final axis')

    # Tensor positions refer to graph inputs even for commutative nodes.
    if product:
        left, right, output = shapes
        from numpy import broadcast_shapes
        batch = broadcast_shapes(left[:-2], right[:-2])
        if ((len(ops) == 2 and list(graph.node[1].input) != [first.output[0]])
                or list(first.input) != inputs or left[-1] != right[-2]
                or output != batch + (left[-2], right[-1])):
            raise ValueError('expected MatMul in graph order with broadcast-compatible batch dimensions')
        return ['compile', 'matmul-relu' if len(ops) == 2 else 'matmul',
                *map(str, left), 'x', *map(str, right), *(f[1:] for f in parts)], None

    if ops == GLU:
        rows, cols = shapes[0]
        check_glu(graph, shapes)
        return ['compile', 'glu', str(rows), str(cols), *(f[1:] for f in parts)], None
    if len(set(shapes)) != 1:
        raise ValueError('all tensor shapes must match without broadcasting')
    if ops == ('LayerNormalization',):
        args = ['compile', 'layernorm', *map(str, shapes[0]), *(f[1:] for f in parts)]
        return args, layernorm(graph, shapes[0], attrs)

    op = '-'.join(ops).lower()
    if ops == ('Swish',) and attrs.get('alpha', 1) != 1:
        raise ValueError('expected Swish with alpha=1')
    if ops == ('Sigmoid', 'Mul'):
        if len(inputs) != 1 or set(graph.node[1].input) != {inputs[0], first.output[0]}:
            raise ValueError('expected Swish x * Sigmoid(x)')
        op = 'swish'
    elif ops == DEEP:
        _, add, mul, relu = graph.node
        if (len(inputs) != 3 or list(add.input) != [first.output[0], inputs[2]]
                or list(mul.input) != [inputs[2], add.output[0]] or list(relu.input) != [mul.output[0]]):
            raise ValueError('expected Relu(w * ((x * z) + w)) in input order x, z, w')
        inputs.pop()
        op = 'deep'
    elif arithmetic:
        extra = inputs.pop()
        intermediate = first.output[0]
        operands = list(graph.node[1].input)
        if operands not in ([extra, intermediate], [intermediate, extra]):
            raise ValueError('expected the intermediate and third input as operands')
        # Signed code multiplication is commutative. Always read the
        # stored sum from the second input of the multiply descriptor.
        if operands[0] == extra or ops[1] == 'Mul':
            op += '-rhs'
    if list(first.input) != inputs:
        raise ValueError('node operands must match graph inputs in order')
    args = ['compile', op, *map(str, shapes[0])]
    if arithmetic or ops in SWISH + HALF_ACT or (op == 'relu' and 'f16' in parts):
        args.extend(parts)
    elif op in ('relu', 'reciprocal'):
        args.append('f16' if formats == 'f16,f16' else formats.split(',')[0][1:])
    return args, None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('model', type=Path, nargs='?',
                        help='static ONNX graph (QLinearConv needs no quantization flags)')
    quant = parser.add_mutually_exclusive_group()
    quant.add_argument('--formats', metavar='IN[,...],[MID,]OUT',
                       help='Target formats in graph order. f16 is IEEE binary16. '
                            'qN represents signed int16 times 2^-N. qM describes the stored intermediate. '
                            + '. '.join(f"{'-'.join(ops)} uses {' or '.join(options)}"
                                        for ops, options in FORMATS.items()) + '.')
    quant.add_argument('--affine', nargs='+', metavar='VALUE',
                       help='Supply XS XZ WS WZ YS YZ per UINT8 Conv in graph order. '
                            'For INT8 Conv supply XS XZ YS YZ per node. '
                            'S is the scale and Z the zero point for input X, weights W and output Y.')
    quant.add_argument('--calibrate', type=Path, metavar='FILE',
                       help='Float32 .npy samples. Use rows [M,K] for MatMul-Add or Gemm, or images [N,C,H,W] '
                            'for UINT8 AveragePool, GlobalAveragePool, one Conv with optional Relu and MaxPool, '
                            'or two Conv-ReLU stages.')
    parser.add_argument('--weight-scales', type=Path, metavar='FILE',
                        help='Dense float32 scales [N] in a .npy file (default per-channel max/127).')
    parser.add_argument('--sequence', type=Path, metavar='DIR',
                        help='Emit a resident pack, queue edges and NPU declaration. List formats of '
                             'inputs followed by every node output after Identity and Constant removal, '
                             'use --calibrate with .npy samples or .npz arrays by input name, or omit flags for a quantized model. '
                             'Quote f16>qN or qN>f16 in --formats to convert a value for all consumers.')
    parser.add_argument('--fuse', action='store_true',
                        help='Fuse private pointwise arithmetic pairs or calibrated and prequantized image chains.')
    parser.add_argument('--compiler', default=CACHE / 'build/npu-toolkit/npucc',
                        help='path to npucc (default %(default)s)')
    args = parser.parse_args()
    # --affine consumes a trailing model path along with its scale/zero pairs.
    if args.model is None:
        if not args.affine or len(args.affine) % 2 == 0:
            parser.error('expected an ONNX model')
        args.model = Path(args.affine.pop())
    if args.fuse and args.sequence is None:
        parser.error('--fuse requires --sequence')
    if args.weight_scales and not args.calibrate:
        parser.error('--weight-scales requires --calibrate')
    try:
        import onnx
        from google.protobuf.message import DecodeError
    except ImportError as error:
        parser.error(f'ONNX import requires the Python onnx package ({error})')
    try:
        model = onnx.load_model_from_string(args.model.read_bytes())
        if args.sequence is not None:
            if args.affine or args.weight_scales:
                parser.error('--sequence takes --formats or --calibrate without --weight-scales')
            from sequence import compile_sequence
            compile_sequence(model, args.formats, args.compiler, args.sequence, args.calibrate, fuse=args.fuse)
            return 0
        command, data = compile_args(model, args.formats, args.affine, args.calibrate, args.weight_scales)
        return subprocess.run([args.compiler, *command], input=data).returncode
    except (OSError, ValueError, subprocess.CalledProcessError, FloatingPointError, DecodeError, onnx.checker.ValidationError, onnx.shape_inference.InferenceError) as error:
        parser.error(str(error))


if __name__ == '__main__':
    raise SystemExit(main())
