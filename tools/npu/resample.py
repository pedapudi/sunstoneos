"""ONNX resampling with static Resize filters or runtime GridSample coordinates."""
import math

import numpy as np
from onnx import TensorProto as T, numpy_helper


def _coordinates(mode, size, count, scale, roi):
    j = np.arange(count, dtype=np.float64)
    if mode == b'align_corners':
        return j * (size - 1) / max(count - 1, 1)
    if mode == b'tf_crop_and_resize':
        start, end = roi
        if count == 1:
            return np.array([(start + end) * (size - 1) / 2])
        # Scale the numerator first to preserve exact nearest-neighbor ties.
        return j * (end - start) * (size - 1) / (count - 1) + start * (size - 1)
    if mode == b'pytorch_half_pixel' and count == 1:
        return j
    # Multiply before dividing so an integer size ratio preserves exact ties.
    p, q = scale
    if mode == b'asymmetric':
        return j * q / p
    if mode == b'tf_half_pixel_for_nn':
        return (j + .5) * q / p
    if mode == b'half_pixel_symmetric':
        return (j - (count - 1) / 2) * q / p + (size - 1) / 2
    if mode in (b'half_pixel', b'pytorch_half_pixel'):
        return (j + .5) * q / p - .5
    raise ValueError('unsupported Resize coordinate transformation')


def _filter(x, size, scale, mode, a):
    if mode == b'nearest':
        rounding = a.get('nearest_mode', b'round_prefer_floor')
        if rounding == b'round_prefer_floor':
            i = np.ceil(x - .5)
        elif rounding == b'round_prefer_ceil':
            i = np.floor(x + .5)
        elif rounding in (b'ceil', b'floor'):
            i = np.ceil(x) if rounding == b'ceil' else np.floor(x)
        else:
            raise ValueError('unsupported nearest rounding')
        return i.clip(0, size - 1).astype(np.int64), None

    # Downsampling widens the filter in source units. Taps are consecutive
    # within each output position, so one reduction combines each footprint.
    s = min(1., scale) if a.get('antialias') else 1.
    radius = math.ceil((1 if mode == b'linear' else 2) / s)
    if len(x) * 2 * radius > 65535:
        raise ValueError('Resize filter exceeds the Gather image height')
    i = np.floor(x[:, None]).astype(np.int64) + np.arange(1 - radius, radius + 1)
    d = np.abs(x[:, None] - i) * s
    if mode == b'linear':
        w = np.maximum(1 - d, 0)
    else:
        c = a.get('cubic_coeff_a', -.75)
        w = np.where(d <= 1, 1 + d*d*((c+2)*d - (c+3)),
                     np.where(d < 2, c*(d-1)*(d-2)**2, 0))
    if a.get('exclude_outside'):
        w[(i < 0) | (i >= size)] = 0
    w /= w.sum(axis=1, keepdims=True)
    return i.clip(0, size - 1).ravel(), w.ravel()


