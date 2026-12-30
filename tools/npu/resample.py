"""ONNX resampling with static filters and runtime sampling coordinates."""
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


def _nearest(scale, size, count, coord, rounding, emit, vector, lit):
    # Every admissible binary32 scale lies in [count/size, (count+1)/size).
    # Scaling by this power of two makes it integral with at most 25 bits.
    # Integer division then resolves even points just to either side of a tie.
    if coord == b'pytorch_half_pixel' and count == 1:
        return vector([0])
    shift = 23 + math.ceil(math.log2(size / count))
    p = emit('Cast', emit('Cast', emit('Mul', scale, lit(1 << shift)), to=T.INT32), to=T.INT64)
    den = emit('Add', p, p)
    # x = (2*j + origin) * 2**shift / (2*p) + offset/2.
    if coord in (b'half_pixel', b'pytorch_half_pixel'):
        origin, offset = 1, -1
    elif coord == b'asymmetric':
        origin, offset = 0, 0
    elif coord == b'tf_half_pixel_for_nn':
        origin, offset = 1, 0
    elif coord == b'half_pixel_symmetric':
        origin, offset = 1 - count, size - 1
    else:
        raise ValueError('unsupported live nearest coordinates')
    if rounding not in (b'floor', b'ceil', b'round_prefer_ceil', b'round_prefer_floor'):
        raise ValueError('unsupported nearest rounding')
    offset += 0 if rounding == b'floor' else 2 if rounding == b'ceil' else 1
    strict = int(rounding in (b'ceil', b'round_prefer_floor'))
    num = vector([((2*j + origin) << shift) - strict for j in range(count)])
    if offset % 2:
        num = emit('Add', num, p)
    if origin < 0 or (origin == 0 and rounding == b'ceil'):
        # ONNX integer Div truncates towards zero. Remove the Euclidean
        # remainder first so a negative centered coordinate rounds down.
        num = emit('Sub', num, emit('Mod', num, den))
    index = emit('Div', num, den)
    if offset // 2:
        index = emit('Add', index, vector([offset // 2]))
    zero, last = vector([0]), vector([size - 1])
    index = emit('Where', emit('Less', index, zero), zero, index)
    return emit('Where', emit('Less', last, index), last, index)


def _cubic(d, c, emit, lit):
    # Keys kernel for distances below two pixels.
    inner = emit('Sub', emit('Mul', lit(c+2), d), lit(c+3))
    inner = emit('Add', lit(1), emit('Mul', emit('Mul', d, d), inner))
    outer = emit('Mul', lit(c), emit('Sub', d, lit(1)))
    tail = emit('Sub', d, lit(2))
    outer = emit('Mul', outer, emit('Mul', tail, tail))
    return emit('Where', emit('Less', d, lit(1)), inner, outer)


def _live_filter(size, count, coord, mode, a, scale, bounds, emit, vector, lit, reduce, quotient):
    if mode == b'nearest':
        indices = _nearest(scale, size, count, coord, a.get('nearest_mode', b'round_prefer_floor'), emit, vector, lit)
        return indices, None, None, 1

    def row(v):
        return vector(v.tolist(), T.FLOAT)

    j = np.arange(count, dtype=np.float64)
    zero, last = lit(0), lit(size - 1)

    def clamp(v):
        return emit('Min', emit('Max', v, zero), last)

    outside = None
    if coord == b'tf_crop_and_resize':
        start, end = bounds
        span = count - 1 if count > 1 else 2
        r = j if count > 1 else j + 1
        center = emit('Add', emit('Mul', start, row(span-r)), emit('Mul', end, row(r)))
        outside = emit('Or', emit('Less', center, zero), emit('Less', lit(span), center))
        u = clamp(quotient(emit('Mul', center, last), lit(span))) if size > 1 else row(j * 0)
        if size == 1:
            outside = None
    elif coord == b'align_corners':
        u = row(j * (size - 1) / max(count - 1, 1))
    elif coord == b'pytorch_half_pixel' and count == 1:
        u = row(j)
    elif coord == b'asymmetric':
        u = quotient(row(j), scale)
    elif coord == b'half_pixel_symmetric':
        u = emit('Add', quotient(row(j - (count-1)/2), scale), lit((size-1)/2))
    elif coord in (b'half_pixel', b'pytorch_half_pixel', b'tf_half_pixel_for_nn'):
        u = quotient(row(j + .5), scale)
        if coord != b'tf_half_pixel_for_nn':
            u = emit('Sub', u, lit(.5))
    else:
        raise ValueError('unsupported Resize coordinate transformation')

    # count <= size * scale bounds the largest antialias footprint. Mask
    # taps beyond the actual support when a runtime scale needs fewer.
    width = 1 if mode == b'linear' else 2
    aa = a.get('antialias') and count < size
    radius = (width*size + count-1) // count if aa else width
    taps = 2 * radius
    if count * taps > 65535:
        raise ValueError('Resize filter exceeds the Gather image height')
    u = emit('Reshape', u, vector([count, 1]))
    idx = emit('Add', emit('Floor', u), vector(range(1-radius, 1+radius), T.FLOAT))
    pos = clamp(idx)
    d = emit('Abs', emit('Sub', u, idx))
    if aa:
        d = emit('Mul', d, scale)
    w = emit('Sub', lit(1), d) if mode == b'linear' else _cubic(d, a.get('cubic_coeff_a', -.75), emit, lit)
    if aa:
        w = emit('Where', emit('Less', d, lit(width)), w, zero)
    if a.get('exclude_outside'):
        w = emit('Where', emit('Equal', idx, pos), w, zero)
    w = quotient(w, reduce('ReduceSum', w, [-1]))
    flat = vector([count * taps])
    return emit('Reshape', emit('Cast', pos, to=T.INT32), flat), emit('Reshape', w, flat), outside, taps


def resize(n, a, values, constants, emit, vector, lit, reduce, quotient, version):
    t = values[n.input[0]]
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
    legacy = version == 10 or n.op_type == 'Upsample'
    if legacy:
        coord, a['nearest_mode'] = b'asymmetric', b'floor'
    if mode not in (b'nearest', b'linear', b'cubic') or (mode == b'nearest' and a.get('antialias')):
        raise ValueError('unsupported Resize filter')

    def parameter(pos, length):
        if pos >= len(n.input) or not n.input[pos]:
            return []
        name = n.input[pos]
        v = constants.get(name)
        if v is None:
            spec = values.get(name)
            if (spec is None or len(spec.shape.dim) != 1 or not spec.shape.dim[0].HasField('dim_value')
                    or spec.shape.dim[0].dim_value not in (0, length)):
                raise ValueError('Resize needs vectors matching its axes')
            return name if spec.shape.dim[0].dim_value else []
        if (v.data_location or v.external_data or v.HasField('segment')
                or len(v.dims) != 1 or v.dims[0] not in (0, length)):
            raise ValueError('Resize needs constant vectors matching its axes')
        return numpy_helper.to_array(v).tolist()

    crop = coord == b'tf_crop_and_resize'
    roi = parameter(1, 2 * len(axes)) if crop else []
    scales = a.get('scales') or parameter(1 if legacy else 2, len(axes))
    sizes = parameter(3, len(axes))
    policy = a.get('keep_aspect_ratio_policy', b'stretch')
    if (bool(scales) == bool(sizes) or (crop and not roi)
            or any(not np.isfinite(v).all() for v in (roi, scales) if not isinstance(v, str))):
        raise ValueError('invalid Resize geometry')
    live_scale = isinstance(scales, str)
    live_roi = isinstance(roi, str)
    if live_scale or isinstance(sizes, str):
        out = values.get(n.output[0])
        dst = [d.dim_value for d in out.shape.dim] if out else []
        if policy != b'stretch':
            raise ValueError('Resize needs constant vectors for ambiguous aspect ratios')
        if len(dst) != rank or min(dst) <= 0 or any(dst[i] != dims[i] for i in range(rank) if i not in axes):
            raise ValueError('live Resize needs fixed output dimensions')
        sizes = [dst[i] for i in axes]
        # Aligned and crop grids depend on the extents alone, except
        # that antialiasing uses the unrounded scale to set filter width.
        if (crop or coord == b'align_corners') and not a.get('antialias'):
            live_scale = False
    if live_roi and (mode == b'nearest' or values[roi].elem_type != T.FLOAT):
        raise ValueError('live Resize crop needs FP32 bounds and a weighted filter')
    if min(sizes or scales) <= 0 or (n.op_type == 'Upsample' and not live_scale and min(scales) < 1):
        raise ValueError('invalid Resize geometry')
    ratios = ([(d, dims[i]) for d, i in zip(sizes, axes)] if sizes else
              [s.as_integer_ratio() for s in scales])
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
        if size == count == 1:
            continue
        if not (live_scale or live_roi):
            bounds = (roi[k], roi[k + len(axes)]) if crop else (0, 1)
            if p == q and bounds == (0, 1) and coord != b'tf_half_pixel_for_nn':
                continue
        if not 1 <= count <= 65535 or size > 65535:
            raise ValueError('invalid Resize Gather extent')
        if live_scale or live_roi:
            scale = emit('Gather', scales, vector([k])) if live_scale else lit(p / q)
            bounds = None
            if crop:
                bounds = [emit('Gather', roi, vector([i])) if live_roi else lit(roi[i])
                          for i in (k, k + len(axes))]
            indices, weights, outside, taps = _live_filter(
                size, count, coord, mode, a, scale, bounds, emit, vector, lit, reduce, quotient)
        else:
            u = _coordinates(coord, size, count, (p, q), bounds)
            outside = (u < 0) | (u > size - 1) if crop else None
            outside = vector(outside.tolist(), T.BOOL) if crop and outside.any() else None
            indices, weights = _filter(u.clip(0, size - 1) if crop else u, size, p / q, mode, a)
            taps = len(indices) // count
            indices = vector(indices.tolist())
            weights = vector(weights.tolist(), T.FLOAT) if weights is not None else None
        # Gather stacks leading batches into a 16-bit image height. Move
        # them behind the selected axis when they do not fit there.
        if math.prod(dims[:pos]) * max(size, count * taps) > 65535:
            x = emit('Transpose', x, perm=[pos] + [i for i in range(rank) if i != pos])
            dims.insert(0, dims.pop(pos))
            order.insert(0, order.pop(pos))
            pos = 0
        x = emit('Gather', x, indices, axis=pos)
        dims[pos] = count
        if weights is None and not crop:
            continue
        # Project onto the last axis so each coefficient row is stored once.
        if pos != rank - 1:
            x = emit('Transpose', x, perm=[i for i in range(rank) if i != pos] + [pos])
            dims.append(dims.pop(pos))
            order.append(order.pop(pos))
        if weights is not None:
            x = emit('Mul', x, weights)
            outer = dims[:-1] if rank < 6 else [math.prod(dims[:-1])]
            x = emit('Reshape', x, vector([*outer, count, taps]))
            x = reduce('ReduceSum', x, [-1], keep=0)
            if rank == 6:
                x = emit('Reshape', x, vector(dims))
        if outside is not None:
            x = emit('Where', outside, lit(a.get('extrapolation_value', 0)), x)
    if order != list(range(rank)):
        x = emit('Transpose', x, perm=[order.index(i) for i in range(rank)])
    return emit('Cast', x, to=t.elem_type) if promote else x


def _compact(width, outer):
    while outer > 65535 and outer % 2 == 0:
        width *= 2
        outer //= 2
    return max(width, outer) <= 65535


def _sample_points(x, sizes, batch, channels, u, count, mode, padding, align,
                   emit, vector, lit, reduce, round_even):
    """Sample channels-last spatial tensor x[batch, *sizes, channels] at pixel coordinates u[batch, count, 1, axes]."""
    from itertools import product

    axes = len(sizes)
    tap_bytes = batch * count * max(4 * channels, 8 * axes)
    capacity = (2**32 - 1) // tap_bytes
    if channels > 65535 or not capacity or batch * channels * math.prod(sizes) * 4 >= 2**32:
        raise ValueError('sampling exceeds the GatherND width or tensor byte count')
    last = vector([d - 1 for d in sizes], T.FLOAT)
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
                weights = _cubic(d, -.75, emit, lit)
        if padding == b'zeros':
            weights = emit('Where', emit('Equal', idx, pos), weights, lit(0))
        if weights is not None:
            samples = emit('Mul', samples, reduce('ReduceProd', weights, [-1]))
        if len(group) > 1:
            samples = reduce('ReduceSum', samples, [-2])
        result = samples if result is None else emit('Add', result, samples)
    return result


def grid_sample(n, a, values, emit, vector, lit, reduce, round_even, version):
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
    result = _sample_points(x, sizes, batch, channels, u, count, mode, padding, align,
                            emit, vector, lit, reduce, round_even)
    result = emit('Reshape', result, vector([batch, *shape[1:-1], channels]))
    emit('Transpose', result, perm=[0, rank - 1, *range(1, rank - 1)], dst=n.output[0])


def deform_conv(n, a, values, emit, vector, lit, reduce, round_even, version):
    if version < 19:
        raise ValueError('DeformConv requires opset 19 or later')
    if not 3 <= len(n.input) <= 5 or len(n.output) != 1 or not n.output[0]:
        raise ValueError('DeformConv requires X, W, offset, optional B and mask, and one output')
    unknown = set(a) - {'dilations', 'group', 'kernel_shape', 'offset_group', 'pads', 'strides'}
    if unknown:
        raise ValueError('unsupported DeformConv attribute')

    x, w, offset = n.input[:3]
    bias = n.input[3] if len(n.input) > 3 and n.input[3] else ''
    mask = n.input[4] if len(n.input) > 4 and n.input[4] else ''
    y = n.output[0]

    def dims(name):
        t = values.get(name)
        if t is None or t.elem_type != T.FLOAT or not t.HasField('shape'):
            raise ValueError(f'DeformConv requires inferred FP32 shape for {name!r}')
        extents = [d.dim_value for d in t.shape.dim]
        if any(d <= 0 for d in extents):
            raise ValueError(f'DeformConv requires positive static extents for {name!r}')
        return extents

    xs, ws, os, ys = dims(x), dims(w), dims(offset), dims(y)
    if len(xs) != 4 or len(ws) != 4 or len(os) != 4 or len(ys) != 4:
        raise ValueError('DeformConv requires 4-D NCHW tensors')
    batch, channels, height, width = xs
    outputs, c_group, kh, kw = ws
    group = a.get('group', 1)
    offset_group = a.get('offset_group', 1)
    strides = list(a.get('strides', [1, 1]))
    dilations = list(a.get('dilations', [1, 1]))
    pads = list(a.get('pads', [0, 0, 0, 0]))
    kernel = list(a.get('kernel_shape', [kh, kw]))
    if (group <= 0 or offset_group <= 0 or channels % group or outputs % group
            or channels % offset_group or c_group != channels // group
            or kernel != [kh, kw] or len(strides) != 2 or min(strides) <= 0
            or len(dilations) != 2 or min(dilations) <= 0
            or len(pads) != 4 or min(pads) < 0):
        raise ValueError('invalid DeformConv geometry or grouping')
    sh, sw = strides
    dh, dw = dilations
    pt, pl, pb, pr = pads
    oh = (height + pt + pb - (dh * (kh - 1) + 1)) // sh + 1
    ow = (width + pl + pr - (dw * (kw - 1) + 1)) // sw + 1
    k, pos = kh * kw, oh * ow
    if (oh <= 0 or ow <= 0 or ys != [batch, outputs, oh, ow]
            or os != [batch, offset_group * 2 * k, oh, ow]):
        raise ValueError('inconsistent DeformConv offset or output dimensions')
    if bias and dims(bias) != [outputs]:
        raise ValueError('DeformConv needs one bias per output channel')
    if mask and dims(mask) != [batch, offset_group * k, oh, ow]:
        raise ValueError('inconsistent DeformConv modulation mask dimensions')

    c_og = channels // offset_group
    og_batch = batch * offset_group
    count = pos * k
    if max(batch * channels * height * width, outputs * c_group * k,
           og_batch * 2 * count, batch * channels * count, batch * outputs * pos) >= 2**30:
        raise ValueError('DeformConv exceeds the addressable FP32 tensor size')

    # Reorder offsets from [N, offset_group * k * 2, oH, oW] to [N * offset_group, oH * oW, k, 2]
    # with (delta_h, delta_w) last so sampling shares X's native (H, W) order.
    off = emit('Reshape', offset, vector([og_batch, 2 * k, pos]))
    off = emit('Transpose', off, perm=[0, 2, 1])
    off = emit('Reshape', off, vector([og_batch, pos, k, 2]))

    # Build base pixel coordinates from 1-D vectors so large spatial grids stay compact in the NBG.
    tap = vector([v for i in range(kh) for j in range(kw) for v in (i * dh - pt, j * dw - pl)], T.FLOAT)
    base_const = False
    if pos == 1:
        if k == 1 and pt == 0 and pl == 0:
            base = None
        else:
            base = emit('Reshape', tap, vector([1, k, 2]))
            base_const = True
    else:
        if oh == 1:
            pos_w = vector([v for j in range(ow) for v in (0.0, j * sw)], T.FLOAT)
            origin = emit('Reshape', pos_w, vector([ow, 2]))
            origin_const = True
        elif ow == 1:
            pos_h = vector([v for i in range(oh) for v in (i * sh, 0.0)], T.FLOAT)
            origin = emit('Reshape', pos_h, vector([oh, 2]))
            origin_const = True
        else:
            pos_h = vector([v for i in range(oh) for v in (i * sh, 0.0)], T.FLOAT)
            pos_w = vector([v for j in range(ow) for v in (0.0, j * sw)], T.FLOAT)
            ph = emit('Expand', emit('Reshape', pos_h, vector([oh, 1, 2])), vector([oh, ow, 2]))
            pw = emit('Reshape', pos_w, vector([1, ow, 2]) if not _compact(2 * ow, oh) else vector([ow, 2]))
            if not _compact(2 * ow, oh):
                pw = emit('Expand', pw, vector([oh, ow, 2]))
            origin = emit('Reshape', emit('Add', ph, pw), vector([pos, 2]))
            origin_const = False
        if k == 1:
            base = emit('Reshape', origin if pt == 0 and pl == 0 else emit('Add', origin, tap), vector([pos, 1, 2]))
            base_const = origin_const
        else:
            pe = emit('Expand', emit('Reshape', origin, vector([pos, 1, 2])), vector([pos, k, 2]))
            tp = emit('Reshape', tap, vector([1, k, 2]) if not _compact(2 * k, pos) else vector([k, 2]))
            if not _compact(2 * k, pos):
                tp = emit('Expand', tp, vector([pos, k, 2]))
            base = emit('Add', pe, tp)
    if base is not None:
        if base_const and not _compact(2 * count, og_batch):
            base = emit('Expand', base, vector([og_batch, pos, k, 2]))
        off = emit('Add', off, base)
    u = emit('Reshape', off, vector([og_batch, count, 1, 2]))

    # Stage 1: sample input channels grouped by offset_group via shared GatherND bilinear kernel.
    x_sp = emit('Reshape', x, vector([og_batch, c_og, height, width]))
    x_sp = emit('Transpose', x_sp, perm=[0, 2, 3, 1])
    samples = _sample_points(x_sp, [height, width], og_batch, c_og, u, count,
                             b'linear', b'zeros', 0, emit, vector, lit, reduce, round_even)
    if mask:
        m = emit('Reshape', mask, vector([og_batch, k, pos]))
        m = emit('Transpose', m, perm=[0, 2, 1])
        m = emit('Reshape', m, vector([og_batch, count, 1, 1]))
        samples = emit('Mul', samples, m)

    # Stage 2: regroup sampled taps by channel group and apply grouped MatMul + optional bias.
    oc_group = outputs // group
    inner = c_group * k
    if offset_group == 1 and group == 1:
        # samples is already [N * pos, k * C]; align W to [k * C, oC].
        samples = emit('Reshape', samples, vector([batch * pos, inner]))
        wt = emit('Transpose', emit('Reshape', w, vector([outputs, channels, k])), perm=[2, 1, 0])
        wt = emit('Reshape', wt, vector([inner, outputs]))
    elif offset_group == group:
        # Both groupings coincide: samples[N, G, pos, k, c_g] -> [G, N * pos, k * c_g].
        if batch > 1:
            samples = emit('Reshape', samples, vector([batch, group, count, c_group]))
            samples = emit('Transpose', samples, perm=[1, 0, 2, 3])
        samples = emit('Reshape', samples, vector([group, batch * pos, inner]))
        wt = emit('Transpose', emit('Reshape', w, vector([group, oc_group, c_group, k])), perm=[0, 3, 2, 1])
        wt = emit('Reshape', wt, vector([group, inner, oc_group]))
    elif offset_group == 1:
        # One offset group feeds multiple channel groups: [N, pos, k, G, c_g] -> [G, N * pos, k * c_g].
        samples = emit('Reshape', samples, vector([batch, pos, k, group, c_group]))
        samples = emit('Transpose', samples, perm=[3, 0, 1, 2, 4])
        samples = emit('Reshape', samples, vector([group, batch * pos, inner]))
        wt = emit('Transpose', emit('Reshape', w, vector([group, oc_group, c_group, k])), perm=[0, 3, 2, 1])
        wt = emit('Reshape', wt, vector([group, inner, oc_group]))
    else:
        # Arbitrary offset_group != group: merge (og, c_og) back into C before partitioning by group.
        samples = emit('Reshape', samples, vector([batch, offset_group, pos, k, c_og]))
        samples = emit('Transpose', samples, perm=[0, 2, 1, 4, 3])
        if group == 1:
            samples = emit('Reshape', samples, vector([batch * pos, inner]))
            wt = emit('Transpose', emit('Reshape', w, vector([outputs, inner])), perm=[1, 0])
        else:
            samples = emit('Reshape', samples, vector([batch * pos, group, inner]))
            samples = emit('Transpose', samples, perm=[1, 0, 2])
            wt = emit('Transpose', emit('Reshape', w, vector([group, oc_group, inner])), perm=[0, 2, 1])

    out = emit('MatMul', samples, wt)
    if group > 1:
        out = emit('Reshape', emit('Transpose', out, perm=[1, 0, 2]), vector([batch * pos, outputs]))
    if bias:
        out = emit('Add', out, bias)
    out = emit('Transpose', emit('Reshape', out, vector([batch, pos, outputs])), perm=[0, 2, 1])
    emit('Reshape', out, vector(ys), dst=y)


def roi_align(n, a, values, emit, vector, lit, reduce, version):
    """Lower FP32 ONNX RoiAlign for a positive fixed sampling_ratio."""
    if version < 10:
        raise ValueError('RoiAlign requires opset 10 or later')
    if len(n.input) != 3 or any(not v for v in n.input) or len(n.output) != 1 or not n.output[0]:
        raise ValueError('RoiAlign requires X, rois, batch_indices and one output')
    allowed = {'mode', 'output_height', 'output_width', 'sampling_ratio', 'spatial_scale'}
    if version >= 16:
        allowed.add('coordinate_transformation_mode')
    if set(a) - allowed:
        raise ValueError('unsupported RoiAlign attribute')

    mode = a.get('mode', b'avg')
    oh = a.get('output_height', 1)
    ow = a.get('output_width', 1)
    ratio = a.get('sampling_ratio', 0)
    scale = a.get('spatial_scale', 1.0)
    coord_mode = a.get('coordinate_transformation_mode', b'half_pixel') if version >= 16 else b'output_half_pixel'
    if mode not in (b'avg', b'max'):
        raise ValueError('unsupported RoiAlign mode')
    if oh <= 0 or ow <= 0:
        raise ValueError('RoiAlign requires positive output_height and output_width')
    if ratio <= 0:
        raise ValueError('RoiAlign requires a positive fixed sampling_ratio')
    if not math.isfinite(scale) or scale <= 0:
        raise ValueError('RoiAlign requires a finite positive spatial_scale')
    if coord_mode not in (b'half_pixel', b'output_half_pixel'):
        raise ValueError('unsupported RoiAlign coordinate_transformation_mode')

    x, rois, batch_indices = n.input
    y = n.output[0]

    def dims(name, dtype):
        t = values.get(name)
        if t is None or t.elem_type != dtype or not t.HasField('shape'):
            raise ValueError(f'RoiAlign requires inferred shape and type for {name!r}')
        extents = [d.dim_value for d in t.shape.dim]
        if any(d <= 0 for d in extents):
            raise ValueError(f'RoiAlign requires positive static extents for {name!r}')
        return extents

    xs = dims(x, T.FLOAT)
    rs = dims(rois, T.FLOAT)
    bs = dims(batch_indices, T.INT64)
    ys = dims(y, T.FLOAT)
    if len(xs) != 4 or len(rs) != 2 or rs[1] != 4 or bs != [rs[0]]:
        raise ValueError('RoiAlign expects NCHW X, [R,4] rois and [R] INT64 batch_indices')
    batch, channels, height, width = xs
    num_rois = rs[0]
    if ys != [num_rois, channels, oh, ow]:
        raise ValueError('inconsistent RoiAlign output dimensions')

    sh, sw = oh * ratio, ow * ratio
    points = sh * sw
    if (channels > 65535 or sh > 65535 or sw > 65535
            or max(batch * height * width * channels,
                   num_rois * points * channels, num_rois * 4) >= 2**30):
        raise ValueError('RoiAlign exceeds Gather width or addressable tensor size')

    # Scale ROI bounds once; half_pixel shifts by -0.5 with unclamped extent,
    # while legacy / output_half_pixel keep unshifted bounds with extent >= 1.
    scaled = rois if scale == 1.0 else emit('Mul', rois, lit(scale))
    if coord_mode == b'half_pixel':
        scaled = emit('Sub', scaled, lit(.5))

    def col(k):
        return emit('Slice', scaled, vector([k]), vector([k + 1]), vector([1]))

    x1, y1, x2, y2 = (col(k) for k in range(4))
    roi_w = emit('Sub', x2, x1)
    roi_h = emit('Sub', y2, y1)
    if coord_mode != b'half_pixel':
        roi_w = emit('Max', roi_w, lit(1))
        roi_h = emit('Max', roi_h, lit(1))

    def axis_terms(start, extent, count, size):
        # Evaluate r sample centers per bin along one spatial axis.
        ramp = vector([(j + 0.5) / count for j in range(count)], T.FLOAT)
        if not _compact(count, num_rois):
            ramp = emit('Expand', emit('Reshape', ramp, vector([1, count])), vector([num_rois, count]))
        u = emit('Add', start, emit('Mul', extent, ramp))
        # Points outside [-1, size] contribute zero; points in [-1, 0] or [size - 1, size] clamp.
        outside = emit('Or', emit('Less', u, lit(-1)), emit('Less', lit(size), u))
        clamped = emit('Min', emit('Max', u, lit(0)), lit(size - 1))
        low_f = emit('Floor', clamped)
        low_i = emit('Cast', low_f, to=T.INT32)
        if size > 1:
            high_i = emit('Min', emit('Add', low_i, lit(1, T.INT32)), lit(size - 1, T.INT32))
        else:
            high_i = low_i
        frac = emit('Sub', clamped, low_f)
        w_low = emit('Where', outside, lit(0), emit('Sub', lit(1), frac))
        w_high = emit('Where', outside, lit(0), frac)
        return (low_i, high_i), (w_low, w_high)

    y_inds, y_weights = axis_terms(y1, roi_h, sh, height)
    x_inds, x_weights = axis_terms(x1, roi_w, sw, width)

    # Gather directly from one flattened [N * H * W, C] view of X without copying features per ROI.
    b = emit('Reshape', emit('Cast', batch_indices, to=T.INT32), vector([num_rois, 1]))
    b_off = emit('Mul', b, lit(height * width, T.INT32)) if height * width > 1 else b

    def row_index(yi):
        row = emit('Add', b_off, emit('Mul', yi, lit(width, T.INT32)) if width > 1 else yi)
        return emit('Reshape', row, vector([num_rois, sh, 1]))

    y_idx = [row_index(y_inds[0])]
    y_idx.append(y_idx[0] if height == 1 else row_index(y_inds[1]))
    x_idx = [emit('Reshape', x_inds[0], vector([num_rois, 1, sw]))]
    x_idx.append(x_idx[0] if width == 1 else emit('Reshape', x_inds[1], vector([num_rois, 1, sw])))
    wy = [emit('Reshape', w, vector([num_rois, sh, 1])) for w in y_weights]
    wx = [emit('Reshape', w, vector([num_rois, 1, sw])) for w in x_weights]

    x_flat = emit('Reshape', emit('Transpose', x, perm=[0, 2, 3, 1]), vector([batch * height * width, channels]))
    flat_points = vector([num_rois * points])
    flat_weights = vector([num_rois * points, 1])

    # Accumulate the four bilinear corners one tap at a time: sum for avg,
    # and elementwise max of the four weighted terms for ONNX RoiAlign max.
    acc = None
    for ty in (0, 1):
        for tx in (0, 1):
            idx = emit('Reshape', emit('Add', y_idx[ty], x_idx[tx]), flat_points)
            samples = emit('Gather', x_flat, idx, axis=0)
            w = emit('Reshape', emit('Mul', wy[ty], wx[tx]), flat_weights)
            term = emit('Mul', samples, w)
            if acc is None:
                acc = term
            else:
                acc = emit('Add' if mode == b'avg' else 'Max', acc, term)

    if ratio > 1:
        acc = emit('Reshape', acc, vector([num_rois, oh, ratio, ow, ratio, channels]))
        op = 'ReduceSum' if mode == b'avg' else 'ReduceMax'
        acc = reduce(op, acc, [2], keep=0)
        acc = reduce(op, acc, [3], keep=0)
        if mode == b'avg':
            acc = emit('Mul', acc, lit(1.0 / (ratio * ratio)))
    else:
        acc = emit('Reshape', acc, vector([num_rois, oh, ow, channels]))
    emit('Transpose', acc, perm=[0, 3, 1, 2], dst=y)


def affine_grid(n, a, values, constants, emit, vector, lit):
    """Lower ONNX AffineGrid (2D/3D) separably by broadcasting one 1-D ramp per axis."""
    if len(n.input) != 2 or not n.input[0] or not n.input[1] or len(n.output) != 1 or not n.output[0]:
        raise ValueError('AffineGrid requires theta, size and one grid output')
    align = a.get('align_corners', 0)
    if align not in (0, 1):
        raise ValueError('AffineGrid requires binary align_corners')
    theta, size_name = n.input
    t = values.get(theta)
    if t is None or t.elem_type != T.FLOAT or not t.HasField('shape'):
        raise ValueError('AffineGrid requires floating-point theta with fixed shape')
    t_dims = [d.dim_value for d in t.shape.dim]
    if (len(t_dims) != 3 or t_dims[0] <= 0 or t_dims[1] not in (2, 3)
            or t_dims[2] != t_dims[1] + 1):
        raise ValueError('AffineGrid requires theta of shape [N, 2, 3] or [N, 3, 4]')
    batch, axes = t_dims[0], t_dims[1]

    out = values.get(n.output[0])
    if out is not None and out.elem_type and out.elem_type != T.FLOAT:
        raise ValueError('AffineGrid requires floating-point output')
    out_shape = out.shape.dim if out is not None and out.HasField('shape') else None
    if out_shape is not None and len(out_shape) != axes + 2:
        raise ValueError('AffineGrid output rank disagrees with theta')

    if size_name in constants:
        v = constants[size_name]
        if (v.data_location or v.external_data or v.HasField('segment')
                or v.data_type != T.INT64 or list(v.dims) != [axes + 2]):
            raise ValueError('AffineGrid size must be an inline INT64 vector [N, C, ...]')
        size = numpy_helper.to_array(v).tolist()
        if size[0] != batch or min(size) <= 0:
            raise ValueError('invalid AffineGrid size dimensions')
        spatial = size[2:]
        if out_shape is not None and any(
                d.HasField('dim_value') and d.dim_value != expected
                for d, expected in zip(out_shape, [batch, *spatial, axes])):
            raise ValueError('AffineGrid output shape disagrees with constant size')
    else:
        # Runtime size is an input-shape contract fixed by the declared output shape;
        # callers must supply tensors matching the compiled extents.
        sv = values.get(size_name)
        if (sv is None or sv.elem_type != T.INT64 or not sv.HasField('shape')
                or len(sv.shape.dim) != 1 or not sv.shape.dim[0].HasField('dim_value')
                or sv.shape.dim[0].dim_value != axes + 2):
            raise ValueError('AffineGrid size must be an INT64 vector matching theta rank')
        out_dims = ([d.dim_value for d in out_shape]
                    if out_shape is not None and all(d.HasField('dim_value') for d in out_shape) else None)
        if out_dims is None or out_dims[0] != batch or out_dims[-1] != axes or min(out_dims) <= 0:
            raise ValueError('AffineGrid with runtime size requires fixed positive output dimensions')
        spatial = out_dims[1:-1]

    grid_dims = [batch, *spatial, axes]
    if math.prod(grid_dims) * 4 >= 2**32:
        raise ValueError('AffineGrid exceeds the tensor address limit')

    def col(k):
        return emit('Slice', theta, vector([k]), vector([k + 1]), vector([2]))

    def ramp(length):
        denom = length - 1 if align else length
        if length <= 65535:
            vals = ((2 * np.arange(length, dtype=np.float64) - (length - 1)) / denom).astype(np.float32)
            return vector(vals.tolist(), T.FLOAT)
        # Generate 0..length-1 on device to keep host memory O(1) for wide axes.
        ones = emit('Expand', vector([1], T.INT32), vector([length]))
        idx = emit('Cast', emit('CumSum', ones, lit(0, T.INT32), exclusive=1), to=T.FLOAT)
        centered = emit('Sub', emit('Mul', idx, lit(2)), lit(length - 1))
        return emit('Div', centered, lit(denom))

    # Theta columns 0..axes-1 multiply normalized coordinates (x, y[, z]),
    # corresponding to spatial dimensions in reverse order (W, H[, D]).
    # Singleton spatial axes have base coordinate 0 regardless of align_corners.
    bias = col(axes)
    active = [(axes - 1 - j, j, size) for j, size in enumerate(spatial) if size > 1]
    if not active:
        emit('Reshape', bias, vector(grid_dims), dst=n.output[0])
        return
    # Add bias to the shortest active axis and pair the two shortest first in 3-D
    # to minimize intermediate tensor size.
    active.sort(key=lambda item: item[2])

    terms = []
    for i, (k, axis, length) in enumerate(active):
        term = emit('Mul', col(k), ramp(length))
        if i == 0:
            term = emit('Add', term, bias)
        term = emit('Transpose', term, perm=[0, 2, 1])
        view = [batch] + [length if j == axis else 1 for j in range(axes)] + [axes]
        final = len(active) == 1
        terms.append(emit('Reshape', term, vector(view), dst=n.output[0] if final else None))
    if len(terms) == 1:
        return
    acc = terms[0]
    for term in terms[1:-1]:
        acc = emit('Add', acc, term)
    emit('Add', acc, terms[-1], dst=n.output[0])
