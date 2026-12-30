"""Map static typed tensors to NPU commands without changing their storage silently."""
import math
from collections import Counter

from onnx import TensorProto as T, helper, numpy_helper


# A scalar is one element on a device port. Keep its logical rank for axis operations.
def shape(value):
    t = value.type.tensor_type
    dims = tuple(d.dim_value for d in t.shape.dim)
    if not t.HasField('shape') or any(d <= 0 for d in dims):
        raise ValueError(f'expected fixed nonempty extents for {value.name!r}')
    return dims


TYPES = {
    T.FLOAT: 'f32', T.FLOAT16: 'f16', T.DOUBLE: 'f64', T.BFLOAT16: 'bf16', T.BOOL: 'bool',
    T.INT8: 'i8', T.INT16: 'i16', T.INT32: 'i32', T.INT64: 'i64',
    T.UINT8: 'u8', T.UINT16: 'u16', T.UINT32: 'u32', T.UINT64: 'u64',
}


# Device wire codes follow nbg_format_bits, independently of ONNX enum values.
WIRE = ('f32', 'f16', 'u8', 'i8', 'u16', 'i16', 'char', 'bf16', 'i32', 'u32',
        'i64', 'u64', 'f64', None, None, None, 'bool')


def storage(value, fmt=None):
    src = value.type.tensor_type.elem_type
    if src not in TYPES:
        raise ValueError(f'unsupported device type for {value.name!r}')
    if fmt is not None and src != T.FLOAT and fmt != TYPES[src]:
        raise ValueError(f'expected {TYPES[src]} for {value.name!r}')
    return fmt or TYPES[src]


def permute(src, dst, order, fmt, affine=None):
    """Each NT pass rotates adjacent groups of axes, fixing a prefix of the order."""
    if sorted(order) != list(range(len(src))):
        raise ValueError('expected one entry per transpose axis')
    if math.prod(src) != math.prod(dst) or max(len(src), len(dst)) > 6:
        raise ValueError('expected a packed tensor and a compatible output of rank at most six')
    if affine is not None:
        op = ['compile', 'transpose-' + fmt, format(affine[0], '.9g'), str(affine[1])]
    else:
        op = ['compile', 'transpose', fmt]
    width = 1 if fmt == 'bool' else int(fmt[2:] if fmt == 'bf16' else fmt[1:]) // 8
    axes = [i for i, n in enumerate(src) if n != 1]
    order = [i for i in order if src[i] != 1]

    def extent(group):
        return math.prod(src[i] for i in group)

    commands = []
    before = src or (1,)
    dst = dst or (1,)
    for i, axis in enumerate(order):
        if axes[i] == axis:
            continue
        # Move the longest consecutive run here. A large suffix can
        # travel with the columns instead of exceeding the cell pitch.
        start = axes.index(axis)
        end = start + 1
        while end < len(axes) and axes[end] == order[i + end - start]:
            end += 1
        if extent(axes[end:]) * width > 65535:
            end = len(axes)
        planes, cols, cell = extent(axes[:i]), extent(axes[start:end]), extent(axes[end:])
        axes[i:end] = axes[start:end] + axes[i:start]
        after = dst if axes == order else tuple(src[j] for j in axes)
        cmd = [*op, str(cols), str(len(before)), *map(str, before + after)]
        if planes != 1 or cell != 1:
            cmd.extend(['blocks', str(planes), str(cell)])
        commands.append(cmd)
        before = after
    return commands or [[*op, '1', str(len(before)), *map(str, before + dst)]]


def transform(graph, ranges, fmt):
    if len(graph.input) != 1:
        raise ValueError('expected a single runtime tensor and static shape')
    x, y = graph.input[0], graph.output[0]
    src, dst = shape(x), shape(y)
    if x.type.tensor_type.elem_type != y.type.tensor_type.elem_type:
        raise ValueError('a layout operation cannot change the element type')
    if fmt.startswith('q'):
        raise ValueError('fixed-point reordering requires compatible precision')
    first = graph.node[0]
    order = tuple(range(len(src)))
    if first.op_type == 'Transpose':
        order = next((tuple(a.ints) for a in first.attribute if a.name == 'perm'), order[::-1])
    affine = ranges.get(y.name, (1, 0)) if fmt in ('u8', 'i8') else None
    return permute(src, dst, order, fmt, affine)


