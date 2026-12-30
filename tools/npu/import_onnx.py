#!/usr/bin/env python3
"""Compile a static ONNX graph to an A733 network binary on stdout."""
import argparse
import math
from pathlib import Path
import subprocess

from graph_pack import native_compiler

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
    ('Add',): ('f16,f16,qY', 'f16,f16,f16'),
    ('Sub',): ('f16,f16,qY', 'f16,f16,f16'),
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


def _canonical_graph(graph, *, keep_outputs=False):
    """Inline tensor constants and propagate aliases without changing the caller's model."""
    if not any(n.op_type in ('Constant', 'Identity') or '' in n.output for n in graph.node):
        return graph
    from copy import deepcopy
    graph = deepcopy(graph)
    aliases = {}
    removed = set()
    nodes = []
    inputs = {v.name for v in graph.input}
    outputs = {v.name for v in graph.output}
    for node in graph.node:
        while node.output and not node.output[-1]:
            node.output.pop()
        for i, name in enumerate(node.input):
            node.input[i] = aliases.get(name, name)
        if node.op_type == 'Identity' and not (node.output[0] in outputs and (keep_outputs or node.input[0] in inputs)):
            aliases[node.output[0]] = node.input[0]
        elif (node.op_type == 'Constant' and len(node.attribute) == 1
              and node.attribute[0].name in ('value_int', 'value_ints', 'value_float', 'value_floats')):
            from onnx import TensorProto, helper
            attr = node.attribute[0]
            data = helper.get_attribute_value(attr)
            scalar = not attr.name.endswith('s')
            kind = TensorProto.INT64 if 'int' in attr.name else TensorProto.FLOAT
            graph.initializer.append(helper.make_tensor(node.output[0], kind, [] if scalar else [len(data)],
                                                        [data] if scalar else data))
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
    for annotation in graph.quantization_annotation:
        annotation.tensor_name = aliases.get(annotation.tensor_name, annotation.tensor_name)
        for parameter in annotation.quant_parameter_tensor_names:
            parameter.value = aliases.get(parameter.value, parameter.value)
    outputs = {v.name for v in graph.output}
    keep = [v for v in graph.value_info if v.name not in removed and v.name not in outputs]
    del graph.value_info[:]
    graph.value_info.extend(keep)
    return graph


