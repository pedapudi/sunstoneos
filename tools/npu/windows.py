"""Lower FP32 windows directly or by gathering each spatial axis."""
from math import prod

from onnx import TensorProto as T, numpy_helper


def _pads(n, a, g, rank):
    def parameter(i, default):
        if len(n.input) <= i or not n.input[i]:
            return default
        t = next((t for t in g.initializer if t.name == n.input[i]), None)
        if t is None or len(t.dims) != 1 or t.data_location or t.external_data:
            raise ValueError('Pad requires constant pads and axes')
        return numpy_helper.to_array(t).tolist()

    axes = parameter(3, range(rank))
    pads = parameter(1, a.get('pads'))
    if (len(pads) != 2 * len(axes) or any(not -rank <= i < rank for i in axes)
            or len(set(i % rank for i in axes)) != len(axes)):
        raise ValueError('expected two pad lengths per distinct axis')
    begin, end = [0] * rank, [0] * rank
    for i, axis in enumerate(axes):
        begin[axis], end[axis] = pads[i], pads[i + len(axes)]
    return begin + end


def _extend(indices, mode, left, right):
    # Nonconstant padding extends the surviving interval after cropping.
    if right < left:
        raise ValueError('cannot extend an empty axis')
    if mode == b'edge':
        return [min(right, max(left, p)) for p in indices]
    if mode == b'wrap':
        return [left + (p - left) % (right - left + 1) for p in indices]
    if mode == b'reflect' and min(indices) >= 2 * left - right and max(indices) <= 2 * right - left:
        return [max(2 * left - p, min(p, 2 * right - p)) for p in indices]
    raise ValueError('unsupported Pad mode or reflection extent')