def slices(graph, constants, values):
    """Split has one read per result. Keep all axes until transfer planning."""
    if not any(n.op_type in ('Split', 'Slice') for n in graph.node):
        return
    nodes = []
    for n in graph.node:
        if n.op_type not in ('Split', 'Slice'):
            nodes.append(n)
            continue
        x = n.input[0]
        if x not in values or x in constants:
            raise ValueError('expected a runtime tensor to slice')
        src = shape(values[x])
        rank = len(src)
        attrs = {a.name: helper.get_attribute_value(a) for a in n.attribute}
        keys = ('split',) if n.op_type == 'Split' else ('starts', 'ends', 'axes', 'steps')
        for key, name in zip(keys, n.input[1:]):
            if name:
                if name not in constants or len(constants[name].dims) != 1:
                    raise ValueError('expected constant slice vectors')
                attrs[key] = numpy_helper.to_array(constants[name]).tolist()
        if n.op_type == 'Split':
            axis = attrs.get('axis', 0)
            if not -rank <= axis < rank:
                raise ValueError('split axis outside input rank')
            axis %= rank
            sizes = [shape(values[y])[axis] for y in n.output]
            if sum(sizes) != src[axis] or attrs.get('split', sizes) != sizes:
                raise ValueError('split outputs must partition the input axis')
            start = [0] * rank
            for y, size in zip(n.output, sizes):
                if shape(values[y]) != src[:axis] + (size,) + src[axis+1:]:
                    raise ValueError('split changed a non-split axis')
                nodes.append(helper.make_node('Slice', [x], [y], starts=start, steps=[1]*rank))
                start[axis] += size
            continue

        starts, ends = attrs['starts'], attrs['ends']
        axes = attrs.get('axes', range(len(starts)))
        steps = attrs.get('steps', [1] * len(starts))
        if (not len(starts) == len(ends) == len(axes) == len(steps)
                or any(not -rank <= a < rank for a in axes)
                or len({a % rank for a in axes}) != len(axes) or any(s <= 0 for s in steps)):
            raise ValueError('expected a positive-stride slice on distinct axes')
        indices = [range(d) for d in src]
        for a, lo, hi, step in zip(axes, starts, ends, steps):
            indices[a] = indices[a][lo:hi:step]
        if shape(values[n.output[0]]) != tuple(map(len, indices)):
            raise ValueError('slice extents disagree with the output')
        nodes.append(helper.make_node('Slice', [x], n.output, starts=[r.start for r in indices],
                                      steps=[r.step if len(r) > 1 else 1 for r in indices]))
    del graph.node[:]
    graph.node.extend(nodes)


def slice_commands(graph, ranges, fmt):
    src = list(shape(graph.input[0]))
    y = graph.output[0]
    dst = shape(y)
    attrs = {a.name: a.ints for a in graph.node[0].attribute}
    start, step = attrs['starts'], attrs['steps']
    commands = []
    byte = fmt in ('i8', 'u8')
    scale, zero = ranges.get(y.name, (1, 0))
    q = [format(scale, '.9g'), str(zero)]
    # The byte image sampler can crop both spatial axes with one transfer.
    if byte and len(src) == 4 and src[0] == 1 and step[1] == 1:
        _, c, h, w = src
        _, count, oh, ow = dst
        if count != c or (h, w) == (oh, ow):
            commands.append(['compile', 'slice-'+fmt, *map(str, (w, h, c, start[1], count)), *q])
        if (h, w) != (oh, ow):
            args = w, h, count, ow, oh, 1, 1, step[3], step[2], -start[3], -start[2]
            commands.append(['compile', 'windows-'+fmt, *map(str, args), *q, str(zero)])
        return commands
    # Shrink the largest fraction first, minimizing intermediate transfers.
    axes = [i for i, d in enumerate(dst) if d != src[i]]
    for i in sorted(axes or [0], key=lambda i: dst[i] / src[i]):
        cmd = ['compile', 'slice', fmt, *map(str, (i, start[i], dst[i], step[i], *src))]
        if byte:
            cmd.extend(['affine', *q])
        commands.append(cmd)
        src[i] = dst[i]
    return commands


_VIEWS = {'Identity', 'Transpose', 'Reshape', 'Flatten', 'Squeeze', 'Unsqueeze'}