def resize(n, a, t, emit, vector, lit, reduce, g, version):
    x = n.input[0]
    dims = [d.dim_value for d in t.shape.dim]
    rank = len(dims)
    axes = a.get('axes', range(rank))
    if (not axes or not 1 <= rank <= 6 or min(dims) <= 0 or any(not -rank <= i < rank for i in axes)
            or len({i % rank for i in axes}) != len(axes)):
        raise ValueError('Resize needs static nonempty dimensions and distinct axes')
    axes = [i % rank for i in axes]
    mode = a.get('mode', b'nearest')
    coord = a.get('coordinate_transformation_mode', b'half_pixel')
    if version == 10:
        coord, a['nearest_mode'] = b'asymmetric', b'floor'
    if mode not in (b'nearest', b'linear', b'cubic') or (mode == b'nearest' and a.get('antialias')):
        raise ValueError('unsupported Resize filter')

    def parameter(pos, length):
        if pos >= len(n.input) or not n.input[pos]:
            return []
        v = next((v for v in g.initializer if v.name == n.input[pos]), None)
        if (v is None or v.data_location or v.external_data or v.HasField('segment')
                or len(v.dims) != 1 or v.dims[0] not in (0, length)):
            raise ValueError('Resize needs constant vectors matching its axes')
        return numpy_helper.to_array(v).tolist()

    crop = coord == b'tf_crop_and_resize'
    roi = parameter(1, 2 * len(axes)) if crop else []
    scales = parameter(1 if version == 10 else 2, len(axes))
    sizes = parameter(3, len(axes))
    policy = a.get('keep_aspect_ratio_policy', b'stretch')
    if (bool(scales) == bool(sizes) or (crop and not roi) or not np.isfinite(roi + scales).all()
            or min(scales or sizes) <= 0):
        raise ValueError('invalid Resize geometry')
    ratios = ([s.as_integer_ratio() for s in scales] if scales else
              [(d, dims[i]) for d, i in zip(sizes, axes)])
    if policy != b'stretch':
        if scales or policy not in (b'not_larger', b'not_smaller'):
            raise ValueError('invalid Resize aspect ratio policy')
        choose = min if policy == b'not_larger' else max
        p, q = choose(ratios, key=lambda r: r[0] / r[1])
        ratios = [(p, q)] * len(axes)
        sizes = [(2 * dims[i] * p + q) // (2 * q) for i in axes]

    promote = t.elem_type != T.FLOAT and (mode != b'nearest' or crop)
    if promote:
        if t.elem_type != T.FLOAT16:
            raise ValueError('weighted Resize requires floating point data')
        x = emit('Cast', x, to=T.FLOAT)
    order = list(range(rank))
    # In source order the projected spatial axes return to their original
    # layout after the final pass over a contiguous suffix.
    for axis, k in sorted((axis, k) for k, axis in enumerate(axes)):
        pos = order.index(axis)
        size = dims[pos]
        p, q = ratios[k]
        count = sizes[k] if sizes else size * p // q
        bounds = (roi[k], roi[k + len(axes)]) if crop else (0, 1)
        if p == q and bounds == (0, 1) and coord != b'tf_half_pixel_for_nn':
            continue
        if not 1 <= count <= 65535 or size > 65535:
            raise ValueError('invalid Resize Gather extent')
        u = _coordinates(coord, size, count, (p, q), bounds)
        outside = (u < 0) | (u > size - 1) if crop else None
        indices, weights = _filter(u.clip(0, size - 1) if crop else u, size, p / q, mode, a)
        # Gather stacks leading batches into a 16-bit image height. Move
        # them behind the selected axis when they do not fit there.
        if math.prod(dims[:pos]) * max(size, len(indices)) > 65535:
            x = emit('Transpose', x, perm=[pos] + [i for i in range(rank) if i != pos])
            dims.insert(0, dims.pop(pos))
            order.insert(0, order.pop(pos))
            pos = 0
        x = emit('Gather', x, vector(indices.tolist()), axis=pos)
        dims[pos] = count
        if weights is None and not crop:
            continue
        # Project onto the last axis so each coefficient row is stored once.
        if pos != rank - 1:
            x = emit('Transpose', x, perm=[i for i in range(rank) if i != pos] + [pos])
            dims.append(dims.pop(pos))
            order.append(order.pop(pos))
        if weights is not None:
            x = emit('Mul', x, vector(weights.tolist(), T.FLOAT))
            outer = dims[:-1] if rank < 6 else [math.prod(dims[:-1])]
            x = emit('Reshape', x, vector([*outer, count, len(weights) // count]))
            x = reduce('ReduceSum', x, [-1], keep=0)
            if rank == 6:
                x = emit('Reshape', x, vector(dims))
        if crop and outside.any():
            x = emit('Where', vector(outside.tolist(), T.BOOL), lit(a.get('extrapolation_value', 0)), x)
    if order != list(range(rank)):
        x = emit('Transpose', x, perm=[order.index(i) for i in range(rank)])
    return emit('Cast', x, to=t.elem_type) if promote else x


def grid_sample(n, a, values, emit, vector, lit, reduce, round_even, version):
    from itertools import product

    x, grid = n.input
    dims, shape = ([d.dim_value for d in values[v].shape.dim] for v in n.input)
    rank = len(dims)
    axes = rank - 2
    if (not 3 <= rank <= 6 or len(shape) != rank or shape[-1] != axes or shape[0] != dims[0]
            or min(dims + shape) <= 0 or values[grid].elem_type != T.FLOAT):
        raise ValueError('GridSample needs fixed matching batches and one coordinate per spatial axis')
    mode = a.get('mode', b'bilinear' if version < 20 else b'linear')
    if version < 20:
        if rank != 4:
            raise ValueError('GridSample before opset 20 requires two spatial axes')
        mode = {b'bilinear': b'linear', b'bicubic': b'cubic', b'nearest': b'nearest'}.get(mode)
    padding = a.get('padding_mode', b'zeros')
    align = a.get('align_corners', 0)
    if (mode not in (b'nearest', b'linear', b'cubic') or align not in (0, 1)
            or padding not in (b'zeros', b'border', b'reflection')):
        raise ValueError('unsupported GridSample filter or padding')
    batch, channels = dims[:2]
    count = math.prod(shape[1:-1])
    # Reject impossible ports before expanding broadcast coefficients.
    # GatherND reads FP32 channels with one INT64 index per axis.
    tap_bytes = batch * count * max(4 * channels, 8 * axes)
    capacity = (2**32 - 1) // tap_bytes
    if channels > 65535 or not capacity or math.prod(dims) * 4 >= 2**32:
        raise ValueError('GridSample exceeds the GatherND width or tensor byte count')

    # Tuples list x first. GatherND reads one complete channel vector for
    # each point in a batch, sharing coordinates across all channels.
    x = emit('Transpose', x, perm=[0, *range(rank - 1, 1, -1), 1])
    sizes = dims[:1:-1]
    last = vector([d - 1 for d in sizes], T.FLOAT)
    grid = emit('Reshape', grid, vector([batch, count, 1, axes]))
    if padding == b'reflection':
        # A shift by four normalized units moves by two complete spans.
        # Remove full periods before scaling to keep integer taps exact.
        cycles = emit('Floor', emit('Mul', emit('Add', grid, lit(2)), lit(.25)))
        grid = emit('Sub', grid, emit('Mul', cycles, lit(4)))
    u = emit('Mul', emit('Add', grid, lit(1)), vector([d - align for d in sizes], T.FLOAT))
    if not align:
        u = emit('Sub', u, lit(1))
    u = emit('Mul', u, lit(.5))
    if padding == b'border':
        # Clamp the center outside the image before extending the edge
        # pixels. Cubic interpolation can see past the nearest border.
        u = emit('Where', emit('Less', grid, lit(-1)), lit(0), u)
        u = emit('Where', emit('Less', lit(1), grid), last, u)
    nearest = mode == b'nearest'
    base = round_even(u) if nearest else emit('Floor', u)
    taps = (0,) if nearest else (0, 1) if mode == b'linear' else (-1, 0, 1, 2)
    offsets = list(product(taps, repeat=axes))
    # Keep the tap groups in a single image where possible. Larger
    # grids gather one tap per pass using explicit plane addresses.
    step = min(capacity, max(1, 65535 // (batch * count)))
    result = None
    for start in range(0, len(offsets), step):
        group = offsets[start:start+step]
        idx = base
        if not nearest:
            shift = vector([v for row in group for v in row], T.FLOAT)
            idx = emit('Add', base, emit('Reshape', shift, vector([len(group), axes])))
        if padding == b'reflection':
            # Fold integer neighbors into a triangle wave. The reflection
            # planes pass through the end pixels or half a pixel beyond.
            period = vector([2 * max(d - align, 1) for d in sizes], T.FLOAT)
            t = idx if align else emit('Add', idx, lit(.5))
            t = emit('Sub', t, emit('Mul', period, emit('Floor', emit('Div', t, period))))
            t = emit('Min', t, emit('Sub', period, t))
            pos = t if align else emit('Sub', t, lit(.5))
        else:
            pos = idx
        pos = emit('Min', emit('Max', pos, lit(0)), last)
        # GatherND requires INT64. The device converts floats to 32-bit
        # integers and widens those losslessly after clipping.
        coord = emit('Cast', emit('Cast', pos, to=T.INT32), to=T.INT64)
        samples = emit('GatherND', x, coord, batch_dims=1)
        if nearest:
            weights = lit(1) if padding == b'zeros' else None
        else:
            d = emit('Abs', emit('Sub', u, idx))
            if mode == b'linear':
                weights = emit('Sub', lit(1), d)
            else:
                # Keys cubic kernel with a = -3/4, factored as in Resize.
                inner = emit('Sub', emit('Mul', lit(1.25), d), lit(2.25))
                inner = emit('Add', lit(1), emit('Mul', emit('Mul', d, d), inner))
                outer = emit('Mul', lit(-.75), emit('Sub', d, lit(1)))
                tail = emit('Sub', d, lit(2))
                outer = emit('Mul', outer, emit('Mul', tail, tail))
                weights = emit('Where', emit('Less', d, lit(1)), inner, outer)
        if padding == b'zeros':
            weights = emit('Where', emit('Equal', idx, pos), weights, lit(0))
        if weights is not None:
            samples = emit('Mul', samples, reduce('ReduceProd', weights, [-1]))
        if len(group) > 1:
            samples = reduce('ReduceSum', samples, [-2])
        result = samples if result is None else emit('Add', result, samples)
    result = emit('Reshape', result, vector([batch, *shape[1:-1], channels]))
    emit('Transpose', result, perm=[0, rank - 1, *range(1, rank - 1)], dst=n.output[0])
