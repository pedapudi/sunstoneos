"""Lower fixed-size windows directly or by gathering each axis."""
from math import isfinite, prod

from onnx import TensorProto as T, numpy_helper


def dynamic_window(n, values, constants, emit, vector, *, version=12):
    """A fixed result extent bounds each varying axis independently."""
    x, y = n.input[0], n.output[0]
    pad = n.op_type == 'Pad'
    mode = next((a.s for a in n.attribute if a.name == 'mode'), b'constant')
    if mode not in (b'constant', b'edge', b'wrap', b'reflect'):
        raise ValueError('unsupported padding mode')

    def dims(name):
        t = values.get(name)
        if t is None or not t.HasField('shape') or any(d.dim_value <= 0 for d in t.shape.dim):
            raise ValueError(f'{n.op_type} needs known nonempty dimensions for {name!r}')
        return tuple(d.dim_value for d in t.shape.dim)

    src, dst = dims(x), dims(y)
    dtype = values[x].elem_type
    if values[y].elem_type != dtype:
        raise ValueError(f'{n.op_type} must preserve the input type')
    rank = len(src)
    axes = n.input[3] if len(n.input) > 3 else ''
    steps = n.input[4] if len(n.input) > 4 else ''
    fill = n.input[2] if pad and len(n.input) > 2 else ''
    counts = dims(axes) if axes else (rank,)
    k = counts[0] if len(counts) == 1 else 0
    if (not 1 <= k <= rank <= 6 or len(dst) != rank
            or (fill and (dims(fill) not in ((), (1,)) or values[fill].elem_type != dtype))
            or dims(n.input[1]) != (2*k if pad else k,)
            or not pad and (dims(n.input[2]) != (k,) or steps and dims(steps) != (k,)
                            or any(m > d for d, m in zip(src, dst)))):
        raise ValueError(f'invalid {n.op_type} controls or output extents')

    bridge = None
    if dtype in _PAD_NARROW:
        bridge = ('Cast', T.INT32)
    elif dtype == T.BFLOAT16 or (dtype == T.FLOAT16 and pad and mode == b'constant'):
        bridge = ('Cast', T.FLOAT)
    elif dtype == T.DOUBLE and pad and mode == b'constant':
        bridge = ('BitCast', T.UINT64)
    elif dtype not in (*_PAD_DIRECT, T.FLOAT16, T.DOUBLE):
        raise ValueError(f'unsupported {n.op_type} data type')
    work_type = bridge[1] if bridge else dtype

    def integer(v):
        return vector([v], T.INT32)

    def minimum(a, b):
        return emit('Min', a, b) if version >= 12 else emit('Where', emit('Less', a, b), a, b)

    def maximum(a, b):
        return emit('Max', a, b) if version >= 12 else emit('Where', emit('Less', a, b), b, a)

    def clip(t, lo, hi):
        return minimum(maximum(t, lo), hi)

    zero, one = integer(0), integer(1)
    # Larger magnitudes are equivalent after clipping to an axis. Retain
    # one extra negative unit for the exclusive end of a reverse slice.
    limit = max(rank, *src, *dst) + 1
    # Reflection can subtract the left crop from a translated coordinate.
    if 3 * limit >= 2**31:
        raise ValueError('translated coordinates exceed signed INT32')

    def control(name):
        dtype = values[name].elem_type
        v = clip(name, vector([-limit], dtype), vector([limit], dtype))
        return emit('Cast', v, to=T.INT32) if dtype == T.INT64 else v

    def relative(v, length):
        return emit('Where', emit('Less', v, zero), emit('Add', v, length), v)

    def at(v, i):
        return emit('Gather', v, integer(i), axis=0)

    # Invert the list of affected dimensions once. Slot zero supplies
    # defaults for axes missing from the list.
    active = range(rank)
    slots = None
    if axes and axes not in constants:
        changed = [i for i in range(rank) if src[i] != dst[i]]
        if len(changed) > k:
            raise ValueError('too few axes to produce the declared shape')
        if len(changed) == k:
            active = changed
        ids = relative(control(axes), integer(rank))
        slots = zero
        for i in range(k):
            match = emit('Equal', vector(range(rank), T.INT32), at(ids, i))
            slots = emit('Where', match, integer(i + 1), slots)
    elif axes:
        ids = numpy_helper.to_array(constants[axes]).tolist()
        active = {a % rank for a in ids}
        if len(active) != k or any(not -rank <= a < rank for a in ids):
            raise ValueError('expected distinct axes within the input rank')
        order = [0] * rank
        for i, a in enumerate(ids):
            order[a] = i + 1
        slots = vector(order, T.INT32)

    def aligned(t, default=zero):
        return emit('Gather', emit('Concat', default, t, axis=0), slots, axis=0) if slots else t

    last = vector([d - 1 for d in src], T.INT32)
    begin = control(n.input[1])
    if pad:
        before = aligned(emit('Gather', begin, vector(range(k)), axis=0))
        if mode == b'constant':
            # Test membership in the original input, even if the crop
            # removed every sample and only the fill value remains.
            low, high = vector([0] * rank, T.INT32), last
            if bridge and fill:
                if bridge[0] == 'Cast' and fill in constants and work_type == T.INT32:
                    fill = vector([int(numpy_helper.to_array(constants[fill]).item())], T.INT32)
                elif bridge[0] == 'BitCast' and fill in constants:
                    fill = vector([int(numpy_helper.to_array(constants[fill]).view('u8').item())], T.UINT64)
                else:
                    fill = emit(bridge[0], fill, to=work_type)
            else:
                fill = fill or vector([0], work_type)
        else:
            # Only the surviving interval participates in an extension.
            after = aligned(emit('Gather', begin, vector(range(k, 2*k)), axis=0))
            low = maximum(emit('Neg', before), zero)
            high = emit('Add', last, minimum(after, zero))
    else:
        sizes = vector(src, T.INT32)
        start = clip(relative(aligned(begin), sizes), zero, last)
        end = relative(aligned(control(n.input[2]), integer(limit)), sizes)
        if steps in constants and not numpy_helper.to_array(constants[steps]).all():
            raise ValueError('Slice steps must be nonzero')
        step = aligned(control(steps), one) if steps else vector([1] * rank, T.INT32)
        reverse = emit('Less', step, zero)
        low = emit('Where', reverse, emit('Add', end, one), start)
        high = emit('Where', reverse, start, emit('Sub', end, one))
        # The last sample must fit the source. Bound the multiplication
        # even for inconsistent runtime controls or an extreme INT64 step.
        stride = [(d-1) // max(1, m-1) for d, m in zip(src, dst)]
        step = clip(step, vector([-s for s in stride], T.INT32), vector(stride, T.INT32))

    if bridge:
        x = emit(bridge[0], x, to=work_type)
    words = 2 if work_type in (T.INT64, T.UINT64, T.DOUBLE) else 1
    for i, (d, m) in enumerate(zip(src, dst)):
        if i not in active:
            if d != m:
                raise ValueError('an untouched axis changed length')
            continue
        # Generate one axis on the device, without embedding a coordinate grid.
        j = emit('CumSum', emit('Expand', one, vector([m])), emit('Squeeze', zero), exclusive=1)
        left, right = at(low, i), at(high, i)
        if pad:
            p = emit('Sub', j, at(before, i))
        else:
            p = emit('Add', at(start, i), emit('Mul', j, at(step, i)))
        if mode in (b'constant', b'edge'):
            index = clip(p, left, right)
        else:
            span = emit('Sub', right, left)
            period = emit('Mul', span, integer(2)) if mode == b'reflect' else emit('Add', span, one)
            r = emit('Mod', emit('Sub', p, left), maximum(period, one))
            if mode == b'reflect':
                r = minimum(r, emit('Sub', period, r))
            index = emit('Add', left, r)
        # Plane addresses cover tall tensors. Only the row width still
        # uses the image extent field.
        if prod(src[i+1:]) * words > 65535:
            perm = list(range(rank))
            perm[-1], perm[i] = i, rank-1
            shape = dst[:i+1] + src[i+1:]
            if i != rank-1:
                x = emit('Transpose', x, perm=perm)
            grid = emit('Expand', index, vector([shape[j] for j in perm])) if rank > 1 else index
            x = emit('GatherElements', x, grid, axis=-1)
            if i != rank-1:
                x = emit('Transpose', x, perm=perm)
        else:
            x = emit('Gather', x, index, axis=i)
        if pad and mode == b'constant':
            mask = emit('Reshape', emit('Equal', p, index), vector([m] + [1] * (rank-i-1)))
            x = emit('Where', mask, x, fill)
    if bridge:
        emit(bridge[0], x, to=dtype, dst=y)


def _parameter(n, i, constants, default=None):
    if len(n.input) <= i or not n.input[i]:
        return default
    t = constants.get(n.input[i])
    if t is None or len(t.dims) != 1 or t.data_location or t.external_data:
        raise ValueError(f'{n.op_type} requires a constant vector at input {i}')
    return numpy_helper.to_array(t).tolist()


def _pads(n, a, constants, src, dst):
    rank = len(src)
    axes = _parameter(n, 3, constants, a.get('axes', range(rank)))
    pads = _parameter(n, 1, constants, a.get('pads'))
    if pads is None:
        raise ValueError(f'{n.op_type} requires constant pad parameters')
    if any(not -rank <= i < rank for i in axes) or len(set(i % rank for i in axes)) != len(axes):
        raise ValueError('expected distinct padding axes')
    if n.op_type == 'CenterCropPad':
        target = list(src)
        for i, size in zip(axes, pads, strict=True):
            target[i] = size
        if tuple(target) != dst:
            raise ValueError('inconsistent CenterCropPad output shape')
        # For odd differences the trailing side gains or loses the extra pixel.
        delta = [d - s for s, d in zip(src, dst)]
        begin = [v // 2 if v >= 0 else -(-v // 2) for v in delta]
        return begin + [v - b for v, b in zip(delta, begin)]
    if len(pads) != 2 * len(axes):
        raise ValueError('expected two pad lengths per distinct axis')
    begin, end = [0] * rank, [0] * rank
    for i, axis in enumerate(axes):
        begin[axis], end[axis] = pads[i], pads[i + len(axes)]
    if tuple(s + b + e for s, b, e in zip(src, begin, end)) != dst:
        raise ValueError('inconsistent Pad output shape')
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
    if count * k > (2**32 - 1) // 8:
        raise ValueError('INT64 gather indices exceed the addressable tensor size')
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


def tile_projections(graph, constants, values):
    """Split costly normalized FP32 projections before scheduling the graph.

    A733 ran 111M multiply-adds in 368 ms at High. Aim for about 400 ms
    per job to leave room under the 1 s watchdog. This estimates work,
    not a deadline guarantee. Preserve adjacent filter pairs when possible.
    """
    from collections import Counter
    from copy import deepcopy
    from onnx import helper
    from tensor_ops import shape

    uses = Counter(x for n in graph.node for x in n.input)
    public = {v.name for v in graph.output}
    nodes = []

    def fresh(name):
        while name in constants or name in values:
            name += '_'
        return name

    def fixed(n):
        return (n.op_type == 'Conv' and not n.metadata_props
                and all(x in constants and constants[x].data_type == T.FLOAT for x in n.input[1:]))

    i = 0
    while i < len(graph.node):
        n = graph.node[i]
        i += 1
        if not fixed(n) or n.input[0] in constants:
            nodes.append(n)
            continue
        a = {p.name: helper.get_attribute_value(p) for p in n.attribute}
        dims = shape(values[n.input[0]])
        out = shape(values[n.output[0]])
        if (len(dims) != 4 or a.get('group') != 1 or a.get('kernel_shape') != [1, 1]
                or a.get('strides') != [1, 1] or any(a['pads']) or dims[2:] != out[2:]
                or values[n.output[0]].type.tensor_type.elem_type != T.FLOAT):
            nodes.append(n)
            continue
        width = max(1, 120_000_000 // prod(dims))
        channels = out[1]
        if channels <= width:
            nodes.append(n)
            continue
        if width > 1:
            pairs = (channels + 1) // 2
            count = (pairs - 1) // (width // 2) + 1
            width = 2 * ((pairs - 1) // count + 1)
        # Independent activations and depthwise filters can use each tile
        # directly. Join before a shared value or a cross-channel operation.
        chain = [n]
        y = n.output[0]
        while y not in public and uses[y] == 1 and i < len(graph.node):
            step = graph.node[i]
            if not step.input or step.input[0] != y or step.metadata_props:
                break
            if step.op_type != 'Relu' and not (
                    fixed(step) and any(p.name == 'group' and p.i == channels for p in step.attribute)
                    and shape(values[step.output[0]])[1] == channels):
                break
            chain.append(step)
            y = step.output[0]
            i += 1

        pieces = []
        for start in range(0, channels, width):
            size = min(width, channels - start)
            src = n.input[0]
            for step in chain:
                part = deepcopy(step)
                part.input[0] = src
                for j, name in enumerate(step.input[1:], 1):
                    data = numpy_helper.to_array(constants[name])[start:start + size]
                    key = fresh(f'{name}_c{start}')
                    constants[key] = numpy_helper.from_array(data, key)
                    part.input[j] = key
                if step is not n:
                    for attr in part.attribute:
                        if attr.name == 'group':
                            attr.i = size
                src = fresh(f'{step.output[0]}_c{start}')
                part.output[0] = src
                output = list(shape(values[step.output[0]]))
                output[1] = size
                values[src] = helper.make_tensor_value_info(src, T.FLOAT, output)
                nodes.append(part)
            pieces.append(src)
        nodes.append(helper.make_node('Concat', pieces, [y], axis=1))
    if len(nodes) != len(graph.node):
        del graph.node[:]
        graph.node.extend(nodes)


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


def _geometry(a, rank):
    strides = a.get('strides', [1] * rank)
    dilations = a.get('dilations', [1] * rank)
    pads = a.get('pads', [0] * (2 * rank))
    if (rank < 1 or len(strides) != rank or len(dilations) != rank or len(pads) != 2 * rank
            or min(*strides, *dilations) <= 0 or min(pads) < 0):
        raise ValueError('invalid Col2Im geometry')
    return strides, dilations, pads


def _block_candidates(src, dst, a):
    """Stop at the second valid block. Only a unique solution can be folded."""
    from math import isqrt

    rank = len(dst) - 2
    strides, dilations, pads = _geometry(a, rank)
    # Reject inputs larger than the address space before taking divisors.
    if len(src) != 3 or src[0] != dst[0] or src[1] % dst[1] or prod(src) >= 2**32:
        return []
    volume, count = src[1] // dst[1], src[2]
    divisors = sorted({k for d in range(1, isqrt(volume) + 1) if volume % d == 0
                       for k in (d, volume // d)})
    axis_opts = []
    for i, size in enumerate(dst[2:]):
        span, s, dil = size + pads[i] + pads[i + rank] - 1, strides[i], dilations[i]
        opts = [(k, g) for k in divisors
                if (g := (span - (k - 1) * dil) // s + 1) > 0 and count % g == 0]
        if not opts:
            return []
        axis_opts.append(opts)
    min_k, max_k = [1] * (rank + 1), [1] * (rank + 1)
    min_g, max_g = [1] * (rank + 1), [1] * (rank + 1)
    for i in range(rank - 1, -1, -1):
        ks = [k for k, _ in axis_opts[i]]
        gs = [g for _, g in axis_opts[i]]
        min_k[i], max_k[i] = min(ks) * min_k[i + 1], max(ks) * max_k[i + 1]
        min_g[i], max_g[i] = min(gs) * min_g[i + 1], max(gs) * max_g[i + 1]

    found, cur = [], []

    def search(i, rem_v, rem_c):
        if len(found) == 2:
            return
        if i == rank:
            if rem_v == 1 and rem_c == 1:
                found.append(list(cur))
            return
        if rem_v < min_k[i] or rem_v > max_k[i] or rem_c < min_g[i] or rem_c > max_g[i]:
            return
        for k, g in axis_opts[i]:
            if rem_v % k == 0 and rem_c % g == 0:
                cur.append(k)
                search(i + 1, rem_v // k, rem_c // g)
                cur.pop()
                if len(found) == 2:
                    return

    search(0, volume, count)
    return found


def block_shape(src, dst, a):
    """Prove a Col2Im block when input, output and attributes admit one unique solution."""
    found = _block_candidates(src, dst, a)
    return found[0] if len(found) == 1 else None


def _col2im(n, a, values, src, dst, constants, view, emit, vector, lit, reduce):
    x_in, y = n.input[0], n.output[0]
    dtype = values[x_in].elem_type
    if values[y].elem_type != dtype or len(n.input) != 3 or not n.input[1] or not n.input[2]:
        raise ValueError('invalid Col2Im ports or types')
    if dtype not in (T.FLOAT, T.INT32, T.UINT32, T.INT64, T.UINT64):
        raise ValueError('unsupported Col2Im data type')
    rank = len(dst) - 2
    strides, dilations, pads = _geometry(a, rank)
    if len(src) != 3 or src[0] != dst[0] or src[1] % dst[1]:
        raise ValueError('invalid Col2Im geometry')
    for idx in (1, 2):
        t = values.get(n.input[idx])
        if (t is None or t.elem_type not in (T.INT32, T.INT64) or not t.HasField('shape')
                or [d.dim_value for d in t.shape.dim] != [rank]):
            raise ValueError(f'Col2Im requires an integer vector of length {rank} at input {idx}')
    if n.input[1] in constants:
        image = _parameter(n, 1, constants)
        if tuple(image) != dst[2:]:
            raise ValueError('invalid Col2Im geometry')
    else:
        image = list(dst[2:])

    words = 2 if dtype in (T.INT64, T.UINT64) else 1
    max_elems = (1 << 30) // words
    planes = prod(dst[:2])

    def lower_static(block):
        if len(block) != rank or min(block) <= 0:
            raise ValueError('invalid Col2Im geometry')
        grid = [(size + pads[i] + pads[i + rank] - 1 - (block[i] - 1) * dilations[i]) // strides[i] + 1
                for i, size in enumerate(image)]
        if min(grid) <= 0 or src != (dst[0], dst[1] * prod(block), prod(grid)):
            raise ValueError('inconsistent Col2Im input dimensions')

        # Fold one pair of tap and grid axes at a time. Append each completed
        # image axis after the remaining taps and grid, keeping the rank at five.
        x = x_in
        for i, (size, k, g) in enumerate(zip(image, block, grid)):
            taps, positions = prod(block[i + 1:]), prod(grid[i + 1:]) * prod(image[:i])
            x = view(x, [planes, k, taps, g, positions])
            if strides[i] == k and dilations[i] == 1 and not pads[i] and size == g * k:
                x = emit('Transpose', x, perm=[0, 2, 4, 3, 1])
                continue

            # Guard addressable sizes before building tap-to-pixel tables or constants.
            outer = planes * taps * positions
            if outer * max(g * k, size) >= max_elems or g * k >= max_elems or size >= 2**29:
                raise ValueError('Col2Im exceeds addressable tensor or index limits')
            rows = [[] for _ in range(size)]
            for t in range(k):
                for j in range(g):
                    pixel = j * strides[i] + t * dilations[i] - pads[i]
                    if 0 <= pixel < size:
                        rows[pixel].append(t * g + j)
            width = max(1, max(map(len, rows)))
            if outer * max(g * k, size * width) >= max_elems or size * width >= 2**29:
                raise ValueError('Col2Im overlaps exceed the addressable result or index size')
            indices = [p for row in rows for p in row + [-1] * (width - len(row))]
            safe = [max(0, p) for p in indices]
            if words == 1 and taps * positions <= 65535 and planes * max(g * k, size * width) <= 65535:
                if taps > 1 and g > 1:
                    x = emit('Transpose', x, perm=[0, 1, 3, 2, 4])
                x = view(x, [planes, g * k, taps * positions])
                x = emit('Gather', x, vector(safe), axis=1)
                x = emit('Transpose', x, perm=[0, 2, 1])
            elif words == 1 and outer <= 65535 and max(g * k, size * width) <= 65535:
                x = emit('Transpose', x, perm=[1, 3, 0, 2, 4])
                x = view(x, [g * k, outer])
                x = emit('Gather', x, vector(safe), axis=0)
                x = emit('Transpose', x, perm=[1, 0])
            else:
                x = emit('Transpose', x, perm=[0, 2, 4, 1, 3])
                x = view(x, [outer, g * k])
                idx = emit('Expand', view(vector(safe, T.INT32), [1, size * width]),
                           vector([outer, size * width]))
                x = emit('GatherElements', x, idx, axis=1)
            if -1 in indices:
                x = emit('Where', vector([p >= 0 for p in indices], T.BOOL), x, lit(0, dtype))
            if width > 1:
                x = reduce('ReduceSum', view(x, [-1, size, width]), [-1], keep=0)
        view(x, dst, dst=y)

    if n.input[2] in constants:
        return lower_static(_parameter(n, 2, constants))
    found = _block_candidates(src, dst, a)
    if not found:
        raise ValueError('inconsistent Col2Im input dimensions')
    if len(found) == 1:
        return lower_static(found[0])

    # General live mapping for ambiguous block_shape: decompose kernel and grid
    # coordinates with live radices, mask out-of-image or malformed blocks, and scatter-add.
    vol, count, img_vol = src[1] // dst[1], src[2], prod(image)
    spans = [size + pads[i] + pads[i + rank] - 1 for i, size in enumerate(image)]
    if (planes * max(vol * count, img_vol) >= max_elems or vol * count >= 2**29 or img_vol >= 2**31
            or max(spans) >= 2**30 or max(vol, count, *strides, *dilations, *pads) >= 2**31):
        raise ValueError('live Col2Im exceeds addressable tensor or index limits')
    blk_in, blk_dt = n.input[2], values[n.input[2]].elem_type
    one_b = lit(1, blk_dt)
    zero_i, one_i = lit(0, T.INT32), lit(1, T.INT32)
    rem_v, rem_c = lit(vol, T.INT32), lit(count, T.INT32)
    ks, gs, valid = [], [], None
    for i in range(rank):
        k_max = min(vol, spans[i] // dilations[i] + 1)
        kr = emit('Slice', blk_in, vector([i]), vector([i + 1]), vector([0]))
        ok_i = emit('And', emit('Not', emit('Less', kr, one_b)),
                    emit('Not', emit('Greater', kr, lit(k_max, blk_dt))))
        valid = ok_i if valid is None else emit('And', valid, ok_i)
        # Clamp malformed entries to 1 before casting or dividing.
        ks_b = emit('Where', ok_i, kr, one_b)
        ki = ks_b if blk_dt == T.INT32 else emit('Cast', ks_b, to=T.INT32)
        km1 = emit('Sub', ki, one_i)
        step_span = emit('Mul', km1, lit(dilations[i], T.INT32)) if dilations[i] != 1 else km1
        num = emit('Sub', lit(spans[i], T.INT32), step_span)
        q = emit('Div', num, lit(strides[i], T.INT32)) if strides[i] != 1 else num
        gi = emit('Add', q, one_i)
        ks.append(ki)
        gs.append(gi)
        # Verify prod(ks) == vol and prod(gs) == count by exact division without overflow.
        valid = emit('And', valid, emit('And', emit('Equal', emit('Mod', rem_v, ki), zero_i),
                                        emit('Equal', emit('Mod', rem_c, gi), zero_i)))
        rem_v, rem_c = emit('Div', rem_v, ki), emit('Div', rem_c, gi)
    valid = emit('And', valid, emit('And', emit('Equal', rem_v, one_i), emit('Equal', rem_c, one_i)))
    if n.input[1] not in constants:
        img_in, img_dt = n.input[1], values[n.input[1]].elem_type
        for i in range(rank):
            ir = emit('Slice', img_in, vector([i]), vector([i + 1]), vector([0]))
            valid = emit('And', valid, emit('Equal', ir, lit(image[i], img_dt)))

    t_rem = view(vector(range(vol), T.INT32), [vol, 1])
    j_rem = view(vector(range(count), T.INT32), [1, count])
    flat_idx, mask = None, None
    for i in reversed(range(rank)):
        ki, gi = ks[i], gs[i]
        ti, ji = emit('Mod', t_rem, ki), emit('Mod', j_rem, gi)
        if i > 0:
            t_rem, j_rem = emit('Div', t_rem, ki), emit('Div', j_rem, gi)
        jt = emit('Mul', ji, lit(strides[i], T.INT32)) if strides[i] != 1 else ji
        tt = emit('Mul', ti, lit(dilations[i], T.INT32)) if dilations[i] != 1 else ti
        px = emit('Add', jt, tt)
        if pads[i]:
            px = emit('Sub', px, lit(pads[i], T.INT32))
        in_i = emit('And', emit('Not', emit('Less', px, zero_i)),
                    emit('Less', px, lit(image[i], T.INT32)))
        mask = in_i if mask is None else emit('And', mask, in_i)
        safe_px = emit('Where', in_i, px, zero_i)
        stride_out = prod(image[i + 1:])
        term = emit('Mul', safe_px, lit(stride_out, T.INT32)) if stride_out != 1 else safe_px
        flat_idx = term if flat_idx is None else emit('Add', flat_idx, term)

    mask_flat = view(emit('And', mask, valid), [1, vol * count])
    idx_flat = view(flat_idx, [1, vol * count])
    idx = idx_flat if planes == 1 else emit('Expand', idx_flat, vector([planes, vol * count]))
    updates = emit('Where', mask_flat, view(x_in, [planes, vol * count]), lit(0, dtype))
    if words == 1:
        zeros = emit('Expand', lit(0, dtype), vector([planes, img_vol]))
        out = emit('ScatterElements', zeros, idx, updates, axis=1, reduction='add')
    else:
        # For each tap there is at most one grid position per pixel and vice
        # versa. Choose the widest digit that cannot overflow a UINT32 sum.
        overlap = min(vol, count)
        bits = ((2**32 - 1) // overlap + 1).bit_length() - 1
        u = updates if dtype == T.UINT64 else emit('Cast', updates, to=T.UINT64)
        zeros = emit('Expand', lit(0, T.UINT32), vector([planes, img_vol]))
        acc = None
        for shift in range(0, 64, bits):
            digit = emit('Div', u, lit(1 << shift, T.UINT64)) if shift else u
            digit = emit('Cast', digit, to=T.UINT32)
            if bits < 32 and shift + bits < 64:
                digit = emit('Mod', digit, lit(1 << bits, T.UINT32))
            part = emit('ScatterElements', zeros, idx, digit, axis=1, reduction='add')
            part = emit('Cast', part, to=T.UINT64)
            if shift:
                part = emit('Mul', part, lit(1 << shift, T.UINT64))
            acc = part if acc is None else emit('Add', acc, part)
        out = acc if dtype == T.UINT64 else emit('Cast', acc, to=T.INT64)
    view(out, dst, dst=y)


def byte_pool(n, dims):
    """Geometry supported by the native batch-one byte image kernel."""
    from onnx import helper
    a = {v.name: helper.get_attribute_value(v) for v in n.attribute}
    kernel = a.pop('kernel_shape', [])
    strides = a.pop('strides', [1, 1])
    pad = a.pop('auto_pad', b'NOTSET')
    if (len(dims) == 4 and dims[0] == 1 and not any(n.output[1:]) and kernel in ([2, 2], [3, 3])
            and strides in ([1, 1], [2, 2]) and pad in (b'NOTSET', b'VALID', b'SAME_UPPER')
            and a.pop('pads', [0]*4) == [0]*4 and not a.pop('ceil_mode', 0)
            and a.pop('dilations', [1, 1]) == [1, 1] and not a.pop('storage_order', 0) and not a):
        return kernel[0], strides[0], int(pad == b'SAME_UPPER')


def _indexed_max(n, a, src, dst, kernel, strides, dilations, pads, emit, view, vector, reduce):
    # Every live FP32 plane fits in the 32-bit device address space.
    if prod(src) * 4 >= 2**32:
        raise ValueError('MaxPool input exceeds device address space')
    column = a.get('storage_order', 0)
    if column not in (0, 1):
        raise ValueError('invalid MaxPool storage order')
    x, offset = n.input[0], None
    rank = len(kernel)
    # Reduce the fastest varying tap first. This preserves row-major
    # first-winner ties even when the reported indices are column-major.
    for i in reversed(range(rank)):
        size, count, k = src[i+2], dst[i+2], kernel[i]
        outer, inner = prod(src[:i+2]), prod(dst[i+3:])
        indices, _, _ = _indices('MaxPool', a, size, count, k, strides[i], dilations[i],
                                 pads[i], pads[i+rank])
        x = view(x, [outer, size, inner])
        if indices is not None:
            x = emit('Gather', x, vector(indices, T.INT32), axis=1)
        taps = view(x, [outer, count, k, inner])
        x = reduce('ReduceMax', taps, [2], keep=0)
        winner = emit('Cast', emit('ArgMax', taps, axis=2, keepdims=0), to=T.INT32)
        # Translate a local tap through the same padding map as the data.
        start = view(vector(range(0, count*k, k), T.INT32), [1, count, 1])
        coord = emit('Add', winner, start)
        if indices is not None:
            coord = emit('Gather', vector(indices, T.INT32), coord, axis=0)
        step = prod(src[2:i+2]) if column else prod(src[i+3:])
        term = emit('Mul', coord, vector([step], T.INT32)) if step != 1 else coord
        if offset is not None:
            prior = view(offset, [outer, size, inner])
            term = emit('Add', term, emit('GatherElements', prior, coord, axis=1))
        offset = term
    if prod(src[:2]) > 1:
        planes = view(vector(range(0, prod(src), prod(src[2:])), T.INT32), [-1, 1, 1])
        offset = emit('Add', offset, planes)
    view(x, dst, dst=n.output[0])
    emit('Cast', view(offset, dst), to=T.INT64, dst=n.output[1])


def _lp_norm(x, axes, p, emit, lit, reduce):
    x = emit('Abs', x)
    if p == 1:
        return reduce('ReduceSum', x, axes)
    # Scale each window before exponentiation. At least one term has
    # unit magnitude unless the entire window is zero.
    peak = reduce('ReduceMax', x, axes)
    safe = emit('Where', emit('Equal', peak, lit(0)), lit(1), peak)
    base = emit('Div', x, safe)
    power = base
    for bit in bin(p)[3:]:
        power = emit('Mul', power, power)
        if bit == '1':
            power = emit('Mul', power, base)
    total = reduce('ReduceSum', power, axes)
    if p == 2:
        root = emit('Sqrt', total)
    else:
        root = emit('Exp', emit('Mul', lit(1/p), emit('Log', emit('Max', total, lit(1)))))
    return emit('Mul', peak, root)


def _max_roi_pool(n, a, values, shape, view, emit, vector, lit, reduce):
    if len(n.input) != 2 or len(n.output) != 1:
        raise ValueError('MaxRoiPool requires X and rois inputs and one output')
    unknown = set(a) - {'pooled_shape', 'spatial_scale'}
    if unknown:
        raise ValueError('unsupported MaxRoiPool attribute')
    pooled = a.get('pooled_shape')
    if (not isinstance(pooled, (list, tuple)) or len(pooled) != 2
            or any(not isinstance(d, int) or isinstance(d, bool) or d <= 0 for d in pooled)):
        raise ValueError('MaxRoiPool requires a positive two-element pooled_shape')
    scale = a.get('spatial_scale', 1.0)
    if not isinstance(scale, (int, float)) or isinstance(scale, bool) or not isfinite(scale) or scale <= 0:
        raise ValueError('MaxRoiPool requires a finite positive spatial_scale')

    x, rois, y = n.input[0], n.input[1], n.output[0]
    src, rshape, dst = shape(x), shape(rois), shape(y)
    ph, pw = pooled
    if (values[x].elem_type != T.FLOAT or values[rois].elem_type != T.FLOAT
            or len(src) != 4 or len(rshape) != 2 or rshape[1] != 5
            or dst != (rshape[0], src[1], ph, pw)):
        raise ValueError('invalid MaxRoiPool input, ROI or output shape or type')

    batch_n, channels, height, width = src
    count = rshape[0]
    w_first = (height * pw * max(width, ph), height * pw * (width + ph)) <= (
        ph * width * max(height, pw), ph * width * (height + pw))
    peak = count * channels * (height * pw * max(width, ph) if w_first else ph * width * max(height, pw))
    if max(batch_n * channels * height * width, count * channels * height * width, peak, count * 5) >= 2**30:
        raise ValueError('MaxRoiPool exceeds the addressable FP32 tensor size')

    # Column 0 selects the source image per ROI; columns 1..4 are x1, y1, x2, y2.
    batch = view(emit('Cast', emit('Gather', rois, vector([0], T.INT32), axis=1), to=T.INT32), [count])
    if channels * height * width <= 65535:
        x = emit('Gather', x, batch, axis=0)
    else:
        pos = 1 if height * width <= 65535 else 2 if width <= 65535 else 3
        perm = [*range(1, pos + 1), 0, *range(pos + 1, 4)]
        inv = [pos, *range(pos), *range(pos + 1, 4)]
        x = emit('Transpose', x, perm=perm)
        x = emit('Gather', x, batch, axis=pos)
        x = emit('Transpose', x, perm=inv)

    # Caffe ROI pooling rounds scaled endpoints to nearest with ties away from zero.
    coords = emit('Gather', rois, vector([1, 2, 3, 4], T.INT32), axis=1)
    if scale != 1.0:
        coords = emit('Mul', coords, lit(scale))
    mag = emit('Abs', coords)
    base = emit('Floor', mag)
    rounded = emit('Where', emit('Less', emit('Sub', mag, base), lit(0.5)), base, emit('Add', base, lit(1)))
    signed = emit('Where', emit('Less', coords, lit(0)), emit('Neg', rounded), rounded)
    bounds = emit('Cast', signed, to=T.INT32)
    # Widen before subtracting endpoints or scaling by the bin number.
    x1, y1, x2, y2 = (emit('Cast', emit('Gather', bounds, vector([i], T.INT32), axis=1), to=T.INT64)
                      for i in range(4))

    zero_i, one_i = vector([0], T.INT64), vector([1], T.INT64)

    def imax(u, v):
        return emit('Where', emit('Less', u, v), v, u)

    def axis_bins(start, end, dim, pool):
        extent = imax(emit('Add', emit('Sub', end, start), one_i), one_i)
        if pool == 1:
            lo, hi = start, emit('Add', start, extent)
        else:
            p = vector([pool], T.INT64)
            lo = emit('Add', start, emit('Div', emit('Mul', extent, vector(range(pool), T.INT64)), p))
            hi = emit('Add', start, emit('Div', emit('Add', emit('Mul', extent, vector(range(1, pool + 1), T.INT64)),
                                                     vector([pool - 1], T.INT64)), p))
        limit = vector([dim], T.INT64)
        # Bins have positive width. The grid already clips the mask to the image.
        valid = emit('And', emit('Less', lo, limit), emit('Less', zero_i, hi))
        ge_lo = emit('Less', view(lo, [count, pool, 1]), vector(range(1, dim + 1), T.INT64))
        lt_hi = emit('Less', vector(range(dim), T.INT64), view(hi, [count, pool, 1]))
        return emit('And', ge_lo, lt_hi), valid

    w_mask, w_valid = axis_bins(x1, x2, width, pw)
    h_mask, h_valid = axis_bins(y1, y2, height, ph)

    # Neutral lowest finite FP32 preserves negative maxima; empty windows are zeroed explicitly.
    lowest = lit(float.fromhex('-0x1.fffffep+127'))

    def pool_w(t, rows):
        masked = emit('Where', view(w_mask, [count, 1, 1, pw, width]), view(t, [count, channels, rows, 1, width]), lowest)
        return reduce('ReduceMax', masked, [4], keep=0)

    def pool_h(t, cols):
        masked = emit('Where', view(h_mask, [count, 1, ph, height, 1]), view(t, [count, channels, 1, height, cols]), lowest)
        return reduce('ReduceMax', masked, [3], keep=0)

    x = pool_h(pool_w(x, height), pw) if w_first else pool_w(pool_h(x, width), ph)
    valid = emit('And', view(h_valid, [count, 1, ph, 1]), view(w_valid, [count, 1, 1, pw]))
    emit('Where', valid, x, lit(0), dst=y)


# Gather uses word-sized elements. Smaller integers widen exactly to INT32.
_PAD_DIRECT = (T.FLOAT, T.INT32, T.UINT32, T.INT64, T.UINT64)
_PAD_NARROW = (T.INT8, T.UINT8, T.INT16, T.UINT16, T.BOOL)


def window(n, a, values, emit, vector, lit, reduce, constants):
    def shape(name):
        if name not in values:
            raise ValueError(f'unknown window tensor {name!r}')
        dims = tuple(d.dim_value for d in values[name].shape.dim)
        if not dims or min(dims) <= 0 or len(dims) > 6:
            raise ValueError(f'expected static nonempty extents for {name!r}')
        return dims

    def view(x, dims, dst=None):
        return emit('Reshape', x, vector(dims), dst=dst)

    if n.op_type == 'MaxRoiPool':
        return _max_roi_pool(n, a, values, shape, view, emit, vector, lit, reduce)
    x, y = n.input[0], n.output[0]
    src, dst = shape(x), shape(y)
    if n.op_type == 'MaxUnpool':
        # Indices already include the batch and channel offset. The
        # optional shape disambiguates the destination, not the indices.
        if shape(n.input[1]) != src or tuple(_parameter(n, 2, constants, dst)) != dst:
            raise ValueError('inconsistent MaxUnpool indices or result shape')
        zeros = emit('Expand', lit(0), vector([prod(dst)]))
        flat = emit('ScatterElements', zeros, view(n.input[1], [-1]), view(x, [-1]), axis=0)
        return view(flat, dst, dst=y)
    if n.op_type == 'Col2Im':
        return _col2im(n, a, values, src, dst, constants, view, emit, vector, lit, reduce)
    if n.op_type == 'LRN':
        size = a['size']
        if size <= 0 or len(src) < 2 or src != dst:
            raise ValueError('invalid LRN shape or channel window')
        # Treat channels as rows. Zero padding keeps the divisor equal
        # to the window size even where the channel interval is clipped.
        z = view(emit('Mul', x, x), [src[0], 1, src[1], prod(src[2:])])
        z = emit('AveragePool', z, kernel_shape=[size, 1], strides=[1, 1],
                 pads=[(size-1)//2, 0, size//2, 0], count_include_pad=1)
        z = emit('Add', lit(a.get('bias', 1)), emit('Mul', lit(a.get('alpha', 1e-4)), view(z, src)))
        beta = a.get('beta', .75)
        if beta == .5:
            z = emit('Sqrt', z)
        elif beta != 1:
            z = emit('Exp', emit('Mul', lit(beta), emit('Log', z)))
        emit('Div', x, z, dst=y)
        return
    transposed = n.op_type == 'ConvTranspose'
    conv = transposed or n.op_type == 'Conv'
    pad = n.op_type in ('Pad', 'CenterCropPad')
    maximum = n.op_type == 'MaxPool'
    dtype = values[x].elem_type
    if pad:
        if dtype not in _PAD_DIRECT and dtype not in _PAD_NARROW and dtype != T.DOUBLE:
            raise ValueError(f'unsupported {n.op_type} data type')
        if values[y].elem_type != dtype:
            raise ValueError(f'{n.op_type} must preserve the input type')
        if dtype != T.FLOAT and 'value' in a:
            raise ValueError('legacy Pad value attribute requires FLOAT data')
    fill_name = n.input[2] if pad and len(n.input) > 2 and n.input[2] else ''
    if fill_name:
        fill = values.get(fill_name)
        # ONNX function bodies can encode a scalar as a one-element vector.
        if (fill is None or fill.elem_type != dtype or not fill.HasField('shape')
                or [d.dim_value for d in fill.shape.dim] not in ([], [1])):
            raise ValueError('Pad fill must be a single value of the input type')
    indexed = maximum and any(n.output[1:])
    lp = n.op_type in ('LpPool', 'GlobalLpPool')
    if not pad and (len(src) < 3 or len(src) != len(dst) or src[0] != dst[0]):
        raise ValueError(f'{n.op_type} requires a batch, channels and spatial axes')
    if lp and a.get('p', 2) <= 0:
        raise ValueError('expected a positive LpPool exponent')
    if n.op_type == 'GlobalLpPool':
        norm = _lp_norm(x, list(range(2, len(src))), a.get('p', 2), emit, lit, reduce)
        return view(norm, dst, dst=y)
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
    pads = _pads(n, a, constants, src, dst) if pad else a.get('pads', [0] * (2 * rank))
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

    if indexed:
        return _indexed_max(n, a, src, dst, kernel, strides, dilations, pads, emit, view, vector, reduce)
    bias = n.input[2] if conv and len(n.input) > 2 else None
    if bias and shape(bias) != (dst[1],):
        raise ValueError('Conv needs one bias per output channel')
    integer = not pad and dtype == T.INT32
    if (not integer and not transposed and not pad and not lp and rank == 2 and x not in constants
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
    bridged = pad and not unit and dtype in _PAD_NARROW
    bitcast = pad and not unit and dtype == T.DOUBLE
    work_type = T.INT32 if bridged else T.UINT64 if bitcast else dtype
    if bridged:
        x = emit('Cast', x, to=work_type)
    elif bitcast:
        x = emit('BitCast', x, to=work_type)
    pad_fill = None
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
            if pad_fill is None:
                if bridged and fill_name in constants:
                    pad_fill = lit(int(numpy_helper.to_array(constants[fill_name]).item()), work_type)
                elif bridged and fill_name:
                    pad_fill = emit('Cast', fill_name, to=work_type)
                elif bitcast and fill_name in constants:
                    pad_fill = lit(int(numpy_helper.to_array(constants[fill_name]).view('u8').item()), work_type)
                elif bitcast and fill_name:
                    pad_fill = emit('BitCast', fill_name, to=work_type)
                else:
                    # ConvInteger has already subtracted its zero point.
                    pad_fill = fill_name or lit(a.get('value', 0), work_type)
            x = emit('Where', vector(valid, T.BOOL), x, pad_fill)
        if not (conv or pad) and k > 1:
            # A Cartesian window factors into independent one-axis reductions.
            # Keep the original axes so the next pass consumes this output
            # directly. Only flatten when adding the tap axis exceeds rank six.
            outer = dims if len(dims) < 5 else [prod(dims)]
            x = view(x, (*outer, count, k))
            if lp:
                x = view(_lp_norm(x, [-1], a.get('p', 2), emit, lit, reduce), (*outer, count))
            elif counts is None:
                x = reduce('ReduceMax' if maximum else 'ReduceMean', x, [-1], keep=0)
            else:
                x = emit('Div', reduce('ReduceSum', x, [-1], keep=0), vector(counts, T.FLOAT))
            if outer != dims and i + 1 < rank:
                x = view(x, (*dims, count))
        dims.append(count * k if conv else count)
    if not conv:
        if lp and prod(kernel) == 1:
            x = emit('Abs', x)
        if bridged:
            emit('Cast', x, to=dtype, dst=y)
        elif bitcast:
            emit('BitCast', x, to=dtype, dst=y)
        else:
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
    swap = n.input[0] in constants and n.input[1] not in constants
    if transposed:
        w = view(n.input[1], (group, channels, outputs // group, taps))
        w = emit('Transpose', w, perm=[0, 1, 3, 2])
        w = view(w, (group, inner, outputs // group))
    else:
        w = view(n.input[1], (group, outputs // group, inner))
    if transposed == swap:
        w = emit('Transpose', w, perm=[0, 2, 1])
    if swap:
        # The embedded matrix occupies the right operand.
        x = emit('MatMul', w, emit('Transpose', x, perm=[0, 2, 1]))
        x = emit('Transpose', x, perm=[0, 2, 1])
    else:
        x = emit('MatMul', x, w)
    if group > 1:
        x = emit('Transpose', x, perm=[1, 0, 2])
    x = view(x, (batch, positions, outputs))
    if bias:
        x = emit('Add', x, bias)
    x = emit('Transpose', x, perm=[0, 2, 1])
    view(x, dst, dst=y)