def typed(graph, ranges, formats, conversions, operands, version):
    """Lower a typed operation to a chain of single-input moves and one final command."""
    n = graph.node[0]
    if (len(graph.node) == 1 and n.op_type in ('Add', 'Sub')
            and len(graph.input) == 2 and graph.input[0].type.tensor_type.elem_type == T.FLOAT16
            and version >= 7 and not n.attribute):
        a, b = [shape(t) or (1,) for t in graph.input]
        return [['compile', n.op_type.lower(), *map(str, a), 'x', *map(str, b), 'f16']], None
    if not graph.input or (n.op_type not in _VIEWS and n.op_type not in REDUCTIONS
                           and n.op_type not in ('Gather', 'Slice', 'Expand', 'Cast', 'Concat')):
        return
    x, y = graph.input[0], graph.output[0]

    def kind(v):
        return storage(v, formats[v.name] if formats else None)

    fmt = conversions.get(x.name) or kind(x)
    out = kind(y)
    if fmt.startswith('q') or fmt not in TYPES.values():
        return
    if len(graph.node) == 1 and n.op_type == 'Cast':
        if len(graph.input) != 1 or shape(x) != shape(y):
            raise ValueError('Cast must preserve tensor extents')
        if fmt == out:
            return permute(shape(x), shape(y), range(len(shape(x))), fmt), None
        if {fmt, out} <= {'f16', 'f32', 'i32', 'bool'}:
            return [['compile', 'cast', fmt, out, *map(str, shape(x) or (1,))]], None
        return
    if fmt != out:
        return
    if all(node.op_type in _VIEWS for node in graph.node):
        return transform(graph, ranges, fmt), None
    if len(graph.node) != 1:
        return
    if n.op_type == 'Slice':
        return slice_commands(graph, ranges, fmt), None
    if n.op_type == 'Expand':
        if len(graph.input) != 1 or n.input[0] != x.name or y.name in ranges or x.name in ranges:
            raise ValueError('expected an unquantized broadcast with a constant shape')
        src, dst = shape(x) or (1,), shape(y) or (1,)
        return [['compile', 'expand', fmt, str(len(src)), *map(str, src+dst)]], None
    if n.op_type == 'Concat' and fmt not in ('i8', 'u8'):
        from import_onnx import concat_args
        if formats and any(conversions.get(a, formats[a]) != fmt for a in operands):
            raise ValueError('Concat inputs require the same storage')
        cmd, _ = concat_args(graph, version, None, wire=fmt)
        return [cmd], None
    if n.op_type in REDUCTIONS and fmt in ('f16', 'f32'):
        return reduction(graph, fmt), None
    if n.op_type == 'Gather' and fmt in ('f16', 'f32', 'i32') and n.input[0] == x.name:
        if len(graph.input) == 2:
            return [gather(graph, fmt)], None
        from import_onnx import reindex
        attrs = {a.name: helper.get_attribute_value(a) for a in n.attribute}
        cmd, data = reindex(graph, (shape(x), shape(y)), attrs)
        cmd.insert(2, fmt)
        return [cmd], data


def gather(graph, fmt):
    node = graph.node[0]
    x, indices = graph.input
    src, idx = shape(x), shape(indices)
    axis = next((a.i for a in node.attribute if a.name == 'axis'), 0)
    kind = storage(indices)
    if not -len(src) <= axis < len(src) or kind not in ('i32', 'i64'):
        raise ValueError('expected INT32 or INT64 Gather indices and a valid axis')
    axis %= len(src)
    if shape(graph.output[0]) != src[:axis] + idx + src[axis+1:]:
        raise ValueError('expected Gather to replace the selected axis with the index shape')
    return ['compile', 'gather-' + kind, fmt, str(axis), str(len(src)), *map(str, src + idx)]


REDUCTIONS = {'ReduceSum': 'sum', 'ReduceMean': 'mean', 'ReduceMax': 'max', 'ReduceMin': 'min'}


def reduction(graph, fmt):
    """Bring the reduced axes to the end in input order. Store once at the final rank."""
    n = graph.node[0]
    if len(graph.input) != 1:
        raise ValueError('expected static reduction axes')
    dims = shape(graph.input[0])
    dst = shape(graph.output[0])
    attrs = {a.name: helper.get_attribute_value(a) for a in n.attribute}
    axes = attrs.get('axes', ())
    if len(n.input) == 2 and n.input[1]:
        arg = next(t for t in graph.initializer if t.name == n.input[1])
        if len(arg.dims) != 1 or arg.data_type != T.INT64:
            raise ValueError('expected an INT64 vector of reduction axes')
        axes = numpy_helper.to_array(arg).tolist()
    rank = len(dims)
    if not axes and not attrs.get('noop_with_empty_axes'):
        axes = range(rank)
    if any(not -rank <= a < rank for a in axes):
        raise ValueError('reduction axis outside the input rank')
    reduced = {a % rank for a in axes}
    if len(reduced) != len(axes):
        raise ValueError('reduction axes must be distinct')
    keep = attrs.get('keepdims', 1)
    if dst != tuple(1 if i in reduced else d for i, d in enumerate(dims) if keep or i not in reduced):
        raise ValueError('reduction result has the wrong shape')
    if not reduced:
        return permute(dims, dst, range(rank), fmt)
    order = sorted(range(rank), key=reduced.__contains__)
    packed = tuple(dims[i] for i in order)
    commands = [] if order == list(range(rank)) else permute(dims, packed, order, fmt)
    commands.append(['compile', 'reduce' if fmt == 'f16' else 'reduce-f32', REDUCTIONS[n.op_type], *map(str, packed or (1,)),
                     'to', *map(str, dst or (1,))])
    return commands