def _indices(op, a, size, count, k, stride, dilation, lo, hi):
    # Nonoverlapping, consecutive windows are already packed in memory.
    if op != 'ConvTranspose' and lo == 0 and stride == k and dilation == 1 and size == count * k:
        return None, None, None
    if count * k > 65535:
        raise ValueError('gather index count exceeds the 16-bit image height')
    if op == 'ConvTranspose':
        # A tap t contributes at output j only if j + lo - t*dilation
        # lies on the input stride grid. Keep filter taps in their original order.
        offsets = (j + lo - t * dilation for j in range(count) for t in range(k))
        indices = [p // stride if p % stride == 0 else -1 for p in offsets]
    else:
        indices = [j * stride + t * dilation - lo for j in range(count) for t in range(k)]
    mode = a.get('mode', b'constant')
    if mode != b'constant':
        return _extend(indices, mode, max(0, -lo), size + min(0, hi) - 1), None, None
    if min(indices) >= 0 and max(indices) < size:
        return indices, None, None

    valid = [0 <= p < size for p in indices]
    counts = None
    if op == 'MaxPool' or (op == 'AveragePool' and not a.get('count_include_pad')):
        counts = [sum(valid[j:j+k]) for j in range(0, len(indices), k)]
        if not min(counts):
            raise ValueError('pooling window has no input samples')
    if op == 'MaxPool':
        # Repeating a valid tap preserves even an all-negative maximum.
        for j in range(0, len(indices), k):
            sample = indices[valid.index(True, j, j+k)]
            indices[j:j+k] = [p if ok else sample for p, ok in zip(indices[j:j+k], valid[j:j+k])]
        return indices, None, None
    return [p if ok else 0 for p, ok in zip(indices, valid)], valid, counts


def spatial_command(graph, src, dst):
    """Lower a checked two-dimensional window with explicit padding."""
    n, = graph.node
    attrs = {a.name: list(a.ints) if a.ints else a.i for a in n.attribute}
    conv = n.op_type == 'Conv'
    # Quantized regions can bypass window(). Only take its normalized form.
    if (not {'pads', 'strides', 'kernel_shape'} <= attrs.keys() or 'auto_pad' in attrs
            or len(dst) != 4 or len(graph.output) != 1 or graph.input[0].name != n.input[0]
            or (conv and ('group' not in attrs or len(n.input) > 2 and len(graph.initializer) != 2))):
        return None
    data = None
    if conv:
        if graph.initializer:
            mode = 'filter-bias' if len(n.input) == 3 else 'filter'
            data = b''.join(numpy_helper.to_array(t).astype('<f4', copy=False).tobytes()
                            for t in graph.initializer)
        else:
            mode = 'conv'
    else:
        mode = 'max' if n.op_type == 'MaxPool' else 'avg-pad' if attrs.get('count_include_pad') else 'avg'
    args = (*src, *dst[1:], *attrs['kernel_shape'], *attrs['strides'], *attrs.get('dilations', [1, 1]),
            *attrs['pads'][:2], attrs.get('group', src[1]))
    return [['compile', 'spatial-f32', mode, *map(str, args)]], data


def window(n, a, values, emit, vector, lit, reduce, g, constants):
    def shape(name):
        if name not in values:
            raise ValueError(f'unknown window tensor {name!r}')
        dims = tuple(d.dim_value for d in values[name].shape.dim)
        if not dims or min(dims) <= 0 or len(dims) > 6:
            raise ValueError(f'expected static nonempty extents for {name!r}')
        return dims

    def view(x, dims, dst=None):
        return emit('Reshape', x, vector(dims), dst=dst)

    x, y = n.input[0], n.output[0]
    src, dst = shape(x), shape(y)
    transposed = n.op_type == 'ConvTranspose'
    conv = transposed or n.op_type == 'Conv'
    pad = n.op_type == 'Pad'
    maximum = n.op_type == 'MaxPool'
    if pad and len(n.input) > 2 and n.input[2]:
        fill = values[n.input[2]]
        # ONNX function bodies can encode a scalar as a one-element vector.
        if not fill.HasField('shape') or [d.dim_value for d in fill.shape.dim] not in ([], [1]):
            raise ValueError('Pad fill must be a single value')
    if any(n.output[1:]):
        raise ValueError('MaxPool indices are unsupported')
    if not pad and (len(src) < 3 or len(src) != len(dst) or src[0] != dst[0]):
        raise ValueError(f'{n.op_type} requires a batch, channels and spatial axes')
    if conv:
        weight = shape(n.input[1])
        group = a.get('group', 1)
        first, second = (src[1], dst[1]) if transposed else (dst[1], src[1])
        if (group <= 0 or weight[:2] != (first, second // group)
                or src[1] % group or dst[1] % group
                or tuple(a.get('kernel_shape', weight[2:])) != weight[2:]):
            raise ValueError('Conv filters must cover one complete group')
        kernel = weight[2:]
    else:
        kernel = (1,) * len(src) if pad else a['kernel_shape']
    rank = len(kernel)
    base = 0 if pad else 2
    strides = a.get('strides', [1] * rank)
    dilations = a.get('dilations', [1] * rank)
    pads = _pads(n, a, g, rank) if pad else a.get('pads', [0] * (2 * rank))
    auto = a.get('auto_pad', b'NOTSET')
    if (not rank or len(src) != rank + base or len(dst) != len(src)
            or len(strides) != rank or len(dilations) != rank or len(pads) != 2 * rank
            or min(*kernel, *strides, *dilations) <= 0
            or auto not in (b'NOTSET', b'VALID', b'SAME_LOWER', b'SAME_UPPER')
            or (not pad and (min(pads) < 0 or (auto != b'NOTSET' and 'pads' in a)))):
        raise ValueError(f'invalid {n.op_type} window geometry')

    if transposed:
        extra = a.get('output_padding', [0] * rank)
        if len(extra) != rank or tuple(a.get('output_shape', dst[2:])) != dst[2:]:
            raise ValueError('invalid ConvTranspose output dimensions')

    if not transposed and auto in (b'SAME_LOWER', b'SAME_UPPER'):
        for i, (k, stride, dilation) in enumerate(zip(kernel, strides, dilations)):
            count = dst[i + 2]
            missing = max(0, (count - 1) * stride + (k - 1) * dilation + 1 - src[i + 2])
            pads[i] = (missing + (auto == b'SAME_LOWER')) // 2
            pads[i + rank] = missing - pads[i]

    bias = n.input[2] if conv and len(n.input) > 2 else None
    if bias and shape(bias) != (dst[1],):
        raise ValueError('Conv needs one bias per output channel')
    if (not transposed and not pad and rank == 2 and x not in constants
            and max(*src, *dst, *kernel, *strides, *dilations, *pads) <= 65535
            and dst[0] * dst[1] <= 65535
            and all((count-1)*s + k*d < 1 << 32 for count, s, k, d in
                    zip(dst[2:], strides, kernel, dilations))):
        # A single NCHW dispatch reads the source at its true strides.
        # A live bias stays an ordinary broadcast after the convolution.
        attrs = dict(kernel_shape=kernel, strides=strides, pads=pads)
        if conv:
            attrs['group'] = group
        if a.get('ceil_mode'):
            attrs['ceil_mode'] = 1
        if a.get('count_include_pad'):
            attrs['count_include_pad'] = 1
        if 'dilations' in a:
            attrs['dilations'] = dilations
        args = list(n.input[:2]) if conv else [x]
        if bias and bias in constants and args[1] in constants:
            args.append(bias)
            bias = None
        z = emit(n.op_type, *args, dst=None if bias else y, **attrs)
        if bias:
            emit('Add', z, view(bias, [dst[1], 1, 1]), dst=y)
        return

    # Move each projected axis to the end. The padding mask and divisor
    # then repeat as short rows, independent of channels and other axes.
    dims = list(src)
    axis = base
    unit = prod(kernel) == prod(strides) == 1 and not any(pads)
    if transposed:
        unit = unit and not any(extra) and src[2:] == dst[2:]
    for i, (k, stride, dilation) in enumerate(zip(kernel, strides, dilations)):
        size, count = src[base + i], dst[base + i]
        lo, hi = pads[i], pads[i + rank]
        if transposed:
            if not 0 <= extra[i] < max(stride, dilation):
                raise ValueError('invalid ConvTranspose output padding')
            total = (size - 1) * stride + (k - 1) * dilation + 1 + extra[i] - count
            if 'output_shape' in a or auto in (b'SAME_LOWER', b'SAME_UPPER'):
                # An explicit extent can also add space on both sides.
                lo = (total + (auto != b'SAME_UPPER')) // 2
            elif total != lo + hi:
                raise ValueError('inconsistent ConvTranspose output extent')
        if unit or (pad and not lo and not hi and axis == i):
            axis += 1
            continue
        indices, valid, counts = _indices(n.op_type, a, size, count, k, stride, dilation, lo, hi)
        if indices is not None:
            x = emit('Gather', x, vector(indices), axis=axis)
        dims.pop(axis)
        if axis != len(dims):
            perm = list(range(len(src)))
            perm.append(perm.pop(axis))
            x = emit('Transpose', x, perm=perm)
        if valid is not None:
            fill = n.input[2] if pad and len(n.input) > 2 and n.input[2] else lit(a.get('value', 0))
            x = emit('Where', vector(valid, T.BOOL), x, fill)
        if not (conv or pad) and k > 1:
            # A Cartesian window factors into independent one-axis reductions.
            # Keep the original axes so the next pass consumes this output
            # directly. Only flatten when adding the tap axis exceeds rank six.
            outer = dims if len(dims) < 5 else [prod(dims)]
            x = view(x, (*outer, count, k))
            if counts is None:
                x = reduce('ReduceMax' if maximum else 'ReduceMean', x, [-1], keep=0)
            else:
                x = emit('Div', reduce('ReduceSum', x, [-1], keep=0), vector(counts, T.FLOAT))
            if outer != dims and i + 1 < rank:
                x = view(x, (*dims, count))
        dims.append(count * k if conv else count)
    if not conv:
        view(x, dst, dst=y)
        return

    # Separate output coordinates from taps while keeping rank at most five.
    positions, taps = 1, 1
    for length, k in reversed(list(zip(dst[2:], kernel))):
        if positions > 1 and k > 1:
            x = view(x, (-1, length, k, positions, taps))
            x = emit('Transpose', x, perm=[0, 1, 3, 2, 4])
        positions *= length
        taps *= k

    # Groups are matrix batches. All images and positions in a group
    # share the same filter, with input channel and tap as the inner axis.
    batch, outputs = dst[:2]
    channels = src[1] // group
    inner = channels * taps
    x = view(x, (batch, group, channels, positions, taps))
    x = emit('Transpose', x, perm=[1, 0, 3, 2, 4])
    x = view(x, (group, batch * positions, inner))
    if transposed:
        w = view(n.input[1], (group, channels, outputs // group, taps))
        w = emit('Transpose', w, perm=[0, 1, 3, 2])
        w = view(w, (group, inner, outputs // group))
    else:
        w = view(n.input[1], (group, outputs // group, inner))
        w = emit('Transpose', w, perm=[0, 2, 1])
    x = emit('MatMul', x, w)
    if group > 1:
        x = emit('Transpose', x, perm=[1, 0, 2])
    x = view(x, (batch, positions, outputs))
    if bias:
        x = emit('Add', x, bias)
    x = emit('Transpose', x, perm=[0, 2, 1])
    view(x, dst, dst=y)