def _fold_shapes(model, graph):
    """Fold shape calculations and static coefficients without reading a runtime value."""
    from collections import Counter
    import numpy as np
    from onnx import TensorProto, defs, helper, numpy_helper, shape_inference
    from sequence import _POINTWISE

    version = model.opset_import[0].version
    views = {'Squeeze', 'Unsqueeze', 'Flatten', 'Reshape'}
    arithmetic = {'Add': np.add, 'Sub': np.subtract, 'Mul': np.multiply, 'Abs': np.abs, 'Neg': np.negative}
    expressions = views | arithmetic.keys() | {'Gather', 'Slice', 'Concat', 'Cast', 'Div', 'Mod', 'Range', 'Transpose',
                                               'Equal', 'Less', 'Greater', 'And', 'Or', 'Not', 'Where',
                                               'ConstantOfShape', 'Expand', 'ReduceProd'}
    signed = (TensorProto.INT32, TensorProto.INT64)
    indices = signed + (TensorProto.BOOL,)
    floats = (TensorProto.FLOAT, TensorProto.FLOAT16, TensorProto.BFLOAT16, TensorProto.DOUBLE)
    # Packed initializers use one byte per element in the ONNX evaluator.
    packed = {code: 1 for name, code in TensorProto.DataType.items() if name.startswith('FLOAT8')}
    for name, count in (('INT4', 2), ('UINT4', 2), ('FLOAT4E2M1', 2), ('INT2', 4), ('UINT2', 4)):
        if hasattr(TensorProto, name):
            packed[getattr(TensorProto, name)] = count
    quantization = {'QuantizeLinear', 'DequantizeLinear'}
    coefficients = views | arithmetic.keys() | {'Cast', 'Neg', 'Abs', 'Sqrt', 'Div', 'Reciprocal', 'Transpose',
                                              'Gather', 'Slice', 'Min', 'Max', 'ConstantOfShape', 'ReduceMax',
                                              'ReduceMin', 'Where', 'Equal', 'Less', 'Floor', 'Ceil'}
    # The byte lookup compiler already identifies deterministic elementwise
    # functions. Evaluate their float32 coefficients at the source opset.
    pointwise = _POINTWISE - coefficients
    foldable = expressions | coefficients | pointwise | quantization
    constants = {t.name: t for t in graph.initializer}
    integers = {x for x, t in constants.items() if t.data_type in signed}
    if version < 7 or not any(n.op_type in views | {'Shape', 'Size', 'OptionalHasElement'}
                              or (n.op_type in foldable and n.input[0] in constants)
                              for n in graph.node):
        return graph
    if (len(constants) != len(graph.initializer) or constants.keys() & {v.name for v in graph.input}
            or any(t.data_location or t.external_data or t.HasField('segment') for t in constants.values())):
        raise ValueError('shape folding requires unique inline, non-overridable constants')
    types = {v.name: v.type for v in (*graph.input, *graph.value_info, *graph.output)}
    types.update({x: helper.make_tensor_type_proto(t.data_type, t.dims) for x, t in constants.items()})

    def shape(name):
        if name in types:
            t = types[name].tensor_type
            if t.HasField('shape') and all(d.HasField('dim_value') and d.dim_value >= 0 for d in t.shape.dim):
                return tuple(d.dim_value for d in t.shape.dim)

    # A broadcast, Gather or repeated Concat can otherwise expand a few
    # dimensions into a tensor much larger than all supplied shape data.
    capacity = sum(len(t.tensor_type.shape.dim) for t in types.values()) + len(graph.node)
    capacity += sum(min(math.prod(constants[x].dims), constants[x].ByteSize()) for x in integers)
    capacity += sum(min(math.prod(t.dims), t.ByteSize()) for t in constants.values() if t.data_type in floats)
    capacity += sum(min(math.prod(t.dims), t.ByteSize() * packed[t.data_type])
                    for t in constants.values() if t.data_type in packed)
    # Each shape element reserves an int64 slot. Charge coefficient
    # tensors by their storage so several masks can share that space.
    slot = np.dtype(np.int64).itemsize
    remaining = capacity * slot
    uses = Counter(k for n in graph.node for k in n.input)
    public = {v.name for v in graph.output}
    for a in graph.quantization_annotation:
        public.add(a.tensor_name)
        public.update(p.value for p in a.quant_parameter_tensor_names)
    # The dense and pointwise convolution lowerings consume Flatten directly.
    classifiers = {n.input[0] for n in graph.node if n.op_type in ('Gemm', 'MatMul')}
    projections = {n.output[0] for n in graph.node if n.op_type == 'QLinearConv'}
    names = set(types) | {x for n in graph.node for x in n.output}
    nodes, folded = [], {}
    changed = False
    for node in graph.node:
        op, y = node.op_type, node.output[0]
        args = [x for x in node.input if x]
        x = args[0] if args else None
        known = all(k in constants and constants[k].data_type in indices for k in args)
        expression = op in expressions and known
        if op == 'ReduceProd' and expression:
            expression = (constants[x].data_type in signed
                          and (len(args) == 1 or (version >= 18 and constants[args[1]].data_type == TensorProto.INT64
                                                  and len(constants[args[1]].dims) == 1)))
        if op in pointwise:
            coefficient = (not node.domain and not node.metadata_props
                           and all(k in constants and constants[k].data_type == TensorProto.FLOAT for k in args))
        else:
            coefficient = (op in coefficients and all(k in constants for k in args)
                           and y in types and types[y].tensor_type.elem_type in floats + (TensorProto.BOOL,)
                           and all(constants[k].data_type in floats + indices for k in args))
        if op in quantization | {'Cast'} and y in types and all(k in constants for k in args):
            src, dst = constants[x].data_type, types[y].tensor_type.elem_type
            coefficient |= (src in packed and dst in floats) or (src in floats and dst in packed)
        float_cast = (op == 'Cast' and y not in public and x in constants
                      and constants[x].data_type in floats and y in types
                      and types[y].tensor_type.elem_type in signed)
        metadata = op in ('Shape', 'Size')
        if op in views or (op == 'Slice' and (expression or coefficient)):
            if shape(x) is None or any(k not in constants or len(constants[k].dims) != 1 for k in args[1:]):
                raise ValueError(f'{op} requires static input dimensions and constant vectors')
            if op == 'Squeeze':
                axes = (numpy_helper.to_array(constants[args[1]]) if len(args) == 2 else
                        next((a.ints for a in node.attribute if a.name == 'axes'), ()))
                rank = len(shape(x))
                if any(not -rank <= i < rank for i in axes) or len({i % rank for i in axes}) != len(axes):
                    raise ValueError('expected distinct Squeeze axes within the input rank')
        # Folded arguments can resolve this shape before the next Shape node.
        if (expression or coefficient or float_cast or op in views or shape(y) is None) and all(k in types for k in args):
            types.update(shape_inference.infer_node_outputs(
                defs.get_schema(op, version), node, {k: types[k] for k in args}, constants))
        dims = shape(y)
        if op in views and (dims is None or math.prod(dims) != math.prod(shape(x))):
            raise ValueError(f'{op} must preserve the element count')
        # Keep expanding coefficients on the device if folding them would
        # exceed the storage supplied by the graph (e.g. interpolation taps).
        if expression and op in ('ConstantOfShape', 'Expand'):
            # A compact fill can represent a tensor much larger than its shape.
            expression = (dims is not None and types[y].tensor_type.elem_type in indices
                          and math.prod(dims) <= min(capacity, remaining // slot))
        if float_cast and (dims is None or math.prod(dims) > min(capacity, remaining // slot)):
            float_cast = False
        if coefficient and not expression and dims is not None:
            size = helper.tensor_dtype_to_np_dtype(types[y].tensor_type.elem_type).itemsize
            if math.prod(dims) > min(capacity, remaining // size):
                coefficient = False
            elif op in pointwise:
                # Check one-way broadcasts before allocation. An empty
                # result could also hide a large intermediate sum.
                coefficient = 0 not in dims and np.broadcast_shapes(*(shape(k) for k in args)) == dims
        if expression and op == 'Range':
            # Use integer arithmetic to derive the allocation before building
            # an index vector. A tiny model can describe a gigantic range.
            begin, end, step = (int(numpy_helper.to_array(constants[k]).item()) for k in args)
            if not step:
                raise ValueError('zero Range delta')
            count = max(0, -((begin - end) // step))
            if count > capacity:
                raise ValueError('index expression exceeds the supplied shape data')
            dtype = helper.tensor_dtype_to_np_dtype(constants[x].data_type)
            result = np.fromiter(range(begin, end, step), dtype, count=count)
        elif op == 'OptionalHasElement' and (not args or x in types and types[x].HasField('tensor_type')):
            # Omitted arguments (including "") are absent. A required tensor
            # is present even when it has zero elements. A live optional
            # needs its own presence flag and cannot be folded here.
            result = np.asarray(bool(args))
        elif metadata:
            source = shape(x)
            if source is None:
                raise ValueError(f'{op} requires static input dimensions')
            attrs = {a.name: a.i for a in node.attribute}
            data = math.prod(source) if op == 'Size' else source[attrs.get('start'):attrs.get('end')]
            if op == 'Size' and data > np.iinfo(np.int64).max:
                raise ValueError('Size exceeds signed int64')
            result = np.asarray(data, dtype=np.int64)
        elif dims is not None and (coefficient or float_cast or (expression and types[y].tensor_type.elem_type in indices)):
            if math.prod(dims) > capacity:
                raise ValueError('index expression exceeds the supplied shape data')
            feeds = {k: numpy_helper.to_array(constants[k]) for k in args}
            operation = node
            if op in quantization:
                from tensor_ops import quant_layout
                scale = feeds[args[1]]
                if not np.isfinite(scale).all() or (scale <= 0).any():
                    raise ValueError('expected positive finite quantization scales')
                if len(args) == 3:
                    zero = feeds[args[2]]
                    if zero.shape != scale.shape:
                        raise ValueError('quantization scale and zero point shapes must agree')
                    if zero.dtype.name.startswith('float8') and np.any(zero != 0):
                        raise ValueError('FP8 quantization requires a zero offset')
                attrs = {a.name: a.i for a in node.attribute}
                axis, block, _ = quant_layout(dims, scale.shape, attrs, version)
                # The evaluator repeats whole blocks before trimming the final one.
                if block and block > dims[axis]:
                    # One block covers the axis. Avoid allocating padding
                    # proportional to a model-supplied block size.
                    operation = type(node)()
                    operation.CopyFrom(node)
                    next(a for a in operation.attribute if a.name == 'block_size').i = dims[axis]
            dtype = helper.tensor_dtype_to_np_dtype(types[y].tensor_type.elem_type)
            try:
                # NumPy integer arithmetic and narrowing casts silently wrap.
                if float_cast:
                    # The positive endpoint of int64 rounds up in binary64.
                    # Test against the exact, exclusive power of two instead.
                    a = np.trunc(feeds[x].astype(np.float64))
                    limit = -int(np.iinfo(dtype).min)
                    if not np.all((a >= -limit) & (a < limit)):
                        nodes.append(node)
                        continue
                    result = a.astype(dtype)
                elif expression and op == 'ReduceProd':
                    attrs = {a.name: helper.get_attribute_value(a) for a in node.attribute}
                    data = feeds[x]
                    axes = feeds[args[1]].tolist() if len(args) == 2 else attrs.get('axes', ())
                    if not axes and not attrs.get('noop_with_empty_axes', 0):
                        axes = range(data.ndim)
                    if any(not -data.ndim <= i < data.ndim for i in axes):
                        raise ValueError('invalid ReduceProd axes')
                    reduced = tuple(i % data.ndim for i in axes)
                    if len(set(reduced)) != len(axes):
                        raise ValueError('repeated ReduceProd axis')
                    kept = tuple(i for i in range(data.ndim) if i not in reduced)
                    rows = data.transpose(kept + reduced).reshape(math.prod(dims),
                            math.prod(data.shape[i] for i in reduced))
                    bounds = np.iinfo(dtype)
                    result = np.ones(dims, dtype=dtype)
                    # Stop on overflow rather than accumulating arbitrarily
                    # large Python integers. A zero makes the product exact.
                    for j, row in enumerate(rows):
                        product = int(row.all())
                        if product:
                            for v in row:
                                product *= int(v)
                                if abs(product) > -int(bounds.min):
                                    raise OverflowError()
                            if product > bounds.max:
                                raise OverflowError()
                        result.flat[j] = product
                elif not coefficient and (op in arithmetic or op == 'Cast') and dtype.kind in 'iu':
                    wide = feeds[x].astype(object) if op == 'Cast' else arithmetic[op](*(feeds[k].astype(object) for k in args))
                    bounds = np.iinfo(dtype)
                    if np.any(wide < bounds.min) or np.any(wide > bounds.max):
                        raise OverflowError()
                    result = np.asarray(wide, dtype=dtype)
                else:
                    from onnx.reference import ReferenceEvaluator
                    expr = helper.make_graph([operation], op, [], [])
                    with np.errstate(all='raise'):
                        result, = ReferenceEvaluator(expr, opsets={'': version}).run([y], feeds)
                if result.shape != dims or result.dtype != dtype:
                    raise ValueError(f'unexpected {op} constant shape or type')
            except (IndexError, OverflowError, FloatingPointError, TypeError, RuntimeError, ValueError) as exc:
                if op in pointwise:
                    nodes.append(node)
                    continue
                raise ValueError(f'invalid {op} constant expression') from exc
        else:
            if op == 'ConstantOfShape' and x in constants and dims and min(dims) > 0:
                name = y + '_fill'
                while name in names:
                    name += '_'
                names.add(name)
                value = (numpy_helper.to_array(node.attribute[0].t) if node.attribute
                         else np.zeros(1, dtype=np.float32))
                constants[name] = numpy_helper.from_array(value, name)
                node = helper.make_node('Expand', [name, x], [y], name=node.name)
                changed = True
            elif (op in views and op != 'Reshape' and dims and min(dims) > 0
                    and not (op == 'Flatten' and (y in classifiers or x in projections))):
                name = y + '_shape'
                while name in names:
                    name += '_'
                names.add(name)
                constants[name] = numpy_helper.from_array(np.asarray(dims, dtype=np.int64), name)
                node = helper.make_node('Reshape', [x, name], [y], name=node.name)
                changed = True
            nodes.append(node)
            continue
        for k in args:
            uses[k] -= 1
            if k in folded and not uses[k] and k not in public:
                del constants[k]
                remaining += folded[k]
        folded[y] = result.nbytes if coefficient and not expression else result.size * slot
        remaining -= folded[y]
        if remaining < 0:
            raise ValueError('live index tensors exceed the supplied shape data')
        constants[y] = numpy_helper.from_array(np.asarray(result), y)
        types[y] = helper.make_tensor_type_proto(constants[y].data_type, constants[y].dims)

    if not folded and not changed:
        return graph
    needed = public | {k for n in nodes for k in n.input}
    rewritten = helper.make_model(graph, ir_version=model.ir_version, opset_imports=model.opset_import)
    result = rewritten.graph
    del result.node[:], result.initializer[:], result.value_info[:]
    result.node.extend(nodes)
    result.initializer.extend(t for k, t in constants.items() if k in needed)
    result.value_info.extend(v for v in graph.value_info if v.name not in folded)
    return shape_inference.infer_shapes(rewritten, check_type=True, strict_mode=True).graph


def bind_inputs(model, tensors, *, shapes=None):
    """Fix selected extents without capturing data. Bind only explicit tensor values."""
    from copy import deepcopy
    from onnx import checker, numpy_helper

    shapes = shapes or {}
    if not tensors and not shapes:
        raise ValueError('expected at least one named tensor or shape to bind')
    result = deepcopy(model)
    graph = result.graph
    inputs = {x.name: x for x in graph.input}
    symbols = {}
    def specialize(name, dims):
        if name not in inputs:
            raise ValueError(f'{name!r} is not an input')
        spec = inputs[name].type.tensor_type
        if spec.HasField('shape'):
            if len(spec.shape.dim) != len(dims):
                raise ValueError(f'wrong rank for {name!r}')
            for dim, n in zip(spec.shape.dim, dims):
                if ((dim.HasField('dim_value') and n != dim.dim_value)
                        or (dim.dim_param and symbols.setdefault(dim.dim_param, n) != n)):
                    raise ValueError(f'wrong shape for {name!r}')
        return spec

    for name, dims in shapes.items():
        if any(n < 0 or n >= 1 << 63 for n in dims):
            raise ValueError(f'expected nonnegative int64 extents for {name!r}')
        spec = specialize(name, dims)
        spec.shape.Clear()
        spec.shape.SetInParent()
        for n in dims:
            spec.shape.dim.add(dim_value=n)
    for name, array in tensors.items():
        spec = specialize(name, array.shape)
        data = numpy_helper.from_array(array, name)
        if data.data_type != spec.elem_type:
            raise ValueError(f'wrong type for {name!r}')
        del inputs[name]
        # A graph input can have a default initializer. A supplied value
        # replaces that default rather than defining the same name twice.
        prior = next((t for t in graph.initializer if t.name == name), None)
        if prior is None:
            graph.initializer.append(data)
        else:
            prior.CopyFrom(data)
    del graph.input[:]
    graph.input.extend(inputs.values())
    for value in (*graph.input, *graph.value_info, *graph.output):
        for dim in value.type.tensor_type.shape.dim:
            if dim.dim_param in symbols:
                dim.dim_value = symbols[dim.dim_param]
    checker.check_model(result)
    return result


def _expand_qlinear(model):
    """Expose the byte boundaries of the version 1 com.microsoft operators."""
    from itertools import count
    import onnx
    from onnx import TensorProto as T, helper
    from conv_onnx import scalar_affine

    binary = {'QLinearAdd', 'QLinearMul'}
    pools = {'QLinearGlobalAveragePool', 'QLinearAveragePool'}
    supported = binary | pools | {'QLinearSigmoid', 'QLinearLeakyRelu'}
    if ([o.version for o in model.opset_import if o.domain == 'com.microsoft'] != [1]
            or any(n.domain == 'com.microsoft' and (n.op_type not in supported or n.overload)
                   for n in model.graph.node)):
        raise ValueError('unsupported ONNX domain, operator or opset')
    onnx.checker.check_model(model)
    g = _canonical_graph(model.graph, keep_outputs=True)
    constants = {t.name: t for t in g.initializer}
    types = {v.name: v.type.tensor_type.elem_type for v in (*g.input, *g.value_info, *g.output)}
    types.update({t.name: t.data_type for t in g.initializer})
    ranks = {v.name: len(v.type.tensor_type.shape.dim) for v in (*g.input, *g.value_info, *g.output)
             if v.type.tensor_type.HasField('shape')}
    ranks.update({t.name: len(t.dims) for t in g.initializer})
    names = set(types) | {x for n in g.node for x in n.output}
    fresh = (f'_q{i}' for i in count() if f'_q{i}' not in names)
    nodes, windows = [], []
    for n in g.node:
        if n.domain != 'com.microsoft':
            nodes.append(n)
            continue
        arity = 8 if n.op_type in binary else 5
        if len(n.input) not in (arity-1, arity) or len(n.output) != 1 or not n.output[0]:
            raise ValueError(f'invalid {n.op_type} ports')
        # Group each data tensor with its scale and zero point.
        args = [*n.input, ''][:arity]
        args.insert(-2, n.output[0])
        kinds = {types[x] for x in args[::3] + args[2::3] if x in types}
        if kinds not in ({T.INT8}, {T.UINT8}) or not all(args[::3]):
            raise ValueError(f'{n.op_type} requires one common byte type')
        dtype, = kinds
        types[n.output[0]] = dtype
        decoded = []
        for i in range(0, len(args), 3):
            x, scale, z = args[i:i+3]
            # QuantizeLinear defaults to UINT8 even when X is signed.
            if not z and n.op_type != 'QLinearGlobalAveragePool':
                z = args[i+2] = next(fresh)
                constants[z] = helper.make_tensor(z, dtype, [], [0])
                g.initializer.append(constants[z])
            if scale not in constants or z not in constants:
                raise ValueError(f'{n.op_type} requires constant scalar quantization')
            _, zero = scalar_affine(constants[scale], constants[z], dtype)
            if i < len(args)-3:
                value = next(fresh)
                nodes.append(helper.make_node('DequantizeLinear', [x, scale, z], [value]))
                decoded.append(value)
        op = helper.make_node(n.op_type.removeprefix('QLinear'), decoded, [next(fresh)])
        rank = 0
        for a in n.attribute:
            if n.op_type in pools and a.name == 'channels_last':
                if a.type != onnx.AttributeProto.INT or a.i not in (0, 1):
                    raise ValueError('expected a boolean channels_last flag')
                if a.i:
                    rank = ranks.get(args[0]) or ranks.get(n.output[0])
                    if rank is None and op.op_type == 'AveragePool':
                        kernel = next((v.ints for v in n.attribute if v.name == 'kernel_shape'), ())
                        rank = 2 + len(kernel)
                    if not rank or rank < 3:
                        raise ValueError('channels-last pooling needs one or more spatial axes')
                    op.input[0] = next(fresh)
                    nodes.append(helper.make_node('Transpose', decoded, op.input,
                                                  perm=[0, rank - 1, *range(1, rank - 1)]))
            elif a.name == 'dilations' or (a.name in ('ceil_mode', 'count_include_pad') and a.i not in (0, 1)):
                raise ValueError(f'unsupported {n.op_type} attribute {a.name}')
            else:
                op.attribute.append(a)
        q = helper.make_node('QuantizeLinear', [op.output[0], *args[-2:]], n.output)
        # These kernels add the output zero before rounding. An odd
        # offset changes which integer is even at an exact half.
        if zero % 2 and n.op_type in binary | {'QLinearAveragePool'}:
            q.metadata_props.add(key='sunstone.rounding', value='shifted')
        if op.op_type == 'AveragePool':
            windows.append(len(nodes))
        nodes.extend((op, q))
        if rank:
            q.output[0] = next(fresh)
            nodes.append(helper.make_node('Transpose', q.output, n.output,
                                          perm=[0, *range(2, rank), 1]))
            ranks[n.output[0]] = rank
    del g.node[:]
    g.node.extend(nodes)
    if g is not model.graph:
        model.graph.CopyFrom(g)

    # An unpadded window spanning the input uses the global mean kernel,
    # which rounds before adding the zero point. Validate before folding.
    if windows:
        onnx.checker.check_model(model)
        inferred = onnx.shape_inference.infer_shapes(model, check_type=True, strict_mode=True)
        spatial = {v.name: [d.dim_value for d in v.type.tensor_type.shape.dim[2:]]
                   for v in inferred.graph.value_info}
        for i in windows:
            op, q = model.graph.node[i:i+2]
            attrs = {a.name: helper.get_attribute_value(a) for a in op.attribute}
            auto = attrs.get('auto_pad', b'NOTSET')
            if (auto not in (b'NOTSET', b'VALID', b'SAME_UPPER', b'SAME_LOWER')
                    or (auto != b'NOTSET' and 'pads' in attrs)):
                raise ValueError('invalid QLinearAveragePool padding')
            kernel = attrs['kernel_shape']
            if (not any(attrs.get('pads', ())) and spatial.get(op.input[0]) == kernel
                    and spatial.get(op.output[0]) == [1] * len(kernel)):
                op.op_type = 'GlobalAveragePool'
                del op.attribute[:]
                del q.metadata_props[:]


def _expand_ml(model):
    """Express dense numeric preprocessing in the graph's core opset."""
    import numpy as np
    import onnx
    from onnx import TensorProto as T, helper, numpy_helper

    onnx.checker.check_model(model)
    if not any(not o.domain for o in model.opset_import):
        # ML-only models can omit the core import. IR 4 allows the new
        # scalar parameters to be initializers without input ports.
        model.opset_import.append(helper.make_opsetid('', 13))
        model.ir_version = max(model.ir_version, 7)
    core_version = next(o.version for o in model.opset_import if not o.domain)
    ml_version = next(o.version for o in model.opset_import if o.domain == 'ai.onnx.ml')
    inferred = onnx.shape_inference.infer_shapes(model, check_type=True, strict_mode=True)

    def inferred_types(graph):
        out = {v.name: v.type.tensor_type for v in (*graph.input, *graph.value_info, *graph.output)}
        out.update({v.name: helper.make_tensor_type_proto(v.data_type, v.dims).tensor_type
                    for v in graph.initializer})
        return out

    types = inferred_types(inferred.graph)
    if core_version < 26 and any(
        n.domain == 'ai.onnx.ml' and n.op_type == 'LabelEncoder' and n.input
        and (t := types.get(n.input[0])) is not None and t.elem_type in (T.FLOAT, T.DOUBLE)
        for n in inferred.graph.node
    ):
        # Floating-point LabelEncoder compares exact IEEE-754 bits via BitCast
        # so subnormals do not flush and infinities/NaNs stay ordinary words.
        try:
            model.CopyFrom(onnx.version_converter.convert_version(model, 26))
        except RuntimeError as exc:
            raise ValueError('cannot promote this graph to the BitCast opset') from exc
        core_version = 26
        inferred = onnx.shape_inference.infer_shapes(model, check_type=True, strict_mode=True)
        types = inferred_types(inferred.graph)

    g = inferred.graph
    nodes, fresh, literal, emit = _new_nodes(g)
    ml_numeric = (T.INT16, T.INT32, T.INT64, T.FLOAT, T.DOUBLE)

    def add_tensor(array):
        name = fresh()
        g.initializer.append(numpy_helper.from_array(np.asarray(array), name))
        return name

    for n in g.node:
        if n.domain != 'ai.onnx.ml':
            nodes.append(n)
            continue
        x, y = n.input[0], n.output[0]
        src = types.get(x)
        if n.op_type == 'LabelEncoder':
            allowed = ml_numeric
        elif n.op_type == 'TreeEnsemble':
            allowed = (T.FLOAT, T.FLOAT16, T.DOUBLE)
        else:
            allowed = (T.FLOAT, T.DOUBLE, T.INT32, T.INT64)
        if n.overload or src is None or src.elem_type not in allowed:
            raise ValueError(f'expected a dense numeric input for {n.op_type}')
        dtype = src.elem_type
        attrs = {a.name: helper.get_attribute_value(a) for a in n.attribute}
        if n.op_type == 'Binarizer':
            threshold = attrs.get('threshold', 0.)
            if dtype in (T.INT32, T.INT64):
                # Compare in the integer domain, even beyond the last
                # consecutive integer representable in binary32.
                limit = 1 << (31 if dtype == T.INT32 else 63)
                if math.isnan(threshold) or threshold >= limit - 1:
                    mask = emit('Less', x, x)
                elif threshold < -limit:
                    mask = emit('Equal', x, x)
                else:
                    mask = emit('Greater', x, literal(math.floor(threshold), dtype))
            else:
                mask = emit('Greater', x, literal(threshold, dtype))
            emit('Cast', mask, to=dtype, dst=y)
        elif n.op_type == 'ArrayFeatureExtractor':
            if not src.HasField('shape') or not src.shape.dim:
                raise ValueError('feature extraction requires a feature axis')
            # The indices form one list. A vector input returns a single row.
            dims = (1, -1) if len(src.shape.dim) == 1 else (-1,)
            index = emit('Reshape', n.input[1], literal(dims))
            emit('Gather', x, index, axis=-1, dst=y)
        elif n.op_type == 'Scaler':
            offset, scale = (tuple(attrs.get(k, ())) for k in ('offset', 'scale'))
            if not offset or len(scale) != len(offset) or (len(offset) > 1 and
                    (not src.shape.dim or src.shape.dim[-1].dim_value != len(offset))):
                raise ValueError('Scaler requires matching per-feature or scalar offset and scale')
            if dtype != T.FLOAT:
                x = emit('Cast', x, to=T.FLOAT)
            if len(scale) == 1:
                offset, scale = offset[0], scale[0]
            centered = emit('Sub', x, literal(offset, T.FLOAT))
            emit('Mul', centered, literal(scale, T.FLOAT), dst=y)
        elif n.op_type == 'LabelEncoder':
            if ml_version < 2 or len(n.input) != 1 or len(n.output) != 1 or not x or not y:
                raise ValueError('LabelEncoder requires ai.onnx.ml opset 2+ with one input and output')
            if core_version < 9:
                raise ValueError('LabelEncoder requires core opset 9 or later')

            def read_list(prefix):
                present = [k for k in (f'{prefix}_floats', f'{prefix}_int64s',
                                       f'{prefix}_strings', f'{prefix}_tensor') if k in attrs]
                if len(present) != 1:
                    raise ValueError(f'LabelEncoder requires exactly one {prefix}_* attribute')
                name = present[0]
                if name.endswith('_strings'):
                    raise ValueError('LabelEncoder does not support string keys or values')
                if name.endswith('_tensor'):
                    tp = attrs[name]
                    if (tp.data_location or tp.external_data or tp.HasField('segment')
                            or len(tp.dims) != 1 or tp.data_type not in ml_numeric):
                        raise ValueError(f'LabelEncoder {name} must be a 1-D inline numeric tensor')
                    return tp.data_type, numpy_helper.to_array(tp)
                if name.endswith('_floats'):
                    return T.FLOAT, np.asarray(attrs[name], dtype=np.float32)
                return T.INT64, np.asarray(attrs[name], dtype=np.int64)

            key_dtype, keys = read_list('keys')
            val_dtype, vals = read_list('values')
            if key_dtype != dtype or len(keys) != len(vals):
                raise ValueError('LabelEncoder keys must match input type and values length')
            dst = types.get(y)
            if dst is not None and dst.elem_type not in (0, val_dtype):
                raise ValueError('LabelEncoder values type disagrees with output type')
            if 'default_tensor' in attrs:
                dt = attrs['default_tensor']
                if (dt.data_location or dt.external_data or dt.HasField('segment')
                        or list(dt.dims) != [1] or dt.data_type != val_dtype):
                    raise ValueError('LabelEncoder default_tensor must be a 1-element 1-D tensor matching values type')
                default_val = numpy_helper.to_array(dt).reshape(())
            elif val_dtype in (T.FLOAT, T.DOUBLE):
                default_val = vals.dtype.type(attrs.get('default_float', -0.0))
            else:
                default_val = vals.dtype.type(attrs.get('default_int64', -1))

            x_dims = None
            if src.HasField('shape') and all(d.HasField('dim_value') for d in src.shape.dim):
                x_dims = tuple(d.dim_value for d in src.shape.dim)
                if any(d <= 0 for d in x_dims):
                    raise ValueError('LabelEncoder requires nonempty static input dimensions')

            # Version 2 compares the bit pattern, including signed zero.
            # Version 4 equates all NaNs and keeps the last repeated key.
            floating = key_dtype in (T.FLOAT, T.DOUBLE)
            has_nan_key = False
            if floating:
                if key_dtype == T.FLOAT:
                    u_type, u_np, mag_mask, inf_bits = T.UINT32, np.uint32, 0x7fffffff, 0x7f800000
                else:
                    u_type, u_np, mag_mask, inf_bits = T.UINT64, np.uint64, 0x7fffffffffffffff, 0x7ff0000000000000
                canon_nan = inf_bits | 1
                dedup = {}
                for raw, v in zip(np.ascontiguousarray(keys).view(u_np).tolist(), vals):
                    mag = raw & mag_mask
                    if mag == 0 and ml_version >= 4:
                        raw = 0
                    elif mag > inf_bits and ml_version >= 4:
                        raw = canon_nan
                        has_nan_key = True
                    dedup[raw] = v
                cmp_dtype = u_np
            else:
                dedup = dict(zip(keys.tolist(), vals))
                cmp_dtype = np.int32 if (key_dtype == T.INT16 and core_version < 11) else keys.dtype

            k_count = len(dedup)
            if x_dims is not None and math.prod(x_dims) * max(1, k_count) * max(4, keys.dtype.itemsize) >= 2**32:
                raise ValueError('LabelEncoder broadcast exceeds 32-bit device address space')
            if not k_count:
                default_name = add_tensor(default_val)
                if x_dims == ():
                    emit('Identity', default_name, dst=y)
                else:
                    target_shape = literal(x_dims) if x_dims is not None else emit('Shape', x)
                    emit('Expand', default_name, target_shape, dst=y)
                continue

            table_init = add_tensor(np.concatenate([
                np.asarray(default_val, dtype=vals.dtype).reshape(1),
                np.asarray(list(dedup.values()), dtype=vals.dtype),
            ]))
            keys_init = add_tensor(np.array(list(dedup.keys()), dtype=cmp_dtype).reshape(1, k_count))
            slots_init = add_tensor(np.arange(1, k_count + 1, dtype=np.int32).reshape(1, k_count))
            x_col = emit('Reshape', x, literal((-1, 1)))
            if floating:
                x_col = emit('BitCast', x_col, to=u_type)
                has_zero_key = ml_version >= 4 and 0 in dedup
                if has_zero_key or has_nan_key:
                    mag = emit('BitwiseAnd', x_col, literal(mag_mask, u_type))
                    if has_zero_key:
                        x_col = emit('Where', emit('Equal', mag, literal(0, u_type)), literal(0, u_type), x_col)
                    if has_nan_key:
                        x_col = emit('Where', emit('Greater', mag, literal(inf_bits, u_type)),
                                     literal(canon_nan, u_type), x_col)
            elif key_dtype == T.INT16 and core_version < 11:
                x_col = emit('Cast', x_col, to=T.INT32)
            hit = emit('Where', emit('Equal', x_col, keys_init), slots_init, literal(0, T.INT32))
            if k_count == 1:
                idx = emit('Reshape', hit, literal((-1,)))
            elif core_version >= 13:
                idx = emit('ReduceSum', hit, literal((1,)), keepdims=0)
            else:
                idx = emit('ReduceSum', hit, axes=[1], keepdims=0)
            if x_dims is not None and len(x_dims) == 1:
                emit('Gather', table_init, idx, axis=0, dst=y)
            else:
                gathered = emit('Gather', table_init, idx, axis=0)
                target_shape = literal(x_dims) if x_dims is not None else emit('Shape', x)
                emit('Reshape', gathered, target_shape, dst=y)
        elif n.op_type == 'TreeEnsemble':
            from trees import lower_tree_ensemble
            lower_tree_ensemble(n, x, y, dtype, src, types.get(y), attrs, ml_version, core_version,
                                emit, literal, add_tensor)
        else:
            raise ValueError(f'unsupported ai.onnx.ml operator {n.op_type}')
    model.ir_version = max(model.ir_version, 4)
    del g.node[:]
    g.node.extend(nodes)
    model.graph.CopyFrom(g)


def inline_functions(model):
    """Use ONNX to bind attributes and generate unique names before lowering."""
    if not model.functions and all(not op.domain for op in model.opset_import):
        return model

    from graphlib import CycleError, TopologicalSorter
    import onnx
    from onnx import inliner

    if model.functions:
        # The ONNX inliner recursively expands local calls. Check the call
        # graph first, and leave runtime control flow to its own lowering.
        deps = TopologicalSorter()
        for fn in model.functions:
            if any(a.type in (onnx.AttributeProto.GRAPH, onnx.AttributeProto.GRAPHS)
                   for n in fn.node for a in n.attribute):
                raise ValueError('local ONNX functions with nested control flow are unsupported')
            deps.add((fn.domain, fn.name, fn.overload),
                     *((n.domain, n.op_type, n.overload) for n in fn.node))
        try:
            deps.prepare()
        except CycleError as exc:
            raise ValueError('recursive ONNX function') from exc
        onnx.checker.check_model(model)
        try:
            model = inliner.inline_local_functions(model)
        except RuntimeError as exc:
            raise ValueError('cannot inline ONNX functions at the model opset') from exc
    if model.functions:
        raise ValueError('expected ONNX functions reducible to the default domain')
    # An inlined graph can retain an unused import for the function domain.
    if any(op.domain for op in model.opset_import):
        result = onnx.ModelProto()
        result.CopyFrom(model)
        # Use the schema's function body before checking for foreign calls.
        preview = {(n.domain, n.op_type) for n in result.graph.node if n.domain == 'ai.onnx.preview'}
        if preview:
            onnx.checker.check_model(result)
            result = onnx.shape_inference.infer_shapes(result, check_type=True, strict_mode=True)
            result = inliner.inline_selected_functions(result, sorted(preview), inline_schema_functions=True)
        if any(n.domain not in ('', 'com.microsoft', 'ai.onnx.ml') for n in result.graph.node):
            raise ValueError('unsupported ONNX domain, operator or opset')
        if any(n.domain == 'com.microsoft' for n in result.graph.node):
            _expand_qlinear(result)
        if any(n.domain == 'ai.onnx.ml' for n in result.graph.node):
            _expand_ml(result)
        default = [op for op in result.opset_import if not op.domain]
        del result.opset_import[:]
        result.opset_import.extend(default)
        model = result
    return model


def _static_tensor(model, prior, name, dtypes, *, value_info=None, target='_static'):
    """Evaluate a pure tensor expression over prior nodes into a numpy array, or None."""
    from onnx import AttributeProto, TypeProto, helper, numpy_helper

    graph = model.graph
    inputs = {v.name for v in graph.input}
    if not name or name in inputs:
        return None
    needed = {name}
    producers = []
    for n in reversed(prior):
        if not needed.isdisjoint(n.output):
            if (n.domain or n.op_type in _CONTAINER_OPS - {'OptionalHasElement'}
                    or any(a.type in (AttributeProto.GRAPH, AttributeProto.GRAPHS) for a in n.attribute)):
                return None
            producers.append(n)
            needed.update(x for x in n.input if x)
    if not producers:
        t = next((t for t in graph.initializer if t.name == name), None)
        if (t is not None and t.data_type in dtypes and not t.data_location
                and not t.external_data and not t.HasField('segment')):
            return numpy_helper.to_array(t)
        return None
    vis = graph.value_info if value_info is None else value_info
    probe = helper.make_graph(
        [*reversed(producers), helper.make_node('Identity', [name], [target])],
        'static',
        [v for v in graph.input if v.type.HasField('tensor_type')],
        [helper.make_value_info(target, TypeProto())],
        initializer=[t for t in graph.initializer if t.name in needed],
        value_info=[v for v in vis if v.name in needed and v.type.HasField('tensor_type')],
    )
    folded = _fold_shapes(model, _canonical_graph(probe, keep_outputs=True))
    final = folded.node[-1].input[0]
    t = next((t for t in folded.initializer if t.name == final), None)
    if (t is None or t.data_type not in dtypes or final in inputs
            or t.data_location or t.external_data or t.HasField('segment')):
        return None
    return numpy_helper.to_array(t)


def _static_scalar(model, i, predicate, dtype):
    """Evaluate only the dependencies of a control input."""
    from onnx import TensorProto

    node = model.graph.node[i]
    if not predicate:
        raise ValueError('Loop requires a fixed trip count')
    arr = _static_tensor(model, model.graph.node[:i], predicate, (dtype,), target=node.output[0])
    if arr is None or arr.size != 1:
        if node.op_type == 'If':
            return None
        if dtype == TensorProto.INT64:
            raise ValueError('Loop requires a fixed trip count')
        raise ValueError(f'{node.op_type} requires a static boolean condition')
    return arr.item()


def _select_branch(model, i):
    from onnx import TensorProto, compose, helper

    graph = model.graph
    node = graph.node[i]
    flag = node.input[0]
    known = _static_scalar(model, i, flag, TensorProto.BOOL)
    names = {v.name for v in (*graph.input, *graph.initializer)} | {x for n in graph.node for x in n.output}
    nodes = list(graph.node[:i])

    def inline(take):
        attr = 'then_branch' if take else 'else_branch'
        branch = next(a.g for a in node.attribute if a.name == attr)
        if branch.input or branch.sparse_initializer or branch.quantization_annotation:
            raise ValueError('expected an If branch with captured inputs and dense tensors')
        # Both arms execute for a live predicate. Never speculate effects,
        # partial operations such as Gather or Div, or nested control flow.
        if known is None and any(n.domain or n.op_type not in {
                'Constant', 'Identity', 'Add', 'Sub', 'Mul', 'Abs', 'Neg', 'Max', 'Min',
                'Relu', 'HardSigmoid', 'Less', 'Equal', 'Greater', 'And', 'Or', 'Not', 'Where'
        } for n in branch.node):
            raise ValueError('If requires a static boolean condition for this branch')
        prefix = '_then_' if take else '_else_'
        while any(k.startswith(prefix) for k in names):
            prefix += '_'
        branch = compose.add_prefix_graph(branch, prefix)
        graph.initializer.extend(branch.initializer)
        nodes.extend(branch.node)
        return branch.output

    if known is not None:
        for v, y in zip(inline(known), node.output, strict=True):
            nodes.append(helper.make_node('Identity', [v.name], [y]))
    else:
        from tensor_ops import shape
        cond = next(v for v in (*graph.input, *graph.value_info, *graph.output) if v.name == flag)
        if (model.opset_import[0].version < 9 or cond.type.tensor_type.elem_type != TensorProto.BOOL
                or math.prod(shape(cond)) != 1):
            raise ValueError('live If requires a single boolean and opset 9 or later')
        if shape(cond):
            _, fresh, literal, _ = _new_nodes(graph)
            scalar = fresh()
            nodes.append(helper.make_node('Reshape', [flag, literal(())], [scalar]))
            flag = scalar
        for left, right, y in zip(inline(True), inline(False), node.output, strict=True):
            if (not left.type.HasField('tensor_type') or not right.type.HasField('tensor_type')
                    or left.type.tensor_type.elem_type != right.type.tensor_type.elem_type
                    or shape(left) != shape(right)):
                raise ValueError('live If requires matching tensor outputs')
            nodes.append(helper.make_node('Where', [flag, left.name, right.name], [y]))
    nodes.extend(graph.node[i + 1:])
    del graph.node[:]
    graph.node.extend(nodes)


def _new_nodes(graph):
    """Generate nodes and shared literals without shadowing existing names."""
    from onnx import TensorProto as T, helper

    names = {v.name for v in (*graph.input, *graph.output, *graph.value_info, *graph.initializer)}
    names.update(y for n in graph.node for y in n.output)
    nodes, params = [], {}

    def fresh():
        k = len(names)
        while (name := f'_step{k}') in names:
            k += 1
        names.add(name)
        return name

    def literal(x, dtype=T.INT64):
        key = (x, math.copysign(1.0, x), dtype) if isinstance(x, float) else (x, dtype)
        if key not in params:
            params[key] = fresh()
            dims, data = ([len(x)], x) if isinstance(x, tuple) else ([], [x])
            graph.initializer.append(helper.make_tensor(params[key], dtype, dims, data))
        return params[key]

    def emit(op, *args, dst=None, **attrs):
        y = dst or fresh()
        nodes.append(helper.make_node(op, args, [y], **attrs))
        return y

    return nodes, fresh, literal, emit


def _check_unroll(slots):
    from graph_pack import PAGE
    # The runtime maps commands, constants, reads and writes with a guard
    # page after each region in the 32-bit window starting at 0x10000000.
    if slots * 8 * PAGE > 0xf0000000:
        raise ValueError('unrolled recurrence exceeds the NPU address budget')


def _infer_scan_shapes(model, i, body, inputs, states, attr, values):
    """Infer one symbolic step with the same outer captures as the real Scan."""
    from copy import deepcopy
    from onnx import helper, shape_inference

    def fixed(v):
        t = v.type.tensor_type
        return t.HasField('shape') and all(d.HasField('dim_value') for d in t.shape.dim)

    if any(x not in values for x in inputs):
        raise ValueError('Scan requires known input types')
    outer = [values[x] for x in inputs]
    target = [*outer, *body.input, *body.output]
    if all(map(fixed, target)):
        return
    axes = attr.get('scan_input_axes', [0] * (len(inputs) - states))
    if len(axes) != len(inputs) - states:
        raise ValueError('invalid Scan input axes')
    g = model.graph
    probe = helper.make_graph(g.node[:i], 'step', g.input, [], initializer=g.initializer)
    nodes, fresh, literal, emit = _new_nodes(probe)
    bound = {}
    for j, (x, v) in enumerate(zip(inputs, body.input, strict=True)):
        bound[v.name] = x if j < states else emit('Gather', x, literal(0), axis=axes[j-states])
    for t in body.initializer:
        probe.initializer.append(t)
        probe.initializer[-1].name = bound[t.name] = fresh()
    for n in body.node:
        part = deepcopy(n)
        nodes.append(part)
        part.input[:] = [bound.get(x, x) for x in n.input]
        for j, y in enumerate(n.output):
            if y:
                part.output[j] = bound[y] = fresh()
    names = [*inputs, *(bound.get(v.name, v.name) for v in (*body.input, *body.output))]
    for v, name in zip(target, names, strict=True):
        probe.output.append(v)
        probe.output[-1].name = emit('Identity', name)
    probe.node.extend(nodes)
    inferred = helper.make_model(probe, ir_version=model.ir_version, opset_imports=model.opset_import)
    typed = shape_inference.infer_shapes(inferred, check_type=True, strict_mode=True)
    step = _fold_shapes(typed, _canonical_graph(typed.graph, keep_outputs=True))
    for v, src in zip(target, step.output, strict=True):
        if not fixed(v) and fixed(src):
            v.type.CopyFrom(src.type)


def _unroll(model, i):
    """Bind a fixed recurrence by position, keeping captures in the enclosing scope."""
    from copy import deepcopy
    from onnx import AttributeProto, TensorProto as T, helper, numpy_helper
    from tensor_ops import shape

    # IR 4 permits generated constants without making them graph inputs.
    model.ir_version = max(model.ir_version, 4)
    graph, version = model.graph, model.opset_import[0].version
    node = graph.node[i]
    attr = {a.name: helper.get_attribute_value(a) for a in node.attribute}
    body = attr['body']
    if (body.sparse_initializer or body.quantization_annotation
            or {v.name for v in body.input} & {t.name for t in body.initializer}
            or any(a.type in (AttributeProto.GRAPH, AttributeProto.GRAPHS)
                   for n in body.node for a in n.attribute)):
        raise ValueError('expected a flat recurrence with dense, fixed parameters')
    body = _canonical_graph(body)
    loop = node.op_type == 'Loop'
    batched = not loop and version == 8
    inputs = node.input[2 if loop else int(batched):]
    streams = 0 if loop else attr['num_scan_inputs']
    states = len(inputs) - streams
    outputs = len(node.output) - states
    if (states < 0 or outputs < 0 or (not loop and streams <= 0) or any(not x for x in inputs)
            or len(body.input) != len(inputs) + 2 * loop or len(body.output) != len(node.output) + loop):
        raise ValueError('invalid recurrence body signature')

    values = {v.name: v for v in (*graph.input, *graph.value_info, *graph.output)}
    values.update({t.name: helper.make_tensor_value_info(t.name, t.data_type, t.dims) for t in graph.initializer})
    if not loop and not batched:
        _infer_scan_shapes(model, i, body, inputs, states, attr, values)
    batches = 1
    if batched:
        if node.input[0]:
            raise ValueError('Scan-8 requires full-length sequences')
        first = shape(values[inputs[0]])
        if not first:
            raise ValueError('Scan-8 requires a batch axis')
        batches = first[0]

    def axes(kind, ranks):
        axes = attr.get(f'scan_{kind}_axes', [0] * len(ranks))
        key = 'directions' if batched and kind == 'input' else f'scan_{kind}_directions'
        reverse = attr.get(key, [0] * len(ranks))
        if (len(axes) != len(ranks) or len(reverse) != len(ranks) or any(d not in (0, 1) for d in reverse)
                or any(not -r <= a < r for a, r in zip(axes, ranks))):
            raise ValueError('invalid Scan axes or directions')
        return [(a % r, d) for a, d, r in zip(axes, reverse, ranks)]

    reads = axes('input', [len(shape(values[x])) - batched for x in inputs[states:]])
    elements = [shape(v) for v in body.output[states + loop:]]
    writes = axes('output', [len(dims) + 1 for dims in elements])
    if loop:
        steps = _static_scalar(model, i, node.input[0], T.INT64)
        if node.input[1] and not _static_scalar(model, i, node.input[1], T.BOOL):
            steps = 0
        if (body.input[0].type.tensor_type.elem_type != T.INT64 or shape(body.input[0])
                or any(v.type.tensor_type.elem_type != T.BOOL or shape(v)
                       for v in (body.input[1], body.output[0]))):
            raise ValueError('expected scalar Loop counter and condition')
    else:
        steps = shape(values[inputs[states]])[reads[0][0] + batched]

    # The body sees a single element. Loop inference drops carried shapes,
    # so verify the invariant here before replacing the formal arguments.
    def check(v, dtype, dims):
        if v.type.tensor_type.elem_type != dtype or shape(v) != dims:
            raise ValueError('recurrence body tensor type or shape mismatch')

    for j, name in enumerate(inputs):
        value = values[name]
        if loop and j < states and not value.type.HasField('tensor_type'):
            kind = value.type.WhichOneof('value')
            if (kind not in ('sequence_type', 'optional_type')
                    or body.input[j + 2].type.WhichOneof('value') != kind
                    or body.output[j + 1].type.WhichOneof('value') != kind):
                raise ValueError('recurrence body container type mismatch')
            continue
        dims, dtype = shape(value), value.type.tensor_type.elem_type
        if batched:
            if not dims or dims[0] != batches:
                raise ValueError('inconsistent Scan batch size')
            dims = dims[1:]
        if j < states:
            check(body.output[j + loop], dtype, dims)
        else:
            axis = reads[j - states][0]
            if dims[axis] != steps:
                raise ValueError('inconsistent Scan length')
            dims = dims[:axis] + dims[axis+1:]
        check(body.input[j + 2 * loop], dtype, dims)

    # Budget one unfused slot per body operation and element transfer.
    _check_unroll(batches * steps * (max(1, states, len(body.node)) + streams + outputs))
    if steps <= 0 and outputs:
        raise ValueError('empty scan outputs are unsupported')

    nodes, fresh, literal, emit = _new_nodes(graph)

    def stack(xs, axis=0, dims=()):
        # Joining along the next axis leaves the same contiguous bytes.
        # Insert the sequence dimension once instead of moving every element.
        if axis < len(dims):
            dst = dims[:axis] + (len(xs),) + dims[axis:]
            x = emit('Concat', *xs, axis=axis) if len(xs) > 1 else xs[0]
            return emit('Reshape', x, literal(dst))
        if version < 13:
            parts = [emit('Unsqueeze', x, axes=[axis]) for x in xs]
        else:
            parts = [emit('Unsqueeze', x, literal((axis,))) for x in xs]
        return parts[0] if len(parts) == 1 else emit('Concat', *parts, axis=axis)

    # Store each body constant once, even when several iterations read it.
    fixed = {}
    for t in body.initializer:
        if t.data_location or t.external_data or t.HasField('segment'):
            raise ValueError('expected inline recurrence constants')
        if t.data_type == T.BOOL and not t.dims:
            fixed[t.name] = literal(numpy_helper.to_array(t).item(), T.BOOL)
            continue
        fixed[t.name] = fresh()
        graph.initializer.append(t)
        graph.initializer[-1].name = fixed[t.name]
    contracts = {v.name: v for v in body.output}
    results = []
    for b in range(batches):
        args = [emit('Gather', x, literal(b), axis=0) for x in inputs] if batched else inputs
        state = args[:states]
        scans = [[] for _ in writes]
        if loop:
            cond = literal(True, T.BOOL)
        for step in range(steps):
            items = [emit('Gather', x, literal(steps - 1 - step if rev else step), axis=a)
                     for x, (a, rev) in zip(args[states:], reads)]
            actual = [literal(step), cond, *state] if loop else [*state, *items]
            bound = {v.name: x for v, x in zip(body.input, actual, strict=True)} | fixed
            for n in body.node:
                if n.op_type == 'Identity':
                    bound[n.output[0]] = bound.get(n.input[0], n.input[0])
                    continue
                part = deepcopy(n)
                part.ClearField('name')
                part.input[:] = [bound.get(x, x) for x in n.input]
                for j, y in enumerate(n.output):
                    if y:
                        part.output[j] = bound[y] = fresh()
                        # Check each step, even if a later reshape hides a change.
                        if y in contracts:
                            graph.value_info.append(contracts[y])
                            graph.value_info[-1].name = bound[y]
                nodes.append(part)
            out = [bound.get(v.name, v.name) for v in body.output]
            if loop:
                cond = out.pop(0)
            state = out[:states]
            for series, x in zip(scans, out[states:]):
                series.append(x)
            # With no initial condition the trip count alone controls termination.
            if (loop and node.input[1] and step + 1 < steps
                    and cond not in (node.input[1], literal(True, T.BOOL))):
                if cond == literal(False, T.BOOL):
                    break
                raise ValueError('Loop requires an invariant continuation condition')
        results.append(state + [stack(xs[::-1] if rev else xs, a, dims)
                                for xs, (a, rev), dims in zip(scans, writes, elements)])
    final = [stack(xs) for xs in zip(*results)] if batched else results[0]
    nodes.extend(helper.make_node('Identity', [x], [y]) for x, y in zip(final, node.output, strict=True))
    nodes.extend(graph.node[i + 1:])
    del graph.node[i:]
    graph.node.extend(nodes)


def _lower_controls(graph, controls):
    """Reduce shape-dependent choices to fixed device operations."""
    nodes, _, literal, emit = _new_nodes(graph)
    for n in graph.node:
        if n.output[0] in controls:
            if n.op_type == 'DFT':
                rank, dtype, groups = controls[n.output[0]]
                x, length, axis = n.input[:3]
                attrs = {a.name: a.i for a in n.attribute}

                def match(i):
                    return emit('Or', emit('Equal', axis, literal(i, dtype)),
                                emit('Equal', axis, literal(i - rank, dtype)))

                def run(group, need_mask):
                    # Equal-extent axes share one transform via pairwise involutions
                    # with target; the axis predicates are mutually exclusive.
                    target = group[-1]
                    swaps, mask, z = [], None, x
                    for i in group[:-1]:
                        perm = list(range(rank))
                        perm[i], perm[target] = target, i
                        cond = match(i)
                        swaps.append((cond, perm))
                        if need_mask:
                            mask = cond if mask is None else emit('Or', mask, cond)
                        z = emit('Where', cond, emit('Transpose', z, perm=perm), z)
                    y = emit('DFT', z, length, literal(target, dtype), **attrs)
                    for cond, perm in swaps:
                        y = emit('Where', cond, emit('Transpose', y, perm=perm), y)
                    if need_mask:
                        hit = match(target)
                        mask = hit if mask is None else emit('Or', mask, hit)
                    return y, mask

                out, _ = run(groups[0], False)
                for group in groups[1:]:
                    branch, select = run(group, True)
                    out = emit('Where', select, branch, out)
                nodes[-1].output[0] = n.output[0]
                continue
            x, axis = n.input
            if n.op_type in ('CumSum', 'CumProd'):
                rank, dtype = controls[n.output[0]]
                # Each legal axis has the same output shape. Select the
                # requested prefix, accepting both ONNX axis spellings.
                attrs = {a.name: a.i for a in n.attribute}
                out = emit(n.op_type, x, literal(0), **attrs)
                for i in range(1, rank):
                    select = emit('Or', emit('Equal', axis, literal(i, dtype)),
                                  emit('Equal', axis, literal(i - rank, dtype)))
                    out = emit('Where', select, emit(n.op_type, x, literal(i), **attrs), out)
                nodes[-1].output[0] = n.output[0]
                continue
            rank, lo, hi = controls[n.output[0]]
            axis = emit('Where', emit('Less', axis, literal(0)), emit('Add', axis, literal(rank)), axis)
            # All dimensions in this interval are equal. Each adjacent
            # swap preserves the shape and shifts the selected axis right.
            for i in range(lo, hi):
                order = list(range(rank))
                order[i], order[i+1] = order[i+1], order[i]
                swap = emit('Less', axis, literal(i + 1))
                x = emit('Where', swap, emit('Transpose', x, perm=order), x)
            n.input[:] = [x, literal((hi,))]
        nodes.append(n)
    del graph.node[:]
    graph.node.extend(nodes)


def _shape_parameters(graph, version):
    """Choose an equivalent parameter when the declared extents fix the operation."""
    from collections import Counter
    import numpy as np
    from onnx import AttributeProto, TensorProto, helper
    from tensor_ops import _TAPERS, shape

    # A subgraph can read an outer input without an edge on the parent node.
    if any(a.type in (AttributeProto.GRAPH, AttributeProto.GRAPHS) for n in graph.node for a in n.attribute):
        return {}, {}
    uses = Counter(x for n in graph.node for x in n.input)
    uses.update(v.name for v in (*graph.output, *graph.initializer))
    for a in graph.quantization_annotation:
        uses[a.tensor_name] += 1
        uses.update(p.value for p in a.quant_parameter_tensor_names)
    inputs = {v.name: v.type.tensor_type.elem_type for v in graph.input if uses[v.name] == 1}
    constants = {t.name for t in graph.initializer}
    constants.update(n.output[0] for n in graph.node if n.op_type == 'Constant' and n.output)
    values = {v.name: v for v in (*graph.input, *graph.value_info, *graph.output)}

    def removed(src, dst):
        # Match retained dimensions from the left.
        axes, j = [], 0
        for i, d in enumerate(src):
            if j < len(dst) and d == dst[j]:
                j += 1
            else:
                axes.append(i)
        return axes if j == len(dst) else None

    fixed, controls = {}, {}
    for n in graph.node:
        op = n.op_type
        pos = 0 if op == 'ConstantOfShape' or op in _TAPERS else 1
        if op in ('DFT', 'STFT', 'Col2Im'):
            pos = next((i for i in range(1, len(n.input)) if n.input[i] in inputs), len(n.input))
        if op == 'Resize':
            pos = 3
        if op == 'MaxUnpool':
            pos = 2
        if len(n.input) <= pos or not (name := n.input[pos]):
            continue
        live_control = (op in ('CumSum', 'CumProd') or op.startswith('Reduce')) and name not in constants and name in values
        if name not in inputs and not live_control:
            continue
        try:
            dims = shape(values[name])
            elem = values[name].type.tensor_type.elem_type
            value = values[n.input[0]]
            can_be_empty = op.startswith('Reduce') or op in ('Split', 'Reshape', 'ConstantOfShape', 'Unpack')
            src = shape(value, allow_empty=can_be_empty)
            outputs = [shape(values[y], allow_empty=can_be_empty) for y in n.output]
        except (KeyError, ValueError):
            continue
        if not outputs:
            continue
        dst = outputs[0]
        attrs = {a.name: helper.get_attribute_value(a) for a in n.attribute}
        if op == 'Unpack' and name in inputs and inputs[name] == TensorProto.INT64 and not dims:
            axis = attrs.get('axis', -1)
            if len(src) == len(dst) and -len(src) <= axis < len(src):
                fixed[name] = np.asarray(dst[axis], dtype=np.int64)
            continue
        if (op in ('CumSum', 'CumProd') and src and dst == src and dims in ((), (1,))
                and elem in (TensorProto.INT32, TensorProto.INT64)):
            if len(src) == 1 and name in inputs:
                fixed[name] = np.zeros(dims, dtype=helper.tensor_dtype_to_np_dtype(elem))
            else:
                controls[n.output[0]] = (len(src), elem)
            continue
        if op in _TAPERS or op in ('DFT', 'STFT', 'Col2Im'):
            from spectral import transform_parameters
            from windows import block_shape
            if op in _TAPERS:
                params = {0: dst[0]} if len(dst) == 1 else {}
            elif op == 'Col2Im':
                params = {1: dst[2:], 2: block_shape(src, dst, attrs)}
            else:
                try:
                    params = transform_parameters(n, attrs, src, dst, values, graph, version)
                except (KeyError, ValueError):
                    params = None
            if params is None:
                # Opset 20+ DFT with live scalar axis and unchanged spatial shape.
                if (op != 'DFT' or version < 20 or len(n.input) < 3 or n.input[2] not in inputs
                        or len(src) != len(dst) or not 2 < len(src) <= 6
                        or any(src[i] != dst[i] for i in range(len(src) - 1))):
                    continue
                axis_name, len_name = n.input[2], n.input[1]
                axis_type = inputs[axis_name]
                try:
                    if axis_type not in (TensorProto.INT32, TensorProto.INT64) or shape(values[axis_name]):
                        continue
                except (KeyError, ValueError):
                    continue
                inverse, half = attrs.get('inverse', 0), attrs.get('onesided', 0)
                if (inverse not in (0, 1) or half not in (0, 1) or src[-1] not in (1, 2)
                        or (half and src[-1] != 1 + inverse) or dst[-1] != (1 if half and inverse else 2)):
                    continue
                consts = {t.name: t for t in graph.initializer if t.name == len_name}
                for v in graph.input:
                    consts.pop(v.name, None)
                rank, real_out = len(src), bool(half and inverse)
                if not len_name:
                    candidates = [i for i in range(rank - 1)
                                  for length in (2 * (src[i] - 1) if real_out else src[i],)
                                  if length >= 1 and (length // 2 + 1 if half and not inverse else length) == dst[i]]
                elif len_name in consts:
                    t = consts[len_name]
                    if (t.dims or t.data_type not in (TensorProto.INT32, TensorProto.INT64)
                            or t.data_location or t.external_data or t.HasField('segment')):
                        continue
                    from onnx import numpy_helper
                    length = numpy_helper.to_array(t).item()
                    bins = length // 2 + 1 if half and not inverse else length
                    candidates = [i for i in range(rank - 1) if length >= 1 and bins == dst[i]]
                elif (len_name in inputs and not (half and not inverse)
                        and inputs[len_name] in (TensorProto.INT32, TensorProto.INT64)
                        and len({dst[i] for i in range(rank - 1)}) == 1):
                    try:
                        if shape(values[len_name]):
                            continue
                    except (KeyError, ValueError):
                        continue
                    len_dtype = helper.tensor_dtype_to_np_dtype(inputs[len_name])
                    if dst[0] > np.iinfo(len_dtype).max:
                        continue
                    fixed[len_name] = np.asarray(dst[0], dtype=len_dtype)
                    candidates = list(range(rank - 1))
                else:
                    continue
                if len(candidates) == 1:
                    fixed[axis_name] = np.asarray(candidates[0], dtype=helper.tensor_dtype_to_np_dtype(axis_type))
                elif len(candidates) > 1:
                    groups = {}
                    for i in candidates:
                        groups.setdefault((src[i], dst[i]), []).append(i)
                    controls[n.output[0]] = (rank, axis_type, tuple(tuple(g) for g in groups.values()))
                continue
            for i, data in params.items():
                if data is None or i >= len(n.input) or (key := n.input[i]) not in inputs:
                    continue
                if inputs[key] not in (TensorProto.INT32, TensorProto.INT64):
                    continue
                dtype = helper.tensor_dtype_to_np_dtype(inputs[key])
                try:
                    if np.shape(data) == shape(values[key]) and np.max(data) <= np.iinfo(dtype).max:
                        fixed[key] = np.asarray(data, dtype=dtype)
                except ValueError:
                    continue
            continue
        if op == 'OneHot':
            axis = attrs.get('axis', -1)
            if dims not in ((), (1,)) or not -len(dst) <= axis < len(dst):
                continue
            axis %= len(dst)
            if dst[:axis] + dst[axis+1:] != src:
                continue
            dtype = helper.tensor_dtype_to_np_dtype(inputs[name])
            if dtype.kind in 'iuf':
                with np.errstate(over='ignore'):
                    depth = np.asarray(dst[axis]).astype(dtype)
                if depth.item() == dst[axis]:
                    fixed[name] = depth.reshape(dims)
            continue
        if elem != TensorProto.INT64 or len(dims) != 1:
            continue
        if op in ('Reshape', 'Expand', 'ConstantOfShape', 'MaxUnpool'):
            data = dst
        elif op == 'Tile':
            if len(src) != len(dst) or any(b % a for a, b in zip(src, dst)):
                continue
            data = [b // a for a, b in zip(src, dst)]
        elif op == 'TopK':
            axis = attrs.get('axis', -1)
            if (outputs != [dst, dst] or len(src) != len(dst) or not -len(src) <= axis < len(src)
                    or dst[axis] > src[axis] or any(a != b for i, (a, b) in enumerate(zip(src, dst))
                                                 if i != axis % len(src))):
                continue
            data = [dst[axis]]
        elif op == 'Split':
            axis = attrs.get('axis', 0)
            first_axis = -len(src) if version >= 11 else 0
            if ('num_outputs' in attrs or not first_axis <= axis < len(src)
                    or any(len(y) != len(src) for y in outputs)):
                continue
            axis %= len(src)
            if (sum(y[axis] for y in outputs) != src[axis]
                    or any(y[:axis] + y[axis+1:] != src[:axis] + src[axis+1:] for y in outputs)):
                continue
            data = [y[axis] for y in outputs]
        elif op in ('Resize', 'CenterCropPad'):
            axes = attrs.get('axes', range(len(dst)))
            if not axes or len(src) != len(dst) or any(not -len(dst) <= i < len(dst) for i in axes):
                continue
            data = [dst[i] for i in axes]
            policy = attrs.get('keep_aspect_ratio_policy', b'stretch')
            if policy in (b'not_larger', b'not_smaller'):
                # One integer request must attain the common scale. The
                # rounded output on every axis bounds it to a half-open interval.
                from fractions import Fraction
                pairs = [(src[i], dst[i]) for i in axes]
                lo = max(Fraction(2*b - 1, 2*a) for a, b in pairs)
                hi = min(Fraction(2*b + 1, 2*a) for a, b in pairs)
                ratios = {Fraction(b, a) for a, b in pairs}
                possible = [r for r in ratios if lo <= r < hi]
                if len(possible) != 1:
                    continue
                scale, = possible
                # Round the other requests outwards to preserve the min or max.
                outward = math.ceil if policy == b'not_larger' else math.floor
                data = [outward(a * scale) for a, _ in pairs]
                if any(d <= 0 or d >= 1 << 63 for d in data):
                    continue
        elif op.startswith('Reduce') and attrs.get('keepdims', 1):
            if name not in inputs or len(src) != len(dst) or any(a != b and b != 1 for a, b in zip(src, dst)):
                continue
            data = [i for i, d in enumerate(src) if d != dst[i]]
            # An extra reduction over a singleton changes no grouping.
            if len(data) < dims[0]:
                data.extend([i for i, d in enumerate(src) if d == 1][:dims[0] - len(data)])
        elif op in ('Squeeze', 'Unsqueeze') or op.startswith('Reduce'):
            if op == 'Unsqueeze':
                src, dst = dst, src
            data = removed(src, dst)
            if data is None:
                continue
            if op.startswith('Reduce'):
                # The two greedy matches bound each retained dimension.
                # A single deletion can move only within a run of equal extents.
                rev = removed(src[::-1], dst[::-1])
                other = [len(src) - 1 - i for i in reversed(rev)]
                if [i for i in data if src[i] != 1] != [i for i in other if src[i] != 1]:
                    if dims == (1,) and len(data) == 1 and len(src) <= 6:
                        controls[n.output[0]] = (len(src), other[0], data[0])
                    continue
                if name not in inputs:
                    continue
            elif any(src[i] != 1 for i in data):
                continue
        else:
            continue
        if name in inputs and len(data) == dims[0]:
            fixed[name] = np.asarray(data, dtype=np.int64)
    return fixed, controls


def _empty_inputs(model):
    """Resolve known empty operands before allocating any device buffers."""
    from onnx import TensorProto as T, checker, helper, numpy_helper, shape_inference
    from math import inf
    import numpy as np

    identities = {'ReduceSum': 0, 'ReduceL1': 0, 'ReduceL2': 0, 'ReduceSumSquare': 0,
                  'ReduceProd': 1, 'ReduceLogSum': -inf, 'ReduceLogSumExp': -inf,
                  'ReduceMin': inf, 'ReduceMax': -inf}
    supported = identities.keys() | {'Gemm', 'MatMul', 'Concat'}
    if model.graph.quantization_annotation or not any(n.op_type in supported for n in model.graph.node):
        return model
    if not (any(d.HasField('dim_value') and d.dim_value == 0 for v in model.graph.input
                for d in v.type.tensor_type.shape.dim) or any(0 in t.dims for t in model.graph.initializer)):
        return model
    checker.check_model(model)
    model = shape_inference.infer_shapes(model, check_type=True, strict_mode=True)
    g = model.graph
    values = {v.name: v.type.tensor_type for v in (*g.input, *g.value_info)}
    constants = {t.name: t for t in g.initializer}
    for t in constants.values():
        values[t.name] = helper.make_tensor_type_proto(t.data_type, t.dims).tensor_type
    shapes = {x: tuple(d.dim_value for d in t.shape.dim) for x, t in values.items()
              if t.HasField('shape') and all(d.HasField('dim_value') and d.dim_value >= 0 for d in t.shape.dim)}
    nodes, _, literal, emit = _new_nodes(g)

    def broadcast(n, value, dst):
        n.CopyFrom(helper.make_node('Expand', [value, literal(dst)], n.output) if dst else
                   helper.make_node('Identity', [value], n.output))

    for n in g.node:
        nodes.append(n)
        if n.domain or n.op_type not in supported or not any(0 in shapes.get(x, ()) for x in n.input):
            continue
        attrs = {a.name: helper.get_attribute_value(a) for a in n.attribute}
        if n.op_type == 'Concat':
            if any(x not in shapes for x in n.input):
                continue
            rank = len(shapes[n.input[0]])
            axis = attrs['axis']
            first_axis = -rank if model.opset_import[0].version >= 11 else 0
            if not first_axis <= axis < rank or any(len(shapes[x]) != rank for x in n.input):
                raise ValueError('invalid empty Concat axis or rank')
            keep = [x for x in n.input if shapes[x][axis]]
            if len(keep) == 1:
                n.CopyFrom(helper.make_node('Identity', keep, n.output))
            elif keep:
                n.input[:] = keep
            continue
        if n.op_type in ('MatMul', 'Gemm'):
            from tensor_ops import matrices
            if any(x and x not in shapes for x in n.input):
                continue
            a, b = (shapes[x] for x in n.input[:2])
            if n.op_type == 'Gemm':
                if len(b) != 2 or (model.opset_import[0].version < 29 and len(a) != 2):
                    raise ValueError('invalid Gemm rank')
            (left, right), _ = matrices((a, b), attrs)
            if a[left.index('k')] != 0:
                continue
            dst = np.broadcast_shapes(a[:-2], b[:-2])
            dst += tuple(s[axes.index(i)] for s, axes, i in ((a, left, 'm'), (b, right, 'n')) if i in axes)
            if 0 in dst:
                continue
            dtype = values[n.input[0]].elem_type
            c = n.input[2] if len(n.input) == 3 else ''
            beta = attrs.get('beta', 1.)
            if not math.isfinite(attrs.get('alpha', 1.)) or not math.isfinite(beta):
                raise ValueError('nonfinite Gemm scale with empty inputs')
            if c and np.broadcast_shapes(shapes[c], dst) != dst:
                raise ValueError('Gemm bias must broadcast to the product shape')
            value = c if c and beta else literal(0, dtype)
            if c and beta not in (0., 1.):
                nodes.pop()
                if dtype in (T.FLOAT16, T.BFLOAT16):
                    scaled = emit('Mul', emit('Cast', c, to=T.FLOAT), literal(beta, T.FLOAT))
                    value = emit('Cast', scaled, to=dtype)
                elif dtype in (T.FLOAT, T.DOUBLE):
                    value = emit('Mul', c, literal(beta, dtype))
                else:
                    raise ValueError('scaled integer Gemm bias needs an explicit conversion')
                nodes.append(n)
            broadcast(n, value, dst)
            continue
        if n.input[0] not in shapes or 0 not in shapes[n.input[0]]:
            continue
        t = values[n.input[0]]
        src = shapes[n.input[0]]
        axes = attrs.get('axes', ())
        if len(n.input) > 1 and n.input[1]:
            a = constants.get(n.input[1])
            if (a is None or a.data_location or a.external_data or a.HasField('segment')
                    or a.data_type != T.INT64 or len(a.dims) != 1):
                continue
            axes = numpy_helper.to_array(a).tolist()
        if not axes and not attrs.get('noop_with_empty_axes'):
            axes = range(len(src))
        if any(not -len(src) <= i < len(src) for i in axes):
            raise ValueError('invalid reduction axis')
        reduced = {i % len(src) for i in axes}
        dst = tuple(1 if i in reduced else d for i, d in enumerate(src)
                    if i not in reduced or attrs.get('keepdims', 1))
        if 0 in dst or len(reduced) != len(axes):
            continue
        identity = identities[n.op_type]
        dtype = helper.tensor_dtype_to_np_dtype(t.elem_type)
        if dtype.kind in 'iub' and abs(identity) == inf:
            if n.op_type not in ('ReduceMin', 'ReduceMax'):
                continue
            lo, hi = (0, 1) if dtype.kind == 'b' else (np.iinfo(dtype).min, np.iinfo(dtype).max)
            identity = lo if identity < 0 else hi
        broadcast(n, literal(identity, t.elem_type), dst)
    del g.node[:]
    g.node.extend(nodes)
    return model


def _guard_logcumsumexp(graph):
    """The schema's scan evaluates Min/Max even for a NaN prefix."""
    from onnx import TensorProto as T, helper

    types = {v.name: v.type.tensor_type.elem_type for v in (*graph.input, *graph.value_info, *graph.output)}
    types.update((t.name, t.data_type) for t in graph.initializer)
    nodes, fresh, literal, emit = _new_nodes(graph)
    for n in graph.node:
        if n.op_type != 'LogCumSumExp' or types.get(n.input[0]) not in (T.FLOAT, T.FLOAT16, T.BFLOAT16):
            nodes.append(n)
            continue
        x, y = n.input[0], n.output[0]
        axis = next((a.i for a in n.attribute if a.name == 'axis'), 0)
        nan = emit('IsNaN', x)
        n.input[0] = emit('Where', nan, literal(0, types[x]), x)
        n.output[0] = fresh()
        nodes.append(n)
        count = emit('CumSum', emit('Cast', nan, to=T.INT32), literal(axis))
        mask = emit('Greater', count, literal(0, T.INT32))
        nodes.append(helper.make_node('Where', [mask, literal(math.nan, types[x]), n.output[0]], [y]))
    del graph.node[:]
    graph.node.extend(nodes)


def _lower_shrink(graph, version, byte):
    """Lower Shrink to typed comparisons and shifts before lower_math."""
    from onnx import TensorProto as T, helper

    if version < 9:
        raise ValueError('Shrink requires opset 9 or later')
    import numpy as np
    narrow_int = (T.INT8, T.UINT8, T.INT16, T.UINT16)
    types = {v.name: v.type.tensor_type.elem_type for v in (*graph.input, *graph.value_info, *graph.output)
             if v.type.HasField('tensor_type') and v.type.tensor_type.elem_type}
    types.update((t.name, t.data_type) for t in graph.initializer)
    nodes, _, literal, emit = _new_nodes(graph)
    for n in graph.node:
        if n.op_type != 'Shrink' or n.output[0] in byte:
            nodes.append(n)
            continue
        attrs = {a.name: helper.get_attribute_value(a) for a in n.attribute}
        if len(n.input) != 1 or len(n.output) != 1 or not n.input[0] or not n.output[0] or set(attrs) - {'bias', 'lambd'}:
            raise ValueError('invalid Shrink ports or attributes')
        bias = float(attrs.get('bias', 0.0))
        lambd = float(attrs.get('lambd', 0.5))
        if not math.isfinite(bias) or not math.isfinite(lambd):
            raise ValueError('Shrink requires finite bias and lambd')
        x, y = n.input[0], n.output[0]
        dtype = types.get(x)
        if dtype in (T.FLOAT, T.FLOAT16, T.BFLOAT16, T.DOUBLE):
            calc = T.DOUBLE if dtype == T.DOUBLE else T.FLOAT
            src = x if dtype == calc else emit('Cast', x, to=calc)
            zero = literal(0.0, calc)
            neg_lambd = 0.0 if lambd == 0.0 else -lambd
            no_bias = bias == 0.0 and lambd >= 0.0
            pos_val = src if no_bias else emit('Sub', src, literal(bias, calc))
            pos = emit('Where', emit('Greater', src, literal(lambd, calc)), pos_val, zero)
            neg_val = src if no_bias else emit('Add', src, literal(bias, calc))
            out = emit('Where', emit('Less', src, literal(neg_lambd, calc)), neg_val, pos)
            if dtype != calc:
                out = emit('Cast', out, to=dtype)
        elif dtype in (*narrow_int, T.INT32, T.UINT32, T.INT64, T.UINT64):
            bounds = np.iinfo(helper.tensor_dtype_to_np_dtype(dtype))
            lo, hi = bounds.min, bounds.max
            wide = None

            def add_int(d):
                nonlocal wide
                if not d:
                    return x
                if lo <= d <= hi:
                    op, mag = 'Add', d
                elif lo <= -d <= hi:
                    op, mag = 'Sub', -d
                else:
                    raise ValueError('Shrink bias exceeds integer type range')
                if version < 14 and dtype in narrow_int:
                    if wide is None:
                        wide = emit('Cast', x, to=T.INT32)
                    return emit('Cast', emit(op, wide, literal(mag, T.INT32)), to=dtype)
                return emit(op, x, literal(mag, dtype))

            def add_real(delta, x_lo, x_hi):
                if delta == 0.0:
                    return x
                if delta.is_integer():
                    return add_int(int(delta))
                # Truncate x + delta toward zero without floating promotion.
                f = math.floor(delta)
                if x_hi < -f:
                    return add_int(f + 1)
                if x_lo >= -f:
                    return add_int(f)
                return emit('Where', emit('Less', x, literal(-f, dtype)), add_int(f + 1), add_int(f))

            # For integer x, x > lambd iff x > floor(lambd) and x < -lambd iff x < -floor(lambd).
            hi_thr = math.floor(lambd)
            lo_thr = -hi_thr
            if lo_thr > hi:
                out = add_real(bias, lo, hi)
            else:
                if hi_thr >= hi:
                    pos = None
                else:
                    pos_val = add_real(-bias, max(lo, hi_thr + 1, lo_thr), hi)
                    if max(lo, lo_thr) > hi_thr:
                        pos = pos_val
                    else:
                        pos = emit('Where', emit('Greater', x, literal(hi_thr, dtype)), pos_val, literal(0, dtype))
                if lo_thr <= lo:
                    out = pos if pos is not None else emit('Where', emit('Less', x, x), x, literal(0, dtype))
                else:
                    neg_val = add_real(bias, lo, lo_thr - 1)
                    if pos is None:
                        pos = literal(0, dtype)
                    out = emit('Where', emit('Less', x, literal(lo_thr, dtype)), neg_val, pos)
        else:
            raise ValueError('unsupported Shrink tensor type')
        if nodes and nodes[-1].output == [out]:
            nodes[-1].output[0] = y
        else:
            nodes.append(helper.make_node('Identity', [out], [y]))
    del graph.node[:]
    graph.node.extend(nodes)


def _lower_tfidf(graph, version):
    """Lower numeric TfIdfVectorizer to fixed window gathers, comparisons, reductions and weighting."""
    import numpy as np
    from onnx import TensorProto as T, helper, numpy_helper

    if version < 9:
        raise ValueError('TfIdfVectorizer requires opset 9 or later')
    types = {v.name: v.type.tensor_type for v in (*graph.input, *graph.value_info, *graph.output)
             if v.type.HasField('tensor_type') and v.type.tensor_type.elem_type}
    types.update({t.name: helper.make_tensor_type_proto(t.data_type, t.dims).tensor_type
                  for t in graph.initializer})
    nodes, fresh, literal, emit = _new_nodes(graph)
    allowed_attrs = {'mode', 'min_gram_length', 'max_gram_length', 'max_skip_count',
                     'ngram_counts', 'ngram_indexes', 'pool_int64s', 'pool_strings', 'weights'}
    required_attrs = {'mode', 'min_gram_length', 'max_gram_length', 'max_skip_count',
                      'ngram_counts', 'ngram_indexes'}
    i32_lo, i32_hi = -(1 << 31), (1 << 31) - 1

    def add_tensor(array):
        name = fresh()
        graph.initializer.append(numpy_helper.from_array(np.asarray(array), name))
        return name

    for n in graph.node:
        if n.op_type != 'TfIdfVectorizer':
            nodes.append(n)
            continue
        if n.domain or n.overload or len(n.input) != 1 or len(n.output) != 1 or not n.input[0] or not n.output[0]:
            raise ValueError('invalid TfIdfVectorizer ports')
        attrs = {a.name: helper.get_attribute_value(a) for a in n.attribute}
        if not required_attrs <= attrs.keys() or attrs.keys() - allowed_attrs:
            raise ValueError('invalid TfIdfVectorizer attributes')
        if 'pool_strings' in attrs:
            raise ValueError('TfIdfVectorizer supports numeric pool_int64s only')
        if 'pool_int64s' not in attrs:
            raise ValueError('TfIdfVectorizer requires pool_int64s')

        x, y = n.input[0], n.output[0]
        src = types.get(x)
        if src is None or src.elem_type not in (T.INT32, T.INT64):
            raise ValueError('TfIdfVectorizer requires INT32 or INT64 input')
        if (not src.HasField('shape') or len(src.shape.dim) not in (1, 2)
                or any(not d.HasField('dim_value') or d.dim_value < 0 for d in src.shape.dim)):
            raise ValueError('TfIdfVectorizer requires static 1-D or 2-D input shape')
        x_dims = tuple(d.dim_value for d in src.shape.dim)
        if len(x_dims) == 2 and x_dims[0] == 0:
            raise ValueError('TfIdfVectorizer requires positive batch dimension')
        rows, cols = (1, x_dims[0]) if len(x_dims) == 1 else x_dims
        dtype = src.elem_type
        cmp_np = np.int32 if dtype == T.INT32 else np.int64
        elem_bytes = 4 if dtype == T.INT32 else 8

        mode = attrs['mode']
        if mode not in (b'TF', b'IDF', b'TFIDF'):
            raise ValueError('TfIdfVectorizer mode must be TF, IDF or TFIDF')
        min_len = int(attrs['min_gram_length'])
        max_len = int(attrs['max_gram_length'])
        max_skip = int(attrs['max_skip_count'])
        if min_len < 1 or max_len < min_len or max_skip < 0:
            raise ValueError('invalid TfIdfVectorizer gram lengths or max_skip_count')
        pool = attrs['pool_int64s']
        ngram_counts = attrs['ngram_counts']
        ngram_indexes = attrs['ngram_indexes']
        if (not ngram_counts or ngram_counts[0] != 0 or ngram_counts[-1] > len(pool)
                or any(ngram_counts[i] > ngram_counts[i + 1] for i in range(len(ngram_counts) - 1))):
            raise ValueError('invalid TfIdfVectorizer ngram_counts')
        if not ngram_indexes or any(v < 0 for v in ngram_indexes):
            raise ValueError('TfIdfVectorizer ngram_indexes must be nonempty and nonnegative')
        output_size = max(ngram_indexes) + 1
        out_shape = (output_size,) if len(x_dims) == 1 else (rows, output_size)
        dst = types.get(y)
        if dst is not None:
            if dst.elem_type not in (0, T.FLOAT):
                raise ValueError('TfIdfVectorizer output must be float32')
            if (dst.HasField('shape') and all(d.HasField('dim_value') for d in dst.shape.dim)
                    and tuple(d.dim_value for d in dst.shape.dim) != out_shape):
                raise ValueError('TfIdfVectorizer output shape disagrees with ngram_indexes')
        weights = [float(v) for v in attrs.get('weights', ())]
        if weights and len(weights) != output_size:
            raise ValueError('TfIdfVectorizer weights length must equal output size')
        if rows * output_size * 4 >= 2**32:
            raise ValueError('TfIdfVectorizer output exceeds 32-bit device address space')

        # Parse CSR pool levels; duplicate n-grams keep the last entry (trie semantics).
        active = {}
        ngram_id = 0
        for i, start in enumerate(ngram_counts):
            gram_len = i + 1
            end = ngram_counts[i + 1] if i + 1 < len(ngram_counts) else len(pool)
            items = end - start
            if items % gram_len:
                raise ValueError('TfIdfVectorizer pool slice is not divisible by n-gram length')
            n_grams = items // gram_len
            if ngram_id + n_grams > len(ngram_indexes):
                raise ValueError('TfIdfVectorizer ngram_indexes shorter than pool n-grams')
            if min_len <= gram_len <= min(cols, max_len) and n_grams:
                table = active.setdefault(gram_len, {})
                for j in range(n_grams):
                    gram = tuple(pool[start + j * gram_len : start + (j + 1) * gram_len])
                    table[gram] = ngram_indexes[ngram_id + j]
            ngram_id += n_grams
        if ngram_id != len(ngram_indexes):
            raise ValueError('TfIdfVectorizer ngram_indexes length disagrees with pool n-grams')

        if dtype == T.INT32:
            # No input token can match a pool entry outside the INT32 range.
            for length, table in list(active.items()):
                active[length] = {g: idx for g, idx in table.items() if all(i32_lo <= v <= i32_hi for v in g)}
                if not active[length]:
                    del active[length]
        if not active:
            emit('Expand', literal(0.0, T.FLOAT), literal(out_shape), dst=y)
            continue

        # Check intermediate tensor and INT32 count bounds before building window index tables.
        windows_by_len = {}
        total_windows = 0
        for gram_len, table in active.items():
            if gram_len == 1:
                max_step, w_count = 1, cols
            else:
                max_step = min(max_skip + 1, (cols - 1) // (gram_len - 1))
                w_count = max_step * cols - (gram_len - 1) * max_step * (max_step + 1) // 2
            k_count = len(table)
            if (w_count <= 0 or rows * k_count * w_count * elem_bytes >= 2**32
                    or w_count * 8 >= 2**32):
                raise ValueError('TfIdfVectorizer match tensor exceeds 32-bit device address space')
            total_windows += w_count
            windows_by_len[gram_len] = (max_step, w_count)
        if total_windows >= (1 << 31):
            raise ValueError('TfIdfVectorizer window count exceeds signed INT32')

        x_2d = x if len(x_dims) == 2 else emit('Reshape', x, literal((1, cols)))
        count_parts = []
        out_idxs = []
        for gram_len, table in sorted(active.items()):
            max_step, w_count = windows_by_len[gram_len]
            k_count = len(table)
            out_idxs.extend(table.values())
            match = None
            for t, tokens in enumerate(zip(*table)):
                if gram_len == 1:
                    tok_view = emit('Reshape', x_2d, literal((rows, 1, cols)))
                else:
                    # Each stride contributes consecutive window starts.
                    # Build one gather at a time without boxed per-token lists.
                    indices = np.empty((1, w_count), dtype=np.int64)
                    start = 0
                    for step in range(1, max_step + 1):
                        width = cols - (gram_len - 1) * step
                        indices[0, start:start + width] = np.arange(t * step, t * step + width)
                        start += width
                    tok_view = emit('Gather', x_2d, add_tensor(indices), axis=1)
                pat = add_tensor(np.asarray(tokens, dtype=cmp_np).reshape(1, k_count, 1))
                eq = emit('Equal', tok_view, pat)
                match = eq if match is None else emit('And', match, eq)
            hit = emit('Cast', match, to=T.INT32)
            if w_count == 1:
                part = emit('Reshape', hit, literal((rows, k_count)))
            elif version >= 13:
                part = emit('ReduceSum', hit, literal((2,)), keepdims=0)
            else:
                part = emit('ReduceSum', hit, axes=[2], keepdims=0)
            count_parts.append(part)

        counts_all = count_parts[0] if len(count_parts) == 1 else emit('Concat', *count_parts, axis=1)
        k_total = len(out_idxs)
        if k_total == output_size and all(j == k for k, j in enumerate(out_idxs)):
            freq = counts_all
        elif len(set(out_idxs)) == k_total:
            src_counts = counts_all
            if k_total != output_size:
                zero_col = emit('Expand', literal(0, T.INT32), literal((rows, 1)))
                src_counts = emit('Concat', counts_all, zero_col, axis=1)
            gather_idx = np.full(output_size, k_total, dtype=np.int32)
            gather_idx[out_idxs] = np.arange(k_total, dtype=np.int32)
            freq = emit('Gather', src_counts, add_tensor(gather_idx), axis=1)
        elif version >= 16:
            # Add each matching column to its output bin without materializing
            # a vocabulary-by-output one-hot matrix.
            zeros = emit('Expand', literal(0, T.INT32), literal((rows, output_size)))
            indices = add_tensor(np.asarray(out_idxs, dtype=np.int32).reshape(1, k_total))
            if rows > 1:
                indices = emit('Expand', indices, literal((rows, k_total)))
            freq = emit('ScatterElements', zeros, indices, counts_all, axis=1, reduction='add')
        else:
            if k_total * output_size * 4 >= 2**32:
                raise ValueError('TfIdfVectorizer aggregation matrix exceeds 32-bit device address space')
            mat = np.zeros((k_total, output_size), dtype=np.int32)
            for k, idx in enumerate(out_idxs):
                mat[k, idx] = 1
            freq = emit('MatMul', counts_all, add_tensor(mat))

        if mode == b'IDF':
            freq = emit('Greater', freq, literal(0, T.INT32))
        if weights and mode != b'TF':
            w = add_tensor(np.asarray(weights, dtype=np.float32).reshape(1, output_size))
            if mode == b'IDF':
                out = emit('Where', freq, w, literal(0.0, T.FLOAT))
            else:
                out = emit('Mul', emit('Cast', freq, to=T.FLOAT), w)
        else:
            out = emit('Cast', freq, to=T.FLOAT)

        if len(x_dims) == 1:
            emit('Reshape', out, literal((output_size,)), dst=y)
        else:
            nodes[-1].output[0] = y
    del graph.node[:]
    graph.node.extend(nodes)


_CONTAINER_OPS = frozenset({
    'Optional', 'OptionalHasElement', 'OptionalGetElement',
    'SequenceEmpty', 'SequenceConstruct', 'SequenceInsert',
    'SequenceAt', 'SequenceErase', 'SequenceLength',
    'ConcatFromSequence', 'SplitToSequence', 'SequenceMap',
})


class _SplitView:
    """Compact O(1) lazy view of a regular SplitToSequence axis."""
    __slots__ = ('src', 'axis', 'dim', 'chunk', 'squeeze', 'count')

    def __init__(self, src, axis, dim, chunk, squeeze):
        self.src, self.axis, self.dim, self.chunk, self.squeeze = src, axis, dim, chunk, squeeze
        self.count = (dim + chunk - 1) // chunk if dim else 0

    def __len__(self):
        return self.count

    def __getitem__(self, i):
        if not 0 <= i < self.count:
            raise IndexError(i)
        start = i * self.chunk
        return (self.src, self.axis, start, min(self.chunk, self.dim - start), self.squeeze, self.dim)


class _MapSpec:
    """Shared invocation state for a statically known SequenceMap."""
    __slots__ = ('body', 'inputs', 'count', 'out_types', 'fixed', 'cache')

    def __init__(self, body, inputs, count, out_types):
        self.body = body
        self.inputs = inputs
        self.count = count
        self.out_types = out_types
        self.fixed = None
        self.cache = {}


class _MapView:
    """Compact O(1) lazy view of one output sequence of a SequenceMap."""
    __slots__ = ('spec', 'out_idx')

    def __init__(self, spec, out_idx):
        self.spec = spec
        self.out_idx = out_idx

    def __len__(self):
        return self.spec.count

    def __getitem__(self, i):
        if not 0 <= i < self.spec.count:
            raise IndexError(i)
        return (self.spec, i, self.out_idx)


def _subgraph_refs(graph, *, nested=False):
    """Collect outer value names referenced inside nested control-flow subgraphs."""
    from onnx import AttributeProto

    refs = set()

    def walk(g, is_nested):
        local = {v.name for v in g.input} | {t.name for t in g.initializer} if is_nested else set()
        for n in g.node:
            if is_nested:
                refs.update(x for x in n.input if x and x not in local)
            for a in n.attribute:
                if a.type == AttributeProto.GRAPH:
                    walk(a.g, True)
                elif a.type == AttributeProto.GRAPHS:
                    for sub in a.graphs:
                        walk(sub, True)
            if is_nested:
                local.update(y for y in n.output if y)
        if is_nested:
            refs.update(v.name for v in g.output if v.name and v.name not in local)

    walk(graph, nested)
    return refs


def _normalize_containers(model):
    """Normalize statically known Optional and Sequence values into tensor edges."""
    from copy import deepcopy
    import onnx
    from onnx import AttributeProto, TensorProto as T, helper

    graph = model.graph
    if not any(not n.domain and n.op_type in _CONTAINER_OPS for n in graph.node):
        return False
    version = model.opset_import[0].version
    onnx.checker.check_model(model)
    inferred = onnx.shape_inference.infer_shapes(model, check_type=True, strict_mode=True)
    types = {v.name: v.type for v in (*inferred.graph.input, *inferred.graph.value_info, *inferred.graph.output)}
    types.update({t.name: helper.make_tensor_type_proto(t.data_type, t.dims) for t in graph.initializer})

    outputs = {v.name for v in graph.output}
    pinned = outputs | _subgraph_refs(graph)
    int_types = (T.INT32, T.INT64)
    nodes, fresh, literal, emit = _new_nodes(graph)
    # optionals[name] = (present, ref); sequences[name] = list | _SplitView | _MapView.
    optionals, sequences, aliases, eliminable, sliced = {}, {}, {}, set(), {}
    changed = False

    def tensor_shape(name):
        tp = types.get(name)
        if tp is None or not tp.HasField('tensor_type') or not tp.tensor_type.HasField('shape'):
            return None
        dims = tp.tensor_type.shape.dim
        return tuple(d.dim_value for d in dims) if all(d.HasField('dim_value') and d.dim_value >= 0 for d in dims) else None

    def static_int(name, *, scalar=False):
        name = aliases.get(name, name)
        if name in optionals or name in sequences:
            return None
        try:
            arr = _static_tensor(model, nodes, name, int_types, value_info=inferred.graph.value_info, target=fresh())
        except (ValueError, RuntimeError, TypeError, KeyError):
            return None
        if arr is None:
            return None
        return int(arr.item()) if scalar and arr.ndim <= 1 and arr.size == 1 else (None if scalar else arr)

    def rename_subgraph(sub, outer_bound):
        sub_local = {v.name for v in sub.input} | {t.name for t in sub.initializer}
        for sn in sub.node:
            for k, sx in enumerate(sn.input):
                if sx and sx not in sub_local:
                    sn.input[k] = outer_bound.get(sx, sx)
            for sa in sn.attribute:
                if sa.type in (AttributeProto.GRAPH, AttributeProto.GRAPHS):
                    inner = {k: v for k, v in outer_bound.items() if k not in sub_local}
                    for sg in ([sa.g] if sa.type == AttributeProto.GRAPH else sa.graphs):
                        rename_subgraph(sg, inner)
            sub_local.update(sy for sy in sn.output if sy)
        for sv in sub.output:
            if sv.name and sv.name not in sub_local:
                sv.name = outer_bound.get(sv.name, sv.name)

    # Charge expanded bodies once, even when several outputs or consumers
    # reuse an invocation. A lazy selection need not expand the whole map.
    map_slots = 0

    def materialize(item):
        nonlocal map_slots
        if isinstance(item, str):
            return aliases.get(item, item)
        if isinstance(item[0], _MapSpec):
            spec, idx, out_idx = item
            if idx not in spec.cache:
                map_slots += max(1, len(spec.body.node))
                _check_unroll(map_slots)
                if spec.fixed is None:
                    spec.fixed = {}
                    for t in spec.body.initializer:
                        name = fresh()
                        spec.fixed[t.name] = name
                        graph.initializer.append(t)
                        graph.initializer[-1].name = name
                        types[name] = helper.make_tensor_type_proto(t.data_type, t.dims)
                actual = [materialize(src if isinstance(src, str) else src[idx]) for src in spec.inputs]
                bound = dict(spec.fixed)
                bound.update(zip((v.name for v in spec.body.input), actual, strict=True))
                for bn in spec.body.node:
                    if not bn.domain and bn.op_type == 'Identity' and len(bn.input) == 1 and len(bn.output) == 1:
                        x0 = bn.input[0]
                        bound[bn.output[0]] = bound.get(x0, x0)
                        continue
                    part = deepcopy(bn)
                    part.ClearField('name')
                    part.input[:] = [bound.get(x, x) for x in bn.input]
                    for sa in part.attribute:
                        if sa.type == AttributeProto.GRAPH:
                            rename_subgraph(sa.g, bound)
                        elif sa.type == AttributeProto.GRAPHS:
                            for sg in sa.graphs:
                                rename_subgraph(sg, bound)
                    for j, by in enumerate(bn.output):
                        if by:
                            out_name = fresh()
                            part.output[j] = bound[by] = out_name
                            eliminable.add(out_name)
                    nodes.append(part)
                res = []
                for k, v in enumerate(spec.body.output):
                    name = bound.get(v.name, v.name)
                    if name not in types and spec.out_types[k] is not None:
                        types[name] = spec.out_types[k]
                    res.append(name)
                spec.cache[idx] = tuple(res)
            return spec.cache[idx][out_idx]
        if item in sliced:
            return sliced[item]
        src, axis, start, length, squeeze, dim = item
        src = aliases.get(src, src)
        if start == 0 and length == dim and not squeeze:
            out = src
        else:
            out = emit('Slice', src, literal((start,)), literal((start + length,)), literal((axis,)))
            if squeeze:
                out = emit('Squeeze', out, literal((axis,))) if version >= 13 else emit('Squeeze', out, axes=[axis])
            if (dims := tensor_shape(src)) is not None:
                out_dims = list(dims)
                if squeeze:
                    del out_dims[axis]
                else:
                    out_dims[axis] = length
                types[out] = helper.make_tensor_type_proto(types[src].tensor_type.elem_type, out_dims)
        sliced[item] = out
        return out

    def bind_tensor(target, dst):
        target = aliases.get(target, target)
        if target in types:
            types[dst] = types[target]
        if dst in pinned:
            nodes.append(helper.make_node('Identity', [target], [dst]))
        else:
            aliases[dst] = target

    def emit_scalar(val, dtype, dst):
        nodes.append(helper.make_node('Constant', [], [dst], value=helper.make_tensor('', dtype, [], [val])))
        types[dst] = helper.make_tensor_type_proto(dtype, [])

    def is_non_optional(name):
        return name in sequences or (name in types and (types[name].HasField('tensor_type')
                                                        or types[name].HasField('sequence_type')))

    for n in graph.node:
        for i, x in enumerate(n.input):
            if x in aliases:
                n.input[i] = aliases[x]
                changed = True
        op = n.op_type
        if n.domain:
            nodes.append(n)
            continue

        if op == 'Identity' and len(n.input) == 1 and len(n.output) == 1:
            x, y = n.input[0], n.output[0]
            if x in optionals:
                optionals[y] = optionals[x]
                eliminable.add(y)
            elif x in sequences:
                sequences[y] = sequences[x]
                eliminable.add(y)
            nodes.append(n)
        elif op == 'Optional':
            y = n.output[0]
            args = [x for x in n.input if x]
            optionals[y] = (True, args[0]) if args else (False, None)
            eliminable.add(y)
            nodes.append(n)
        elif op == 'OptionalHasElement':
            y, args = n.output[0], [x for x in n.input if x]
            if not args:
                present = False
            elif args[0] in optionals:
                present = optionals[args[0]][0]
            elif is_non_optional(args[0]):
                present = True
            else:
                nodes.append(n)
                continue
            emit_scalar(present, T.BOOL, y)
            changed = True
        elif op == 'OptionalGetElement':
            x, y = n.input[0], n.output[0]
            if x in optionals:
                if not optionals[x][0]:
                    raise ValueError('OptionalGetElement on empty optional')
                target = optionals[x][1]
            elif is_non_optional(x):
                target = x
            else:
                nodes.append(n)
                continue
            if target in sequences:
                sequences[y] = sequences[target]
                eliminable.add(y)
                nodes.append(helper.make_node('Identity', [target], [y]))
            elif target in types and types[target].HasField('sequence_type'):
                nodes.append(helper.make_node('Identity', [target], [y]))
            else:
                bind_tensor(target, y)
            changed = True
        elif op in ('SequenceEmpty', 'SequenceConstruct'):
            y = n.output[0]
            sequences[y] = [] if op == 'SequenceEmpty' else list(n.input)
            eliminable.add(y)
            nodes.append(n)
        elif op in ('SequenceInsert', 'SequenceErase') and n.input[0] in sequences:
            seq, y = sequences[n.input[0]], n.output[0]
            pos_arg = n.input[2] if op == 'SequenceInsert' and len(n.input) >= 3 else (
                n.input[1] if op == 'SequenceErase' and len(n.input) >= 2 else '')
            p = static_int(pos_arg, scalar=True) if pos_arg else None
            if pos_arg and p is None:
                nodes.append(n)
                continue
            n_len = len(seq)
            _check_unroll(n_len)
            items = list(seq)
            if op == 'SequenceInsert':
                if p is not None and not -n_len <= p <= n_len:
                    raise ValueError('SequenceInsert position out of range')
                items.insert(n_len if p is None else p, n.input[1])
            else:
                if not n_len or (p is not None and not -n_len <= p < n_len):
                    raise ValueError('SequenceErase position out of range' if n_len else 'SequenceErase on empty sequence')
                del items[-1 if p is None else p]
            sequences[y] = items
            eliminable.add(y)
            nodes.append(n)
        elif op == 'SequenceLength' and n.input[0] in sequences:
            emit_scalar(len(sequences[n.input[0]]), T.INT64, n.output[0])
            changed = True
        elif op == 'SequenceAt' and n.input[0] in sequences:
            seq, y = sequences[n.input[0]], n.output[0]
            p = static_int(n.input[1], scalar=True)
            if p is None:
                nodes.append(n)
                continue
            if not -len(seq) <= p < len(seq):
                raise ValueError('SequenceAt position out of range')
            bind_tensor(materialize(seq[p + len(seq) if p < 0 else p]), y)
            changed = True
        elif op == 'ConcatFromSequence' and n.input[0] in sequences:
            seq, y = sequences[n.input[0]], n.output[0]
            if not len(seq):
                raise ValueError('ConcatFromSequence on empty sequence')
            attrs = {a.name: helper.get_attribute_value(a) for a in n.attribute}
            axis, new_axis = int(attrs['axis']), int(attrs.get('new_axis', 0))
            if new_axis not in (0, 1):
                raise ValueError('invalid ConcatFromSequence new_axis')
            _check_unroll(len(seq) * (max(1, len(seq.spec.body.node)) if isinstance(seq, _MapView) else 1))
            elems = [materialize(seq[i]) for i in range(len(seq))]
            if (tp := types.get(elems[0])) is not None and tp.HasField('tensor_type') and tp.tensor_type.HasField('shape'):
                limit = len(tp.tensor_type.shape.dim) + new_axis
                if not -limit <= axis < limit:
                    raise ValueError('ConcatFromSequence axis out of range')
                axis %= limit
            if new_axis:
                parts = [emit('Unsqueeze', e, literal((axis,)), dst=y if len(elems) == 1 else None) if version >= 13
                         else emit('Unsqueeze', e, axes=[axis], dst=y if len(elems) == 1 else None) for e in elems]
                if len(elems) > 1:
                    emit('Concat', *parts, axis=axis, dst=y)
            elif len(elems) == 1:
                bind_tensor(elems[0], y)
            else:
                emit('Concat', *elems, axis=axis, dst=y)
            changed = True
        elif op == 'SplitToSequence':
            x, y = n.input[0], n.output[0]
            dims = tensor_shape(x)
            if dims is None:
                nodes.append(n)
                continue
            attrs = {a.name: helper.get_attribute_value(a) for a in n.attribute}
            axis, keepdims = int(attrs.get('axis', 0)), int(attrs.get('keepdims', 1))
            if not -len(dims) <= axis < len(dims) or keepdims not in (0, 1):
                raise ValueError('invalid SplitToSequence axis or keepdims')
            axis %= len(dims)
            dim = dims[axis]
            if len(n.input) < 2 or not n.input[1]:
                seq = _SplitView(x, axis, dim, 1, not keepdims)
            else:
                sp = static_int(n.input[1])
                if sp is None:
                    nodes.append(n)
                    continue
                if sp.ndim == 0:
                    chunk = int(sp.item())
                    if chunk <= 0:
                        raise ValueError('SplitToSequence split must be positive')
                    seq = _SplitView(x, axis, dim, chunk, False)
                elif sp.ndim == 1:
                    lengths = [int(v) for v in sp.tolist()]
                    if any(v < 0 for v in lengths) or sum(lengths) != dim:
                        raise ValueError('SplitToSequence split sizes disagree with input axis')
                    seq, pos = [], 0
                    for length in lengths:
                        seq.append((x, axis, pos, length, False, dim))
                        pos += length
                else:
                    raise ValueError('SplitToSequence split must be scalar or 1-D')
            sequences[y] = seq
            eliminable.add(y)
            nodes.append(n)
        elif op == 'SequenceMap':
            if not n.input or any(not x for x in n.input) or not n.output:
                raise ValueError('invalid SequenceMap ports')
            if len(n.attribute) != 1 or n.attribute[0].name != 'body' or n.attribute[0].type != AttributeProto.GRAPH:
                raise ValueError('SequenceMap requires a single body graph attribute')
            body = n.attribute[0].g
            if len(body.input) != len(n.input) or len(body.output) != len(n.output):
                raise ValueError('SequenceMap body arity mismatch')
            if (body.sparse_initializer or body.quantization_annotation
                    or {v.name for v in body.input} & {t.name for t in body.initializer}
                    or any(t.data_location or t.external_data or t.HasField('segment') for t in body.initializer)):
                raise ValueError('SequenceMap requires a dense body with inline non-overridable constants')
            if any(v.type.HasField('sequence_type') or v.type.HasField('optional_type')
                   for v in (*body.input, *body.output)):
                raise ValueError('SequenceMap body inputs and outputs must be tensors')
            if n.input[0] not in sequences:
                nodes.append(n)
                continue
            count = len(sequences[n.input[0]])
            if any(x not in sequences and (x in optionals or (x in types and not types[x].HasField('tensor_type')))
                   for x in n.input[1:]):
                nodes.append(n)
                continue
            map_inputs = [sequences.get(x, x) for x in n.input]
            if any(len(src) != count for src in map_inputs if not isinstance(src, str)):
                raise ValueError('SequenceMap input sequence lengths disagree')
            out_types = []
            for k, y in enumerate(n.output):
                bt = body.output[k].type
                if bt.HasField('tensor_type') and bt.tensor_type.HasField('shape'):
                    out_types.append(bt)
                elif y and y in types and types[y].HasField('sequence_type'):
                    out_types.append(types[y].sequence_type.elem_type)
                else:
                    out_types.append(bt if bt.HasField('tensor_type') else None)
            spec = _MapSpec(body, map_inputs, count, out_types)
            for k, y in enumerate(n.output):
                if y:
                    sequences[y] = _MapView(spec, k)
                    eliminable.add(y)
            nodes.append(n)
        else:
            nodes.append(n)

    live, kept = set(pinned), []
    for n in reversed(nodes):
        outs = [y for y in n.output if y]
        if outs and all(y in eliminable and y not in live for y in outs):
            changed = True
            continue
        kept.append(n)
        live.update(x for x in n.input if x)
        for a in n.attribute:
            if a.type == AttributeProto.GRAPH:
                live.update(_subgraph_refs(a.g, nested=True))
            elif a.type == AttributeProto.GRAPHS:
                for sg in a.graphs:
                    live.update(_subgraph_refs(sg, nested=True))
    kept.reverse()
    if not changed:
        return False
    model.ir_version = max(model.ir_version, 4)
    del graph.node[:]
    graph.node.extend(kept)
    stale = (set(aliases) | eliminable | {n.output[0] for n in kept if n.op_type == 'Constant' and len(n.output) == 1}) - outputs
    if stale:
        fresh_vi = [v for v in graph.value_info if v.name not in stale]
        del graph.value_info[:]
        graph.value_info.extend(fresh_vi)
    return True


def normalize_containers(model):
    """Normalize statically known Optional and Sequence ops without mutating caller input."""
    if not any(not n.domain and n.op_type in _CONTAINER_OPS for n in model.graph.node):
        return model
    from copy import deepcopy
    result = deepcopy(model)
    return result if _normalize_containers(result) else model


def _upgrade_legacy(model, target):
    """Preserve explicit broadcast axes before ONNX updates older schemas."""
    from copy import deepcopy
    import onnx
    from onnx import helper

    version = model.opset_import[0].version
    if version >= target:
        return model
    onnx.checker.check_model(model)
    result = deepcopy(model)
    if version < 7:
        # Reject training-mode Dropout/BatchNormalization and rewrite legacy
        # broadcast=1/axis attributes that ONNX's version converter drops.
        bcast_ops = {'Add', 'Sub', 'Mul', 'Div', 'Pow', 'And', 'Or', 'Xor'}
        need_infer = any(
            not n.domain and n.op_type in bcast_ops
            and any(a.name == 'broadcast' and a.i for a in n.attribute)
            for n in result.graph.node
        )
        types = {}
        if need_infer:
            inferred = onnx.shape_inference.infer_shapes(result, check_type=True, strict_mode=True)
            types = {v.name: v.type.tensor_type for v in (*inferred.graph.input, *inferred.graph.value_info, *inferred.graph.output)
                     if v.type.HasField('tensor_type') and v.type.tensor_type.HasField('shape')}
            types.update({t.name: helper.make_tensor_type_proto(t.data_type, t.dims).tensor_type
                          for t in result.graph.initializer})
        nodes, _, literal, emit = _new_nodes(result.graph)
        changed = False
        for n in result.graph.node:
            if n.domain:
                nodes.append(n)
                continue
            attrs = {a.name: helper.get_attribute_value(a) for a in n.attribute}
            if n.op_type == 'Dropout':
                if not attrs.get('is_test', 0):
                    if attrs.get('ratio', 0.5) != 0.0:
                        raise ValueError('only inference Dropout is supported')
                    for a in n.attribute:
                        if a.name == 'is_test':
                            a.i = 1
                            break
                    else:
                        n.attribute.append(helper.make_attribute('is_test', 1))
            if n.op_type == 'BatchNormalization' and not attrs.get('is_test', 0):
                raise ValueError('only inference BatchNormalization has fixed statistics')
            if n.op_type in bcast_ops and attrs.get('broadcast', 0):
                a_t, b_t = types.get(n.input[0]), types.get(n.input[1])
                if (a_t is None or b_t is None
                        or any(not d.HasField('dim_value') or d.dim_value <= 0 for d in a_t.shape.dim)
                        or any(not d.HasField('dim_value') or d.dim_value <= 0 for d in b_t.shape.dim)):
                    raise ValueError(f'legacy broadcast {n.op_type} requires static shapes')
                a_dims = [d.dim_value for d in a_t.shape.dim]
                b_dims = [d.dim_value for d in b_t.shape.dim]
                axis = attrs.get('axis', len(a_dims) - len(b_dims))
                if not 0 <= axis <= len(a_dims) - len(b_dims):
                    raise ValueError(f'invalid legacy broadcast axis for {n.op_type}')
                padded = [1] * axis + b_dims + [1] * (len(a_dims) - axis - len(b_dims))
                if padded != b_dims:
                    if version >= 5:
                        result.ir_version = max(result.ir_version, 4)
                        n.input[1] = emit('Reshape', n.input[1], literal(tuple(padded)))
                    else:
                        n.input[1] = emit('Reshape', n.input[1], shape=padded)
                kept_attrs = [a for a in n.attribute if a.name not in ('broadcast', 'axis')]
                del n.attribute[:]
                n.attribute.extend(kept_attrs)
                changed = True
            nodes.append(n)
        if changed:
            del result.graph.node[:]
            result.graph.node.extend(nodes)
    try:
        return onnx.version_converter.convert_version(result, target)
    except RuntimeError as exc:
        raise ValueError(f'cannot upgrade opset {version} graph to opset {target}') from exc


def expand_standard(model, scale_casts, private_ops, counts):
    """Expand standard function bodies at the imported opset, preserving native lowerings."""
    import onnx
    from onnx import defs, inliner

    if (len(model.opset_import) != 1 or model.opset_import[0].domain
            or model.training_info or any(n.domain for n in model.graph.node)):
        return model
    version = model.opset_import[0].version
    if not 1 <= version <= defs.onnx_opset_version():
        return model
    if version < 7:
        model = _upgrade_legacy(model, 10)
        version = model.opset_import[0].version
    from tensor_ops import _PROMOTE, _QUANT, lower_math
    # Resolve axis controls before expanding composite reductions. The
    # intermediate reduction can lose the declared result shape.
    known_values = {v.name for v in (*model.graph.input, *model.graph.value_info, *model.graph.output)}
    const_names = {t.name for t in model.graph.initializer}
    const_names.update(n.output[0] for n in model.graph.node if n.op_type == 'Constant' and n.output)
    param_graph = model.graph
    if any((n.op_type in ('CumSum', 'CumProd') or n.op_type.startswith('Reduce'))
           and len(n.input) > 1 and n.input[1] and n.input[1] not in const_names
           and (n.input[1] not in known_values or n.input[0] not in known_values or n.output[0] not in known_values)
           for n in model.graph.node):
        onnx.checker.check_model(model)
        param_graph = onnx.shape_inference.infer_shapes(model, check_type=True, strict_mode=True).graph
    fixed, controls = _shape_parameters(param_graph, version)
    # A length-zero index vector has exactly one possible value.
    for v in model.graph.input:
        t = v.type.tensor_type
        if (t.elem_type in (onnx.TensorProto.INT32, onnx.TensorProto.INT64) and len(t.shape.dim) == 1
                and t.shape.dim[0].HasField('dim_value') and t.shape.dim[0].dim_value == 0):
            import numpy as np
            fixed[v.name] = np.empty(0, dtype=onnx.helper.tensor_dtype_to_np_dtype(t.elem_type))
    if fixed or controls:
        onnx.checker.check_model(model)
        if fixed:
            model = bind_inputs(model, fixed)
        else:
            from copy import deepcopy
            model = deepcopy(model)
        if controls:
            _lower_controls(model.graph, controls)
    if version >= 8:
        model = _empty_inputs(model)
    lower = _PROMOTE | _QUANT | {'Slice', 'Dropout', 'Shrink'}
    functions = {s.name for s in defs.get_all_schemas() if not s.domain
                 and s.name not in lower and (s.has_function or s.has_context_dependent_function)}
    recurrent = {'RNN', 'GRU', 'LSTM'}
    control = {'If', 'Loop', 'Scan'} | recurrent
    byte = None
    while True:
        # Infer types between expansions. The recursive inliner lacks type
        # information for context-dependent calls inside a new function body.
        norm = normalize_containers(model)
        if norm is not model:
            model = norm
            continue
        branch = next((i for i, n in enumerate(model.graph.node) if n.op_type in control - recurrent), None)
        if branch is None:
            branch = next((i for i, n in enumerate(model.graph.node) if n.op_type in recurrent), None)
        for n in model.graph.node:
            if (n.op_type not in control
                    and not (branch is not None and not n.domain and n.op_type == 'SequenceMap')
                    and any(a.type in (onnx.AttributeProto.GRAPH, onnx.AttributeProto.GRAPHS)
                            for a in n.attribute)):
                raise ValueError(f'unsupported ONNX control flow in {n.op_type}')
        if (branch is None and byte is None and (model.graph.quantization_annotation or
                any(n.op_type in ('DequantizeLinear', 'QLinearConv') for n in model.graph.node))):
            from sequence import byte_regions
            from conv_onnx import fold_qdq_convs
            onnx.checker.check_model(model)
            model = onnx.shape_inference.infer_shapes(model, check_type=True, strict_mode=True)
            g = _canonical_graph(model.graph, keep_outputs=True)
            fold_qdq_convs(g, {t.name: t for t in g.initializer})
            if g is not model.graph:
                model.graph.CopyFrom(g)
            byte = byte_regions(g, version)
        op = next((n.op_type for n in model.graph.node if n.op_type in functions
                   and (not byte or n.output[0] not in byte)), None)
        if branch is None and op is None:
            break
        onnx.checker.check_model(model)
        model = onnx.shape_inference.infer_shapes(model, check_type=True, strict_mode=True)
        if branch is not None:
            if model.graph.node[branch].op_type == 'If':
                _select_branch(model, branch)
            elif model.graph.node[branch].op_type in recurrent:
                if version < 10:
                    model = _upgrade_legacy(model, 10)
                    version = model.opset_import[0].version
                    continue  # Conversion can insert nodes before the cell.
                from recurrent import lower_recurrent
                lower_recurrent(model, branch)
            else:
                _unroll(model, branch)
            continue
        if op == 'LogCumSumExp':
            _guard_logcumsumexp(model.graph)
            model = onnx.shape_inference.infer_shapes(model, check_type=True, strict_mode=True)
        # The ONNX inliner operates on an operator type across the entire
        # graph. Shield private lookups if the same op is used on a float path.
        protected = [n for n in model.graph.node if byte and n.output[0] in byte and n.op_type == op]
        for n in protected:
            n.domain = 'sunstone.byte'
        # The schema inliner consults value_info but misses initializers
        # when resolving the input types of context-dependent functions.
        known = {v.name for v in (*model.graph.input, *model.graph.value_info, *model.graph.output)}
        needed = {x for n in model.graph.node if n.op_type == op for x in n.input}
        for t in model.graph.initializer:
            if t.name in needed and t.name not in known:
                model.graph.value_info.append(onnx.helper.make_tensor_value_info(t.name, t.data_type, t.dims))
        try:
            model = inliner.inline_selected_functions(model, [('', op)], inline_schema_functions=True)
        except (RuntimeError, TypeError) as exc:
            raise ValueError('ONNX could not expand functions at the imported opset') from exc
        if protected:
            for n in model.graph.node:
                if n.domain == 'sunstone.byte':
                    n.ClearField('domain')
        # A schema may lack a compatible function body at this opset.
        if any(n.op_type == op and (not byte or n.output[0] not in byte) for n in model.graph.node):
            functions.remove(op)
    from numeric import CODES, SMALL, wide_cast
    # Only conversions involving non-native formats need bitwise arithmetic.
    # An earlier opset may declare the source type but lack BitCast.
    kinds = {v.type.tensor_type.elem_type for v in (*model.graph.input, *model.graph.output, *model.graph.value_info)}
    kinds.update(t.data_type for t in model.graph.initializer)
    kinds.update(a.t.data_type for n in model.graph.node if n.op_type == 'Constant'
                 for a in n.attribute if a.name == 'value')
    kinds.update(a.i for n in model.graph.node for a in n.attribute if a.name in ('to', 'output_dtype'))
    wide = False
    casts = [(n.input[0], a.i) for n in model.graph.node if n.op_type == 'Cast' and n.input
             for a in n.attribute if a.name == 'to']
    if casts:
        types = {v.name: v.type.tensor_type.elem_type for v in (*model.graph.input, *model.graph.value_info)}
        types.update((v.name, v.data_type) for v in model.graph.initializer)
        if any(x not in types for x, _ in casts):
            inferred = onnx.shape_inference.infer_shapes(model, check_type=True, strict_mode=True)
            types.update((v.name, v.type.tensor_type.elem_type) for v in inferred.graph.value_info)
        wide = any(wide_cast(types.get(x), dst) for x, dst in casts)
    conversions = wide or bool(kinds & (CODES | {onnx.TensorProto.DOUBLE}))
    if conversions and version < 26 and (wide or kinds & (SMALL | {onnx.TensorProto.DOUBLE})):
        onnx.checker.check_model(model)
        try:
            model = onnx.version_converter.convert_version(model, 26)
        except RuntimeError as exc:
            raise ValueError('cannot promote this graph to the BitCast opset') from exc
    if any(n.op_type == 'Shrink' and (not byte or n.output[0] not in byte) for n in model.graph.node):
        onnx.checker.check_model(model)
        model = onnx.shape_inference.infer_shapes(model, check_type=True, strict_mode=True)
        model.ir_version = max(model.ir_version, 4)
        _lower_shrink(model.graph, model.opset_import[0].version, byte or ())
    if any(n.op_type == 'TfIdfVectorizer' and not n.domain for n in model.graph.node):
        onnx.checker.check_model(model)
        model = onnx.shape_inference.infer_shapes(model, check_type=True, strict_mode=True)
        g = _fold_shapes(model, _canonical_graph(model.graph, keep_outputs=True))
        if g is not model.graph:
            model.graph.CopyFrom(g)
        model.ir_version = max(model.ir_version, 4)
        _lower_tfidf(model.graph, model.opset_import[0].version)
    if conversions or any(n.op_type in lower for n in model.graph.node):
        if model.opset_import[0].version < 9:
            model = _upgrade_legacy(model, 10)
        onnx.checker.check_model(model)
        model = onnx.shape_inference.infer_shapes(model, check_type=True, strict_mode=True)
        # Integer TopK, used for exact extrema, first appeared in opset 11.
        if model.opset_import[0].version < 11:
            wide = {v.name for v in (*model.graph.input, *model.graph.value_info)
                    if v.type.tensor_type.elem_type in (onnx.TensorProto.INT32, onnx.TensorProto.INT64,
                                                        onnx.TensorProto.UINT32, onnx.TensorProto.UINT64)}
            if any(n.op_type in ('ArgMax', 'ArgMin', 'ReduceMax', 'ReduceMin') and n.input[0] in wide
                   for n in model.graph.node):
                model = _upgrade_legacy(model, 11)
                model = onnx.shape_inference.infer_shapes(model, check_type=True, strict_mode=True)
        g = _fold_shapes(model, _canonical_graph(model.graph, keep_outputs=True))
        if g is not model.graph:
            model.graph.CopyFrom(g)
        return lower_math(model, scale_casts, byte or (), private_ops, counts)
    return model


def checked_graph(model, infer=False, private_ops=None):
    import onnx

    graph = model.graph
    if (model.functions or model.training_info or graph.sparse_initializer
            or (graph.quantization_annotation and not infer)
            or len(model.opset_import) != 1 or model.opset_import[0].domain or any(n.domain for n in graph.node)
            or not 1 <= model.opset_import[0].version <= onnx.defs.onnx_opset_version()):
        raise ValueError('expected a static graph in a known default ONNX opset')
    if not graph.output or (not infer and not graph.input):
        raise ValueError('expected outputs and, for a single operator, a runtime input')
    if any(not n.domain and n.op_type in _CONTAINER_OPS for n in graph.node):
        model = normalize_containers(model)
        graph = model.graph
    # Validate names and inferred types before eliminating aliases or rewriting constants.
    onnx.checker.check_model(model, full_check=not infer)
    if infer:
        graph = onnx.shape_inference.infer_shapes(model, check_type=True, strict_mode=True).graph
    graph = _fold_shapes(model, _canonical_graph(graph))
    if private_ops:
        # Borrow shape-preserving schemas until ONNX has inferred all types.
        for node in graph.node:
            if node.output[0] in private_ops:
                schema, op = private_ops[node.output[0]]
                if node.op_type != schema:
                    raise ValueError(f'lost {op} during shape inference')
                node.op_type = op
    return graph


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
    from conv_onnx import q31_rounding, scalar_affine

    a, b, binary, out = graph.node
    # The Add descriptor centers its two ports differently.
    # Keep each affine with its declared input even if the DQs are reversed.
    if len(graph.input) == 2 and a.input and a.input[0] != graph.input[0].name:
        a, b = b, a
    params = {t.name: t for t in graph.initializer}
    dims = shapes[0]
    channel = (len(dims) == 4 and dims[0] == 1 and binary.op_type == 'Mul'
               and shapes[1] == (*dims[:2], 1, 1) and shapes[1] != dims)
    if (len(graph.input) != 2 or len(graph.output) != 1 or dims != shapes[-1]
            or (not channel and shapes[1] != shapes[0])
            or any(n.attribute for n in graph.node)
            or any(p.key == 'sunstone.rounding' and p.value == 'shifted' for p in out.metadata_props)
            or any(len(n.input) != 3 for n in (a, b, out))
            or [a.input[0], b.input[0]] != [t.name for t in graph.input]
            or set(binary.input) != {a.output[0], b.output[0]}
            or out.input[0] != binary.output[0] or out.output[0] != graph.output[0].name
            or {name for node in (a, b, out) for name in node.input[1:]} != params.keys()):
        raise ValueError('expected compatible byte images, private dequantizations, Add or Mul and quantization')
    kind = binary.op_type.lower() + ('-i8' if dtype == TensorProto.INT8 else '-u8')
    if q31_rounding(binary, dtype):
        kind += '-q31'
    args = ['compile', kind]
    if len(dims) == 4 and dims[0] == 1:
        args.extend(map(str, dims[:0:-1]))
    else:
        args.extend(('shape', *map(str, dims)))
    for node in (a, b, out):
        s, z = scalar_affine(*(params[name] for name in node.input[1:]), dtype=dtype)
        args.extend((format(s, '.9g'), str(z)))
    if channel:
        args.append('channel')
    return args, b''


CONCAT_INPUTS = 8  # One native command, NPU_CONCAT_INPUTS in npucc.h.


def concat_args(graph, version, formats, affine=(1, 0), *, wire=None):
    from onnx import TensorProto, helper, numpy_helper

    node = graph.node[0]
    params = {t.name: t for t in graph.initializer if t.name in node.input}
    live = [x for x in node.input if x not in params]
    if (not live or len(node.input) > CONCAT_INPUTS or len(graph.output) != 1
            or live != [v.name for v in graph.input] or node.output[0] != graph.output[0].name):
        raise ValueError('expected one to eight Concat inputs in order and one output, use --sequence for wider joins')
    sources = {v.name: v.type.tensor_type for v in graph.input}
    sources.update({x: helper.make_tensor_type_proto(t.data_type, t.dims).tensor_type for x, t in params.items()})
    ports = [sources[x] for x in node.input] + [graph.output[0].type.tensor_type]
    dtype = ports[0].elem_type
    if any(v.elem_type != dtype for v in ports):
        raise ValueError('Concat must preserve the tensor type')
    if wire is not None:
        cmd = ['concat-axis'] if wire == 'f16' else ['concat', wire]
    elif dtype in (TensorProto.INT8, TensorProto.UINT8) and formats is None:
        # Raw integer tensors have no implicit rescaling.
        scale, zero = affine
        wire = 'i8' if dtype == TensorProto.INT8 else 'u8'
        cmd = ['concat-' + wire, format(scale, '.9g'), str(zero)]
    else:
        parts = (formats or '').split(',')
        fmt = parts[0]
        if (dtype != TensorProto.FLOAT or parts != [fmt] * (len(live) + 1)
                or (fmt != 'f16' and (not fmt.startswith('q') or not -2**31 <= int(fmt[1:]) < 2**31))):
            raise ValueError('expected the same f16 or qN format on every float Concat port')
        wire = fmt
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
    data = None
    if params:
        if wire.startswith('q'):
            raise ValueError('fixed-point Concat requires runtime inputs')
        mask = 0
        chunks = []
        for i, x in enumerate(node.input):
            if x in params:
                mask |= 1 << i
                v = numpy_helper.to_array(params[x])
                if dtype == TensorProto.FLOAT and wire == 'f16':
                    v = v.astype('<f2')
                chunks.append(v.tobytes())
        data = b''.join(chunks)
        cmd = ['concat-data', wire, format(affine[0], '.9g'), str(affine[1]), str(mask), str(len(data))]
    return ['compile', *cmd, str(axis), str(rank),
            *(str(d) for shape in shapes[:-1] for d in shape)], data


def compile_args(model, formats, affine=None, calibration=None, weight_scales=None, *, positions=None, packed=False):
    import onnx

    model = inline_functions(model)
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
           or (not (remap or quantized or ops == ('Concat',)) and t.data_type != dtype) for t in graph.initializer):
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
        expected = (formats if formats in FORMATS[ops] else FORMATS[ops][0]).split(',')
        fixed = [q for q, fmt in zip(parts, expected) if fmt != 'f16']
        if (len(parts) != len(expected) or graph.initializer or len(graph.input) != len(ops) + 1
                or any(q != 'f16' for q, fmt in zip(parts, expected) if fmt == 'f16')
                or any(not q.startswith('q') or not -2**31 <= int(q[1:]) < 2**31 for q in fixed)):
            raise ValueError(f"{'-'.join(ops)} requires --formats {' or '.join(FORMATS[ops])}")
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
        if binary or qbinary or ops == ('Gather',):
            valid_rank = 1 <= len(dims) <= 6
        if tensor.elem_type != element or not valid_rank or min(dims) <= 0:
            expected = ('rank 2 to 6' if product else 'rank 1 to 6' if binary or qbinary or ops == ('Gather',)
                        else f'rank {rank}')
            kind = onnx.TensorProto.DataType.Name(element).lower() if quantized else 'float32'
            raise ValueError(f'expected a static {expected} {kind} tensor for {value.name!r}')
        return dims

    shapes = [shape(v) for v in (*graph.input, *graph.output)]
    if qbinary:
        return quantized_binary(graph, shapes, element)
    if conv:
        from conv_onnx import convolution
        return convolution(graph, shapes, affine, shape, chain=chain, calibration=calibration, packed=packed)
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
        return args + (parts if ops == ('Mul',) else parts[-1:]), None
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
                             'inputs followed by every remaining node output after constant folding, '
                             'use --calibrate with .npy samples or .npz arrays by input name, or omit flags for a quantized model. '
                             'Quote f16>qN or qN>f16 in --formats to convert a value for all consumers.')
    parser.add_argument('--bind', type=Path, metavar='FILE.npz',
                        help='specialize named ONNX inputs to these arrays at compile time')
    parser.add_argument('--shape', action='append', default=[], metavar='NAME=DIM,...',
                        help='fix the shape of a live input without binding its values. Repeat for more inputs.')
    parser.add_argument('--fuse', action='store_true',
                        help='Fuse private pointwise arithmetic pairs or calibrated and prequantized image chains.')
    parser.add_argument('--compiler', help='use this npucc instead of building from source')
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
        shapes = {}
        for item in args.shape:
            name, sep, dims = item.rpartition('=')
            if not sep or not name or name in shapes:
                parser.error('expected --shape NAME=DIM,... once per input')
            shapes[name] = tuple(int(n) for n in dims.split(','))
        if args.bind:
            import numpy as np
            if args.bind.suffix != '.npz':
                parser.error('--bind needs a named .npz archive')
            with np.load(args.bind, allow_pickle=False) as params:
                model = bind_inputs(model, params, shapes=shapes)
        elif shapes:
            model = bind_inputs(model, {}, shapes=shapes)
        if args.sequence is not None:
            if args.affine or args.weight_scales:
                parser.error('--sequence takes --formats or --calibrate without --weight-scales')
            from sequence import compile_sequence
            compile_sequence(model, args.formats, native_compiler(args.compiler), args.sequence, args.calibrate, fuse=args.fuse)
            return 0
        command, data = compile_args(model, args.formats, args.affine, args.calibrate, args.weight_scales)
        return subprocess.run([native_compiler(args.compiler), *command], input=data).returncode
    except (OSError, ValueError, subprocess.CalledProcessError, FloatingPointError, DecodeError, onnx.checker.ValidationError, onnx.shape_inference.InferenceError) as error:
        parser.error(str(error))


if __name__ == '__main__':
    raise SystemExit(main())