# Half Add and Sub use the stream processor. Substituting the packed
# shader can change signed zeros and overflow.
_HALF = {'Mul', 'Max', 'Min', 'Floor', 'Neg', 'Abs', 'Relu'}
_COMPARE = {'Greater': 'gt', 'Less': 'lt', 'GreaterOrEqual': 'ge', 'LessOrEqual': 'le', 'Equal': 'eq'}
_BINARY = {'Add', 'Sub', 'Mul', 'Div', 'Min', 'Max'} | _COMPARE.keys()
_FULL = _HALF | _BINARY | {'Ceil', 'Sign', 'Where', 'Sqrt', 'Reciprocal', 'Exp', 'Log'}


def _coefficients(params, constants, dims, fmt):
    """Keep scalars and repeated trailing blocks compact. Only materialize
    irregular broadcasts when the shader cannot index them directly."""
    import numpy as np

    dtype = '<f4' if fmt == 'f32' else '<f2'
    total = math.prod(dims)
    row = None
    sizes, data = [], []
    for x in params:
        v = numpy_helper.to_array(constants[x]).astype(dtype, copy=False)
        if not np.isfinite(v).all():
            raise ValueError(f'nonfinite constant in expression input {x!r}')
        tail = v.shape
        # A row repeats iff the non-leading-singleton suffix is contiguous.
        while tail and tail[0] == 1:
            tail = tail[1:]
        if v.size not in (1, total):
            if (tail == dims[-len(tail):] and row in (None, v.size)
                    and max(v.size, total // v.size) <= 65535):
                row = v.size
            else:
                if total > (2**32-1) // v.itemsize:
                    raise ValueError('broadcast constant exceeds the addressable tensor size')
                v = np.broadcast_to(v, dims)
        sizes.append(str(v.size))
        data.append(v.tobytes())
    return ['const', *sizes], b''.join(data)


def _expression(groups, start, values, constants, formats, conversions, uses, version, fuse):
    """Form a closed, same-result-shape expression. Read external scalars,
    rows and tensors by their own shapes. Never hide an observable result."""
    from numpy import broadcast_shapes

    def output(x):
        return storage(values[x], formats.get(x) if formats else None)

    def read(x):
        return conversions.get(x) or output(x)

    first = groups[start]
    if len(first) != 1 or first[0].op_type not in _FULL or version < 7:
        return
    first = first[0]
    x = next((x for x in first.input[1 if first.op_type == 'Where' else 0:] if x in values), None)
    if x is None and first.op_type != 'Where':
        return
    fmt = read(x) if x is not None else output(first.output[0])
    if fmt not in ('f16', 'f32'):
        return
    dims = shape(values[first.output[0]])
    if len(dims) > 6:
        return
    external, remaining, ops = {}, {}, []
    choice = None
    for pos in range(start, len(groups)):
        group = groups[pos]
        if len(group) != 1:
            break
        n = group[0]
        op = n.op_type
        y = n.output[0]
        if (op not in (_HALF if fmt == 'f16' else _FULL) or n.attribute
                or len(n.input) != (3 if op == 'Where' else 2 if op in _BINARY else 1)
                or shape(values[y]) != dims or output(y) != ('bool' if op in _COMPARE else fmt)
                or any(a not in values and a not in constants for a in n.input)
                or any(read(a) != ('bool' if op == 'Where' and i == 0 else fmt)
                       for i, a in enumerate(n.input) if a in values)):
            break
        shapes = [tuple(constants[a].dims) if a in constants else shape(values[a]) for a in n.input]
        if broadcast_shapes(*shapes) != dims:
            raise ValueError(f'{op} arguments disagree with the broadcast result')
        for a in n.input:
            if a in remaining:
                remaining[a] -= 1
                if not remaining[a]:
                    del remaining[a]
            else:
                external[a] = None
        if len(external) > 8 or len(external) + len(ops) >= 256:
            break
        ops.append((_COMPARE.get(op, op.lower()), tuple(n.input), y))
        if not remaining:
            choice = len(ops), list(external), op in _COMPARE
            if not fuse:
                break
        if y in conversions or not uses[y]:
            break
        remaining[y] = uses[y]
    if choice is None:
        return
    count, args, mask = choice
    params = [x for x in args if x in constants]
    args = [x for x in args if x not in constants]
    if not args:
        return
    # A fused shader loads all external operands up front.
    index = {x: str(i) for i, x in enumerate(args + params)}
    codes = []
    last = Counter(x for _, xs, _ in ops[:count] for x in xs)
    live = len(index)
    for op, xs, y in ops[:count]:
        codes.append(op)
        for x in xs:
            codes.append(index[x])
            last[x] -= 1
            live -= not last[x]
        live += 1
        if live > 10:
            return _expression([groups[start]], 0, values, constants, formats, conversions, uses, version, False)
        index[y] = str(len(index))
    prefix, data = _coefficients(params, constants, dims, fmt) if params else ([], None)
    kernel = 'expression' if fmt == 'f16' else 'expression-f32-bool' if mask else 'expression-f32'
    physical = dims or (1,)
    cmd = ['compile', kernel, str(len(args)), str(len(physical)), *map(str, physical), *prefix, *codes]
    return count, args, y, (cmd, data), fmt, physical


def regions(stages, values, constants, formats, conversions, uses, version, fuse):
    """Preserve specialized lowering whenever it already owns a group."""
    groups = list(stages)
    i = 0
    while i < len(groups):
        expr = _expression(groups, i, values, constants, formats, conversions, uses, version, fuse)
        if expr is None:
            yield groups[i], None
            i += 1
        else:
            yield None, expr[1:]
            i += expr[0]

# ONNX function bodies with a dynamic axis loop or a numerically fragile
# intermediate can use a simpler definition when the rank is already known.
_COMPOSITES = {'LayerNormalization', 'RMSNormalization', 'LogSoftmax', 'ReduceLogSumExp',
               'Sigmoid', 'Softplus', 'Log1p', 'Swish', 'Sum', 'Mean', 'Min', 'Max'}


def lower_math(model):
    """Use ordinary ONNX nodes so these formulas share broadcasting, fusion and reductions."""
    from onnx import shape_inference

    version = model.opset_import[0].version
    if version < 9 or not any(n.op_type in _COMPOSITES for n in model.graph.node):
        return model
    from onnx import checker
    checker.check_model(model)
    model = shape_inference.infer_shapes(model, check_type=True, strict_mode=True)
    g = model.graph
    values = {v.name: v.type.tensor_type for v in (*g.input, *g.value_info, *g.output)}
    taken = set(values) | {v.name for v in g.initializer} | {x for n in g.node for x in n.output}
    result, literals = [], {}

    def fresh():
        k = len(taken)
        while (name := f'_v{k}') in taken:
            k += 1
        taken.add(name)
        return name

    def lit(v):
        if v not in literals:
            literals[v] = fresh()
            g.initializer.append(helper.make_tensor(literals[v], T.FLOAT, [], [v]))
        return literals[v]

    def emit(op, *args, dst=None, **attrs):
        dst = dst or fresh()
        result.append(helper.make_node(op, args, [dst], **attrs))
        return dst

    def reduce(op, x, axes, *, keep=1, dst=None):
        attrs = dict(keepdims=keep, dst=dst)
        if version < (13 if op == 'ReduceSum' else 18):
            return emit(op, x, axes=axes, **attrs)
        key = tuple(axes)
        if key not in literals:
            literals[key] = fresh()
            g.initializer.append(helper.make_tensor(literals[key], T.INT64, [len(axes)], axes))
        return emit(op, x, literals[key], **attrs)

    def log1p(x, dst=None):
        # u is the rounded 1+x. Recover the lost low part of x before
        # taking the logarithm. At u == 1 this returns x exactly.
        u = emit('Add', x, lit(1))
        correction = emit('Sub', x, emit('Sub', u, lit(1)))
        return emit('Add', emit('Log', u), emit('Div', correction, u), dst=dst)

    for n in g.node:
        op = n.op_type
        if op not in _COMPOSITES or not n.input or n.input[0] not in values:
            result.append(n)
            continue
        x, y = n.input[0], n.output[0]
        t = values[x]
        a = {a.name: helper.get_attribute_value(a) for a in n.attribute}
        if (t.elem_type != T.FLOAT or not t.HasField('shape') or a.get('stash_type', T.FLOAT) != T.FLOAT
                or (op == 'LogSoftmax' and version < 13)):
            result.append(n)
            continue
        rank = len(t.shape.dim)
        axis = a.get('axis', -1)
        if op in ('LayerNormalization', 'RMSNormalization', 'LogSoftmax'):
            if not -rank <= axis < rank:
                raise ValueError(f'invalid {op} axis')
            axis %= rank
        if op in ('LayerNormalization', 'RMSNormalization'):
            axes = list(range(axis, rank))
            if op == 'LayerNormalization':
                mean = reduce('ReduceMean', x, axes, dst=n.output[1] if len(n.output) > 1 else None)
                x = emit('Sub', x, mean)
            # Center before squaring. E[x^2] - E[x]^2 loses the variance
            # when an input has a large common offset.
            variance = reduce('ReduceMean', emit('Mul', x, x), axes)
            sigma = emit('Sqrt', emit('Add', variance, lit(a.get('epsilon', 1e-5))))
            inv = emit('Reciprocal', sigma, dst=n.output[2] if len(n.output) > 2 else None)
            bias = n.input[2] if len(n.input) > 2 else None
            scaled = emit('Mul', emit('Mul', x, inv), n.input[1], dst=None if bias else y)
            if bias:
                emit('Add', scaled, bias, dst=y)
        elif op in ('LogSoftmax', 'ReduceLogSumExp'):
            axes = [axis] if op == 'LogSoftmax' else a.get('axes')
            if len(n.input) > 1 and n.input[1]:
                param = next((v for v in g.initializer if v.name == n.input[1]), None)
                if param is None:
                    raise ValueError('expected static reduction axes')
                axes = numpy_helper.to_array(param).tolist()
            if not axes:
                if a.get('noop_with_empty_axes') or not rank:
                    emit('Identity', x, dst=y)
                    continue
                axes = list(range(rank))
            if any(not -rank <= i < rank for i in axes) or len({i % rank for i in axes}) != len(axes):
                raise ValueError(f'invalid {op} axes')
            axes = [i % rank for i in axes]
            maximum = reduce('ReduceMax', x, axes)
            shifted = emit('Sub', x, maximum)
            # Account for one leading 1 separately. Rounding the full sum
            # to binary32 before Log loses small negative log probabilities.
            top = emit('Equal', shifted, lit(0))
            rest = emit('Where', top, lit(0), emit('Exp', shifted))
            peaks = emit('Where', top, lit(1), lit(0))
            extra = emit('Sub', reduce('ReduceSum', peaks, axes), lit(1))
            norm = log1p(emit('Add', extra, reduce('ReduceSum', rest, axes)))
            if op == 'LogSoftmax':
                emit('Sub', shifted, norm, dst=y)
            elif a.get('keepdims', 1):
                emit('Add', maximum, norm, dst=y)
            else:
                arg = emit('Add', maximum, norm)
                if version >= 13:
                    emit('Squeeze', arg, literals[tuple(axes)], dst=y)
                else:
                    emit('Squeeze', arg, axes=axes, dst=y)
        elif op == 'Log1p':
            log1p(x, dst=y)
        elif op in ('Sigmoid', 'Softplus', 'Swish'):
            z = emit('Mul', x, lit(a['alpha'])) if 'alpha' in a else x
            tail = emit('Exp', emit('Neg', emit('Abs', z)))
            if op == 'Softplus':
                emit('Add', emit('Relu', x), log1p(tail), dst=y)
                continue
            num = emit('Where', emit('Less', z, lit(0)), tail, lit(1))
            p = emit('Div', num, emit('Add', tail, lit(1)), dst=y if op == 'Sigmoid' else None)
            if op == 'Swish':
                emit('Mul', x, p, dst=y)
        elif len(n.input) == 1:
            emit('Identity', x, dst=y)
        else:
            for i, v in enumerate(n.input[1:], 2):
                x = emit(op if op in ('Min', 'Max') else 'Add', x, v,
                         dst=y if i == len(n.input) and op != 'Mean' else None)
            if op == 'Mean':
                emit('Div', x, lit(len(n.input)), dst=y)
    del g.node[:]
    g.node.extend(result)
    return model
