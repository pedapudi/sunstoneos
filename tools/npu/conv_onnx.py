"""Quantize checked ONNX convolutions, including private ReLU and MaxPool stages."""

from collections import Counter

import numpy as np
from onnx import TensorProto, helper, numpy_helper

from quantize import _array, q31


def _affine(values):
    lo = float(values.min(initial=0))
    hi = float(values.max(initial=0))
    scale = np.float32((hi - lo) / 255)
    if not np.isfinite(scale) or scale <= 0:
        raise ValueError('Conv calibration requires a finite nonzero range for each tensor')
    # Use the stored binary32 scale, but round the zero point directly
    # to an integer. Rounding the quotient to binary32 can create a tie.
    return scale, min(255, round(-lo / float(scale)))


def _padding(attrs, shape, kernel, strides):
    mode = attrs.pop('auto_pad', b'NOTSET')
    if mode == b'NOTSET':
        return attrs.pop('pads', [0]*(2*len(shape)))
    if mode == b'VALID':
        return [0]*(2*len(shape))
    if mode not in (b'SAME_UPPER', b'SAME_LOWER'):
        raise ValueError('unknown Conv padding mode')
    # SAME produces ceil(input / stride) windows. Put an odd extra
    # pixel at the end for UPPER or at the beginning for LOWER.
    total = [max(0, ((d-1) // s)*s + k - d) for d, k, s in zip(shape, kernel, strides)]
    before = [(n + (mode == b'SAME_LOWER')) // 2 for n in total]
    return before + [n - b for n, b in zip(total, before)]


def q31_rounding(node, dtype):
    rounding = [p.value for p in node.metadata_props if p.key == 'sunstone.rounding']
    if rounding and (dtype not in (TensorProto.INT8, TensorProto.UINT8) or rounding != ['q31']):
        raise ValueError('expected Q31 rounding on supported byte inputs')
    return bool(rounding)


def _window(node, dims, kernel):
    attrs = {a.name: helper.get_attribute_value(a) for a in node.attribute}
    strides = attrs.pop('strides', [1, 1])
    dilation = attrs.pop('dilations', [1, 1])
    if (len(dims) != 4 or dims[0] != 1 or len(kernel.dims) != 4
            or len(strides) != 2 or len(dilation) != 2 or min(*strides, *dilation) < 1):
        raise ValueError('expected one NCHW image and positive 2D filter steps')
    _, c, h, w = dims
    out, planes, kh, kw = kernel.dims
    sy, sx = strides
    dy, dx = dilation
    extents = [(kh-1)*dy+1, (kw-1)*dx+1]
    pads = _padding(attrs, (h, w), extents, strides)
    if (len(pads) != 4 or min(pads) < 0 or min(c,h,w,out,kh,kw) < 1
            or attrs.pop('kernel_shape', [kh, kw]) != [kh, kw]):
        raise ValueError('invalid convolution kernel or padding')
    direct = (kh == kw and kh in (1, 3, 5, 7) and sy == sx and sy <= 2
              and dx == dy == 1 and max(pads) <= kh//2)
    return attrs, strides, dilation, pads, extents, direct


_I32_MIN, _I32_MAX = -(1 << 31), (1 << 31) - 1
_WIN_STEP = 65535
_VIP_SRAM_WORK = (512 - 96) * 1024


def _pad_arg(pads):
    return str(pads[0]) if len(set(pads)) == 1 else ','.join(map(str, pads))


def _q31_factors(xs, scales, ys, signed=False):
    # LiteRT's legacy UINT8 multiplier rounds the scale product to
    # binary32. Signed filters multiply in double. Both divide in double.
    precision = np.float64 if signed else np.float32
    products = precision(xs) * np.asarray(scales, dtype=precision)
    return [q31(float(product) / ys) for product in products]


def _dot_bounds(weights, wz, lo, hi):
    """Exact extrema of each centered filter for input codes in [lo, hi]."""
    dw = weights.reshape(len(weights), -1).astype(np.int16) - np.asarray(wz, dtype=np.int16).reshape(-1, 1)
    pos = np.maximum(dw, 0).sum(axis=1, dtype=np.int64)
    neg = dw.sum(axis=1, dtype=np.int64) - pos
    return pos * lo + neg * hi, pos * hi + neg * lo


def _qlinear_window(node, params, x):
    kernel = params.get(node.input[3])
    if kernel is None or not all(name in params for name in node.input[1:3]):
        raise ValueError('expected constant filters, input scale and zero point')
    dims = [d.dim_value for d in x.shape.dim]
    attrs, strides, dilation, pads, extents, direct = _window(node, dims, kernel)
    oh, ow = (1 + (d + a + b - k) // s
              for d, a, b, k, s in zip(dims[2:], pads, pads[2:], extents, strides))
    return kernel, dims, attrs, strides, dilation, pads, direct, oh, ow


def _q31_bounds(mult, shift, yz, dom_lo, dom_hi):
    """Return active [a_min, a_max] (or None for constant output) and window count for one channel."""
    if (not 0 <= mult <= _I32_MAX or not -31 <= shift <= 0 or not 0 <= yz <= 255
            or dom_lo < _I32_MIN or dom_hi > _I32_MAX or dom_lo > dom_hi):
        return None
    right = -shift

    def quant(a):
        h = (a * mult + (1 << 30)) >> 31
        if not right:
            return h
        mag = (abs(h) + (1 << (right - 1))) >> right
        return -mag if h < 0 else mag

    q_lo, q_hi = (0, 0) if not mult else (quant(dom_lo), quant(dom_hi))
    t_lo, t_hi = -yz, 255 - yz
    if not mult or q_lo == q_hi or t_lo >= q_hi or t_hi <= q_lo:
        return None, 1
    if t_lo < q_lo:
        a_min = dom_lo
    else:
        h_lo = t_lo if not right else (t_lo << right) + (1 << (right - 1)) - (t_lo >= 0)
        a_min = ((h_lo << 31) + ((1 << 30) - 1)) // mult
    if t_hi > q_hi:
        a_max = dom_hi
    else:
        h_hi = t_hi if not right else (t_hi << right) - (1 << (right - 1)) + (t_hi <= 0)
        a_max = -(-((h_hi << 31) - (1 << 30)) // mult)
    return (a_min, a_max), (a_max - a_min + _WIN_STEP - 1) // _WIN_STEP


def _q31_left(active, dom_lo, dom_hi, windows):
    """Choose leftmost preserved accumulator L for `windows` contiguous INT16 windows, or None."""
    width = windows * _WIN_STEP
    if active is None:
        # Constant output on [dom_lo, dom_hi]: any [L, L + width] overlapping [dom_lo, dom_hi] is exact.
        w_lo, w_hi = dom_lo - width, dom_hi
    else:
        a_min, a_max = active
        w_lo, w_hi = a_max - width, a_min
    # Tight domain bounds cover both bias (all-xz image) and hardware-corrected bias (all-128 image).
    # Keeping [L, L + width] inside signed int32 also bounds K = L + 32768*B and K + sum(s_j).
    l_lo = max(_I32_MIN, w_lo, dom_hi - _I32_MAX - 32768)
    l_hi = min(_I32_MAX - width, w_hi, dom_lo - _I32_MIN - width + 32767)
    if l_lo > l_hi:
        return None
    return max(l_lo, min(l_hi, -((width + 1) // 2)))


def wide_conv(graph):
    """Lower a directly representable Q31 UINT8 QLinearConv to conv-acc + requant-u8
    using B contiguous centered signed 16-bit windows per output channel.
    """
    if (len(graph.node) != 1 or graph.node[0].op_type != 'QLinearConv'
            or len(graph.input) != 1 or len(graph.output) != 1):
        return None
    node = graph.node[0]
    x = graph.input[0].type.tensor_type
    y = graph.output[0].type.tensor_type
    if x.elem_type != TensorProto.UINT8 or y.elem_type != TensorProto.UINT8:
        return None
    if not q31_rounding(node, x.elem_type):
        return None
    params = {t.name: t for t in graph.initializer}
    if (len(node.input) not in (8, 9) or node.input[0] != graph.input[0].name
            or list(node.output) != [graph.output[0].name]
            or any(not name or name not in params for name in node.input[1:8])
            or {name for name in node.input[1:] if name} != params.keys()):
        raise ValueError('each Conv requires one image, constant weights, optional bias and one output')
    offset = params[node.input[8]] if len(node.input) == 9 and node.input[8] else None
    kernel, dims, attrs, strides, _, pads, direct, oh, ow = _qlinear_window(node, params, x)
    if any(t.data_location or t.external_data or t.HasField('segment')
           for t in (kernel, *([offset] if offset is not None else ()))):
        raise ValueError('expected inline Conv weights and bias')
    _, c, h, w = dims
    out, planes, kh, kw = kernel.dims
    sy, _ = strides
    groups = attrs.pop('group', 1)
    if attrs:
        raise ValueError('unexpected Conv attributes for this topology')
    if not direct or groups != 1:
        return None
    out_dims = [d.dim_value for d in y.shape.dim]
    if (min(oh, ow) <= 0 or planes != c or out_dims != [1, out, oh, ow]
            or (offset is not None and tuple(offset.dims) != (out,))):
        raise ValueError('expected one NCHW image, square OIHW weights and one bias per output channel')
    if (c >= 16384 or out >= 16384 or w >= 8192 or h >= 8192
            or ow * sy >= 8192 or oh * sy >= 8192
            or w * h * c >= 1 << 32 or 2 * ow * oh * out >= 1 << 32):
        return None
    (xs, xz, _, wz, ys, yz), scales = _qlinear(node, params, TensorProto.UINT8, out)
    factors = _q31_factors(xs, scales, ys, signed=False)
    if any(shift > 0 for _, shift in factors):
        return None
    weights = numpy_helper.to_array(kernel)
    bias = (numpy_helper.to_array(offset) if offset is not None
            else np.zeros(out, dtype=np.int32))
    dot_min, dot_max = _dot_bounds(weights, wz, -xz, 255 - xz)
    specs = []
    windows = 1
    for o, (mult, shift) in enumerate(factors):
        lo = int(bias[o]) + int(dot_min[o])
        hi = int(bias[o]) + int(dot_max[o])
        spec = _q31_bounds(mult, shift, yz, lo, hi)
        if spec is None:
            return None
        active, need = spec
        specs.append((active, lo, hi))
        windows = max(need, windows)
    taps = c * kh * kw
    if windows * out >= 16384 or 2 * windows * out * oh * ow >= 1 << 32:
        return None
    if windows > 1:
        # Prefer the exact dot shader when storing the intermediate costs
        # more bytes than reading the taps. Budget one extra filter copy
        # for streamed weights, or one working SRAM for smaller filters.
        extra = (windows - 1) * out * taps
        if 2 * windows > taps or extra > max(out * taps, _VIP_SRAM_WORK):
            return None
    shifted_bias = np.empty((out, windows), dtype='<i4')
    rows = np.zeros((out, 4), dtype='<i4')
    for o, ((mult, shift), (active, lo, hi)) in enumerate(zip(factors, specs)):
        left = _q31_left(active, lo, hi, windows)
        if left is None:
            return None
        b = int(bias[o])
        for j in range(windows):
            shifted_bias[o, j] = b - (left + 32768 + j * _WIN_STEP)
        rows[o, 0] = mult
        rows[o, 1] = shift
        rows[o, 2] = left + 32768 * windows
    weights_rep = weights if windows == 1 else np.repeat(weights, windows, axis=0)
    cmd1 = ['compile', 'conv-acc', str(w), str(h), str(c), str(windows * out),
            format(xs, '.9g'), str(xz), '1', str(wz), '1', '0', str(kh), _pad_arg(pads), str(sy)]
    data1 = weights_rep.tobytes() + shifted_bias.tobytes()
    cmd2 = ['compile', 'requant-u8', str(ow), str(oh), str(out), format(ys, '.9g'), str(yz)]
    if windows > 1:
        cmd2.append(str(windows))
    data2 = rows.tobytes()
    return (cmd1, data1), (cmd2, data2)


def lower_windows(graph):
    """Expose one packed input per filter tap before a single dot product.
    Preserve the direct NN path when its spatial fields can express the read.
    Only the private fragment changes. Weight scales and biases stay put.
    """
    node = graph.node[0]
    if node.op_type != 'QLinearConv' or len(graph.input) != 1:
        return []
    params = {t.name: t for t in graph.initializer}
    x = graph.input[0].type.tensor_type
    kernel, dims, attrs, strides, dilation, pads, direct, oh, ow = _qlinear_window(node, params, x)
    _, c, h, w = dims
    out, planes, kh, kw = kernel.dims
    sy, sx = strides
    dy, dx = dilation
    exact = q31_rounding(node, x.elem_type)
    if not exact and direct:
        return []
    groups = attrs.pop('group', 1)
    if groups != 1 and not (exact and groups == c == out):
        raise ValueError('gathered filters require ungrouped or Q31 depthwise convolution')
    if (attrs or c != groups * planes
            or kernel.data_location or kernel.external_data or kernel.HasField('segment')
            or not _codes_fit(kernel, x.elem_type)
            or x.elem_type not in (TensorProto.INT8, TensorProto.UINT8)):
        raise ValueError('gathered filters need byte weights in OIHW order')
    if min(oh, ow) <= 0:
        raise ValueError('empty convolution window')
    scale, zero = scalar_affine(params[node.input[1]], params[node.input[2]], x.elem_type)
    # Each direct 3x3 load reads four adjacent bytes, even for a padded edge.
    if (exact and x.elem_type == TensorProto.INT8 and groups == c == out
            and kh == kw == 3 and dx == dy == 1 and sx == sy <= 2
            and max(pads) <= 1 and w >= 4 and max(w, h, c) <= 65535):
        return []
    # Direct 5x5 depthwise reads unpadded images. Pre-pad once when needed.
    if (exact and x.elem_type == TensorProto.INT8 and groups == c == out
            and kh == kw == 5 and dx == dy == 1 and sx == sy <= 2):
        need_h, need_w = (oh - 1) * sy + 5, (ow - 1) * sx + 5
        reuse = not (pads[0] or pads[1]) and h >= need_h and w >= need_w and max(w, h) <= 65535
        ph, pw = (h, w) if reuse else (need_h, need_w)
        if max(pw, ph, c) <= 65535 and max(w * h, pw * ph) * c < 2**32:
            for i in range(len(node.attribute) - 1, -1, -1):
                if node.attribute[i].name in ('pads', 'auto_pad'):
                    del node.attribute[i]
            if reuse:
                return []
            graph.input[0].CopyFrom(helper.make_tensor_value_info(
                node.input[0], x.elem_type, [1, c, ph, pw]))
            window = (w, h, c, pw, ph, 1, 1, 1, 1, pads[1], pads[0])
            return [['compile', 'windows-i8', *map(str, window),
                     format(scale, '.9g'), str(zero), str(zero)]]
    commands = []
    if kh != 1 or kw != 1 or sx != 1 or sy != 1 or any(pads):
        cmd = 'windows-i8' if x.elem_type == TensorProto.INT8 else 'windows-u8'
        window = (w, h, c, ow, oh, kw, kh, sx, sy, pads[1], pads[0])
        commands.append(['compile', cmd, *map(str, window), format(scale, '.9g'), str(zero),
                         str(zero), str(dx), str(dy)])
    # The gather writes KY, KX, C planes. For depthwise filters each
    # channel belongs to a different group and moves with the pixels.
    taps = kh*kw*planes
    src = [1, groups*taps, oh, ow]
    cols = groups*oh*ow
    if exact and taps > 1 and cols > 1:
        cmd = 'transpose-i8' if x.elem_type == TensorProto.INT8 else 'transpose-u8'
        commands.append(['compile', cmd, format(scale, '.9g'), str(zero),
                         str(cols), '4', *map(str, src + [groups, oh, ow, taps])])
    # Keep a logical NCHW pointwise convolution for ONNX validation.
    if kh != 1 or kw != 1:
        weights = numpy_helper.to_array(kernel).transpose(0, 2, 3, 1)
        kernel.CopyFrom(numpy_helper.from_array(weights.reshape(out, taps, 1, 1), kernel.name))
    del node.attribute[:]
    if groups != 1:
        node.attribute.append(helper.make_attribute('group', groups))
    graph.input[0].CopyFrom(helper.make_tensor_value_info(node.input[0], x.elem_type, src))
    return commands


def _forward(images, weights, bias, relu, stride, pads):
    if any(pads):
        images = np.pad(images, ((0, 0), (0, 0), tuple(pads[::2]), tuple(pads[1::2])))
    patches = np.lib.stride_tricks.sliding_window_view(images, weights.shape[2:], axis=(2, 3))
    patches = patches[:, :, ::stride, ::stride]
    # Fix the float32 reduction order across host BLAS implementations.
    batch, channels, height, width = patches.shape[:4]
    result = np.zeros((batch, len(weights), height, width), dtype=np.float32)
    with np.errstate(over='raise', invalid='raise'):
        for y, x, c in np.ndindex(*weights.shape[2:], weights.shape[1]):
            source = patches[:, :, :, :, y, x] if weights.shape[1] != channels else patches[:, None, c, :, :, y, x]
            result += source * weights[:, c, y, x, None, None]
        result += bias[:, None, None]
    return np.maximum(result, 0) if relu else result


def _codes_fit(tensor, dtype):
    # ONNX narrows typed int32_data modulo 256 when converting it to an array.
    lo, hi = (-128, 127) if dtype == TensorProto.INT8 else (0, 255)
    return tensor.data_type == dtype and all(lo <= v <= hi for v in tensor.int32_data)


def _quantization(scale, zero, dtype):
    if (scale.dims != zero.dims or scale.data_type != TensorProto.FLOAT or not _codes_fit(zero, dtype)
            or any(t.data_location or t.external_data or t.HasField('segment') for t in (scale, zero))):
        raise ValueError('expected matching float32 scales and zero points of the tensor type')
    step = numpy_helper.to_array(scale)
    if not np.isfinite(step).all() or (step <= 0).any():
        raise ValueError('expected positive finite scales')
    return step, numpy_helper.to_array(zero)


def scalar_affine(scale, zero, dtype=TensorProto.UINT8):
    if scale.dims:
        raise ValueError('expected a scalar scale and zero point')
    step, code = _quantization(scale, zero, dtype)
    return step.item(), code.item()


def fold_qdq_convs(graph, constants):
    """Lower directly quantized NCHW Conv to packed byte accumulation at the same Q boundary."""
    if not any(n.op_type == 'Conv' for n in graph.node):
        return
    producers = {n.output[0]: n for n in graph.node
                 if len(n.output) == 1 and n.output[0] and n.op_type in ('Conv', 'DequantizeLinear')}
    readers = Counter(x for n in graph.node for x in n.input if x)
    readers.update(v.name for v in graph.output)
    for a in graph.quantization_annotation:
        readers[a.tensor_name] += 1
        readers.update(p.value for p in a.quant_parameter_tensor_names)
    values = {v.name: v.type.tensor_type
              for v in (*graph.input, *graph.value_info, *graph.output)
              if v.type.HasField('tensor_type')}
    types = {k: v.elem_type for k, v in values.items() if v.elem_type}
    types.update({name: t.data_type for name, t in constants.items()})
    taken = set(constants) | set(values) | {y for n in graph.node for y in n.output if y} | set(readers)
    created = {}
    removed = set()
    tiny = np.finfo(np.float32).tiny

    def inline(t):
        return not (t.data_location or t.external_data or t.HasField('segment'))

    def make_const(array, prefix):
        key = (array.dtype.str, array.shape, array.tobytes())
        if key not in created:
            name = f'_{prefix}_{len(created)}'
            while name in taken:
                name += '_'
            taken.add(name)
            tensor = numpy_helper.from_array(array, name)
            graph.initializer.append(tensor)
            constants[name] = tensor
            created[key] = name
        return created[key]

    def quant_params(node, dtype, rank, *, axes=(), channels=None):
        if node.domain or len(node.input) not in (2, 3) or not node.input[1] or node.metadata_props:
            return None
        attrs = {a.name: a.i for a in node.attribute}
        allowed = {'axis', 'block_size'} | (
            {'saturate', 'output_dtype', 'precision'} if node.op_type == 'QuantizeLinear' else set())
        if (not attrs.keys() <= allowed or attrs.get('block_size', 0)
                or attrs.get('saturate', 1) != 1 or attrs.get('precision', 0) not in (0, TensorProto.FLOAT)
                or attrs.get('output_dtype', 0) not in (0, dtype)):
            return None
        if 'axis' in attrs and not -rank <= attrs['axis'] < rank:
            return None
        scale_name = node.input[1]
        zp_name = node.input[2] if len(node.input) == 3 else ''
        if scale_name not in constants or (zp_name and zp_name not in constants):
            return None
        step_t = constants[scale_name]
        if step_t.data_type != TensorProto.FLOAT or not inline(step_t) or len(step_t.dims) > 1:
            return None
        dims = tuple(step_t.dims)
        per_tensor = dims in ((), (1,))
        if not per_tensor and (attrs.get('axis', 1) not in axes or dims != (channels,)):
            return None
        step = numpy_helper.to_array(step_t)
        if not np.isfinite(step).all() or (step < tiny).any():
            return None
        if zp_name:
            zp_t = constants[zp_name]
            if tuple(zp_t.dims) != dims or not inline(zp_t):
                return None
            if dtype == TensorProto.INT32:
                if zp_t.data_type != TensorProto.INT32 or numpy_helper.to_array(zp_t).any():
                    return None
            elif not _codes_fit(zp_t, dtype):
                return None
        shape = () if per_tensor else dims
        step = step.reshape(shape)
        scale_val = step if dims != shape else scale_name
        if dtype == TensorProto.INT32:
            zp_val = None
        elif zp_name:
            zp_val = numpy_helper.to_array(constants[zp_name]).reshape(shape) if dims != shape else zp_name
        else:
            zp_val = np.zeros(shape, dtype=np.int8 if dtype == TensorProto.INT8 else np.uint8)
        return scale_val, zp_val, step

    for q in graph.node:
        if q.op_type != 'QuantizeLinear' or len(q.input) not in (2, 3) or len(q.output) != 1 or not q.output[0]:
            continue
        conv = producers.get(q.input[0])
        if (conv is None or conv.op_type != 'Conv' or conv.domain or conv.metadata_props
                or len(conv.input) not in (2, 3) or not conv.input[0] or not conv.input[1]):
            continue
        operands = [producers.get(name) for name in conv.input if name]
        if (readers[q.input[0]] != 1
                or any(n is None or n.op_type != 'DequantizeLinear' or not n.input or not n.input[0] for n in operands)
                or operands[0].input[0] in constants
                or any(n.input[0] not in constants for n in operands[1:])):
            continue  # Leave shared results and ordinary float filters to the typed path.
        x, w, *bias = operands
        x_spec = values.get(x.input[0])
        w_tensor = constants[w.input[0]]
        w_dtype = w_tensor.data_type
        if (x_spec is None or not x_spec.HasField('shape') or len(x_spec.shape.dim) != 4
                or any(not d.HasField('dim_value') or d.dim_value <= 0 for d in x_spec.shape.dim)
                or x_spec.shape.dim[0].dim_value != 1
                or len(w_tensor.dims) != 4 or min(w_tensor.dims) <= 0
                or w_dtype not in (TensorProto.INT8, TensorProto.UINT8)
                or not inline(w_tensor) or not _codes_fit(w_tensor, w_dtype)):
            continue
        q_zp = q.input[2] if len(q.input) == 3 else ''
        q_dtype = (constants[q_zp].data_type if q_zp and q_zp in constants else
                   None if q_zp else next((a.i for a in q.attribute if a.name == 'output_dtype'), 0) or TensorProto.UINT8)
        if (types.get(x.input[0]) != w_dtype or q_dtype != w_dtype
                or (q.output[0] in types and types[q.output[0]] != q_dtype)):
            continue
        y_spec = values.get(q.output[0])
        if (y_spec is not None and y_spec.HasField('shape')
                and (len(y_spec.shape.dim) != 4
                     or any(not d.HasField('dim_value') or d.dim_value <= 0 for d in y_spec.shape.dim)
                     or y_spec.shape.dim[0].dim_value != 1 or y_spec.shape.dim[1].dim_value != w_tensor.dims[0])):
            continue
        outputs = w_tensor.dims[0]
        x_info = quant_params(x, w_dtype, 4)
        w_info = quant_params(w, w_dtype, 4, axes=(0, -4), channels=outputs)
        q_info = quant_params(q, w_dtype, 4)
        if x_info is None or w_info is None or q_info is None:
            continue
        x_s, x_z, xs = x_info
        w_s, w_z, ws = w_info
        q_s, q_z, _ = q_info
        with np.errstate(all='ignore'):
            prod32 = np.float32(xs) * ws
        if not np.isfinite(prod32).all() or (prod32 < tiny).any():
            continue
        bias_arr = 0
        if bias:
            b = bias[0]
            bias_tensor = constants[b.input[0]]
            if (bias_tensor.data_type != TensorProto.INT32 or not inline(bias_tensor)
                    or tuple(bias_tensor.dims) != (outputs,)):
                continue
            b_info = quant_params(b, TensorProto.INT32, 1, axes=(0, -1), channels=outputs)
            if b_info is None or not np.all(b_info[2] == prod32):
                continue
            bias_arr = numpy_helper.to_array(bias_tensor).astype(np.int64)
        # Keep the FP32 chain if any filter accumulator could wrap signed int32.
        xz = int(x_z.item()) if isinstance(x_z, np.ndarray) else int(numpy_helper.to_array(constants[x_z]).item())
        wz = w_z if isinstance(w_z, np.ndarray) else numpy_helper.to_array(constants[w_z])
        lo, hi = (-128 - xz, 127 - xz) if w_dtype == TensorProto.INT8 else (-xz, 255 - xz)
        dot_min, dot_max = _dot_bounds(numpy_helper.to_array(w_tensor), wz, lo, hi)
        if ((bias_arr + dot_min) < _I32_MIN).any() or ((bias_arr + dot_max) > _I32_MAX).any():
            continue
        # Fold only when packed_conv accepts this filter; probe before adding constants.
        probe_params = {'_w': w_tensor}
        for key, val in zip(('_xs', '_xz', '_ws', '_wz', '_ys', '_yz'), (x_s, x_z, w_s, w_z, q_s, q_z)):
            probe_params[key] = constants[val] if isinstance(val, str) else numpy_helper.from_array(val, key)
        probe = helper.make_node('QLinearConv', [x.input[0], '_xs', '_xz', '_w', '_ws', '_wz', '_ys', '_yz'],
                                 [q.output[0]])
        probe.attribute.extend(conv.attribute)
        try:
            if not packed_conv(probe, probe_params, x_spec):
                continue
        except ValueError:
            continue
        args = [x.input[0], *(val if isinstance(val, str) else make_const(val, p)
                              for val, p in ((x_s, 'qscale'), (x_z, 'qzp'))),
                w.input[0], *(val if isinstance(val, str) else make_const(val, p)
                              for val, p in ((w_s, 'qscale'), (w_z, 'qzp'), (q_s, 'qscale'), (q_z, 'qzp')))]
        if bias:
            args.append(bias[0].input[0])
        removed.add(q.input[0])
        # Other branches can still read the same dequantized image or filter.
        for n in operands:
            readers[n.output[0]] -= 1
            if not readers[n.output[0]]:
                removed.add(n.output[0])
        q.op_type = 'QLinearConv'
        q.input[:] = args
        del q.attribute[:]
        q.attribute.extend(conv.attribute)
        types[q.output[0]] = w_dtype
    if removed:
        nodes = [n for n in graph.node if not n.output or n.output[0] not in removed]
        values_info = [v for v in graph.value_info if v.name not in removed]
        del graph.node[:]
        graph.node.extend(nodes)
        del graph.value_info[:]
        graph.value_info.extend(values_info)


def packed_conv(node, params, x):
    """Can the byte path represent this filter, possibly after gathering the taps?"""
    dtype = x.elem_type
    if q31_rounding(node, dtype):
        return True  # The integer shader has its own group and scale checks.
    kernel = params[node.input[3]]
    dims = [d.dim_value for d in x.shape.dim]
    attrs, *_, direct = _window(node, dims, kernel)
    groups = attrs.get('group', 1)
    if groups != 1 and not (direct and groups == dims[1] == kernel.dims[0]):
        return False
    xs, xz, _, ws, wz, ys, yz = (params[k] for k in node.input[1:8])
    if xs.dims or ys.dims:
        return False
    step, zero = _quantization(ws, wz, dtype)
    if step.shape not in ((), (kernel.dims[0],)):
        raise ValueError('expected scalar or per-output weight quantization')
    sx, _ = scalar_affine(xs, xz, dtype)
    sy, _ = scalar_affine(ys, yz, dtype)
    # The NN multiplier has a seven-bit exponent and no sign. Signed
    # convolution rounds the gain once, unsigned rounds the product too.
    with np.errstate(all='ignore'):
        product = (np.float64(sx) if dtype == TensorProto.INT8 else np.float32(sx)) * step
        gain = (product / np.float32(sy)).astype('f4')
    if not np.all((gain >= np.finfo('f4').tiny) & (gain < 2)):
        return False
    if dtype == TensorProto.INT8:
        return not zero.any()
    return (np.all(product >= np.finfo('f4').tiny) and np.all(step == step.flat[0])
            and np.all(zero == zero.flat[0]))


def _qlinear(node, params, dtype, outputs):
    if not _codes_fit(params[node.input[3]], dtype) or (
            len(node.input) == 9 and node.input[8] and params[node.input[8]].data_type != TensorProto.INT32):
        raise ValueError('QLinearConv requires weights of the image type and int32 bias')
    x = scalar_affine(params[node.input[1]], params[node.input[2]], dtype)
    y = scalar_affine(params[node.input[6]], params[node.input[7]], dtype)
    scale, zero = (params[name] for name in node.input[4:6])
    step, code = _quantization(scale, zero, dtype)
    if dtype == TensorProto.UINT8:
        # The Q31 table has a multiplier per filter but the dot products
        # share one weight-zero correction across an output group.
        if not step.size or step.shape not in ((), (outputs,)) or np.any(code != code.flat[0]):
            raise ValueError('UINT8 filters need a common zero point')
        scales = np.broadcast_to(step, (outputs,)) if q31_rounding(node, dtype) else None
        if scales is None and np.any(step != step.flat[0]):
            raise ValueError('UINT8 NN filters need one common scale')
        return x + (step.flat[0].item(), code.flat[0].item()) + y, scales
    if step.shape not in ((), (outputs,)) or code.any():
        raise ValueError('INT8 weights require symmetric per-tensor or per-output quantization')
    return x + y, np.broadcast_to(step, (outputs,))


def _parameters(weights, bias, affine, signed, encoded=False):
    scales = list(map(np.float32, affine[::2]))
    zeros = list(map(int, affine[1::2]))
    low, high = (-128, 127) if signed else (0, 255)
    if (not all(np.isfinite(s) and s > 0 for s in scales)
            or not all(low <= z <= high for z in zeros)):
        raise ValueError('expected positive finite scales and zero points in the tensor range')
    args = []
    for scale, zero in zip(scales, zeros):
        args.extend((format(scale, '.9g'), str(zero)))
    if encoded:
        # Bias is already in accumulator units. A float32 round-trip can lose low bits.
        return args, weights.tobytes() + bias.astype('<i4', copy=False).tobytes()
    xs = scales[0]
    if signed:
        ws = np.abs(weights).max(axis=(1, 2, 3)) / np.float32(127)
        ws[~weights.any(axis=(1, 2, 3))] = ws.max() or 1
        step, wz = ws[:, None, None, None], 0
    else:
        step = ws = scales[1]
        wz = zeros[1]

    with np.errstate(over='raise', invalid='raise', divide='raise'):
        offsets = weights / step
        bias = np.rint(bias / (xs * ws))
    # A half-step tie can round just beyond a UINT8 endpoint. Saturate
    # that tie while rejecting weights outside the endpoint bins.
    if (offsets < low - wz - .5).any() or (offsets > high - wz + .5).any():
        raise ValueError('Conv weights exceed the quantized range')
    codes = (np.rint(offsets) + wz).clip(low, high)
    if (bias < -2**31).any() or (bias >= 2**31).any():
        raise ValueError('quantized bias exceeds int32')
    data = codes.astype('i1' if signed else 'u1').tobytes() + bias.astype('<i4').tobytes()
    if signed:
        data += ws.astype('<f4').tobytes()
    return args, data


def average_pool(node, shape, kh, kw, stride, calibration):
    """Embed a valid mean window in the smallest supported depthwise kernel."""
    _, channels, h, w = shape
    k = max(kh, kw) | 1
    # The encoder chooses a refill window after compressing the filters.
    if (k > 7 or max(h, w) >= 8192 or channels >= 16384
            or h*w*channels >= 1 << 32):
        raise ValueError('AveragePool exceeds the UINT8 convolution geometry')
    x = calibration[node.input[0]] if isinstance(calibration, dict) else _array(calibration)
    if x.dtype != np.float32 or not x.size or x.shape[1:] != shape[1:] or not np.isfinite(x).all():
        raise ValueError('expected finite float32 calibration images [N,C,H,W] matching AveragePool')
    windows = np.lib.stride_tricks.sliding_window_view(x, (kh, kw), axis=(2, 3))
    y = windows[:, :, ::stride, ::stride].mean(axis=(-2, -1), dtype=np.float64).astype(np.float32)
    if isinstance(calibration, dict):
        calibration[node.output[0]] = y

    # Zero taps cancel the extra halo, so the denominator stays kh*kw.
    # The SDK uses code 255 for each tap. The binary32 multiplier then
    # controls rounding, including values very close to half a code.
    top, left = (k - kh)//2, (k - kw)//2
    pads = (top, left, k - kh - top, k - kw - left)
    weights = np.zeros((channels, 1, k, k), dtype=np.float32)
    weights[:, :, top:top+kh, left:left+kw] = 1 / (kh*kw)
    args, payload = _parameters(weights, np.zeros(channels, dtype=np.float32),
                                _affine(x) + _affine(weights) + _affine(y), False)
    return ['compile', 'conv', str(w), str(h), str(channels), str(channels), *args,
            str(k), ','.join(map(str, pads)), str(stride), str(channels)], payload


def _dot(weights, bias, affine, scales, groups, spatial, image, stride, pads):
    outputs = weights.shape[0]
    w = weights.reshape(outputs, -1)
    taps = w.shape[1]
    signed = weights.dtype == np.int8
    if signed:
        xs, xz, ys, yz = affine
        offset = wz = 0
    else:
        xs, xz, _, wz, ys, yz = affine
        offset = 128
    # The shader sees x-offset and w-offset as signed bytes. Fold the
    # remaining input correction into the bias before narrowing to INT32.
    corrected = bias + (offset-xz)*(w.sum(axis=1, dtype=np.int64) - taps*wz)
    if (corrected < -2**31).any() or (corrected >= 2**31).any():
        raise ValueError('corrected Conv bias exceeds int32')
    side = weights.shape[2] if signed and weights.shape[1] == 1 else 0
    padded = 48 if side == 5 else (taps + 15) & ~15
    table = np.full((outputs, padded + 16), wz-offset, dtype='i1')
    if side in (3, 5):
        # A DP16 holds four 3-tap rows or two 5-tap rows.
        width = 4 if side == 3 else 8
        table[:, :padded].reshape(outputs, -1, width)[:, :side, :side] = weights[:, 0]
        command = 'depthwise-i8' if side == 3 else 'depthwise5-i8'
        args = [command, *image[::-1], outputs, *spatial[::-1], stride, pads[1], pads[0]]
    else:
        table[:, :taps] = w if signed else (w ^ 128).view('i1')
        args = ['dot-i8' if signed else 'dot-u8', *spatial[::-1], taps, outputs, groups]
    params = table[:, padded:].view('<i4')
    params[:, :2] = _q31_factors(xs, scales, ys, signed)
    params[:, 2] = corrected
    params[:, 3] = wz-offset
    return ['compile', *map(str, args),
            format(xs, '.9g'), str(xz), format(ys, '.9g'), str(yz)], table.tobytes()


def convolution(graph, shapes, affine, shape, chain=False, calibration=None, packed=False):
    """Use one input, weight and output affine per UINT8 branch.
    For one input, calibration images can supply all UINT8 ranges.
    INT8 branches use symmetric weights. For floating-point Conv,
    derive one scale from the peak magnitude of each output kernel.
    """
    encoded = graph.node[0].op_type == 'QLinearConv'
    weight_index, bias_index = (3, 8) if encoded else (1, 2)
    nodes = [node for node in graph.node if node.op_type in ('Conv', 'QLinearConv')]
    count = len(nodes)
    tail = graph.node[1:] if count == 1 else []
    relu = any(node.op_type == 'Relu' for node in tail)
    pool = 0
    params = {t.name: t for t in graph.initializer}
    pairs = 1 if chain else count
    if (len(graph.input) != pairs or len(graph.output) != pairs
            or any(len(n.input) not in (bias_index, bias_index + 1) for n in nodes)
            or {name for node in nodes for name in node.input[1:] if name} != params.keys()):
        raise ValueError('each Conv requires one image, constant weights, optional bias and one output')
    channel_scales = None
    if encoded:
        dtype = graph.input[0].type.tensor_type.elem_type
        affine, channel_scales = _qlinear(nodes[0], params, dtype, shapes[1][1])
    exact = encoded and q31_rounding(nodes[0], dtype)
    if exact and not packed:
        raise ValueError('Q31 rounding requires a byte convolution and --sequence')
    signed = not chain and affine is not None and len(affine) == 4 * count
    step = 4 if signed else 6
    if count not in (1, 2) or (affine is not None and len(affine) != count * step):
        raise ValueError('expected one set of affine parameters per Conv')
    defaults = dict(strides=[1, 1], dilations=[1, 1], group=1)
    names = ('conv-i8', 'dual-i8') if signed else ('conv', 'dual-u8')
    command = ['compile', 'subsample2' if chain else names[count - 1]]
    sources = [v.name for v in graph.input]
    targets = [v.name for v in graph.output]
    intermediate = {}
    if tail:
        if signed or tail[-1].output[0] != targets[0] or any(
                list(b.input) != list(a.output) or len(b.output) != 1 for a, b in zip(graph.node, tail)):
            raise ValueError('expected a single UINT8 Conv feeding optional Relu and MaxPool')
        if tail[-1].op_type == 'MaxPool':
            attrs = {a.name: helper.get_attribute_value(a) for a in tail[-1].attribute}
            mode = attrs.get('auto_pad', b'NOTSET')
            pool = 3 if mode == b'SAME_UPPER' else 2
            if (attrs.get('kernel_shape') != [pool, pool] or attrs.get('strides') != [2, 2]
                    or mode not in (b'NOTSET', b'VALID', b'SAME_UPPER')
                    or any(attrs.get('pads', [])) or attrs.get('ceil_mode', 0)
                    or attrs.get('dilations', [1, 1]) != [1, 1] or attrs.get('storage_order', 0)):
                raise ValueError('expected stride-two MaxPool with 2x2 VALID or 3x3 SAME_UPPER')
    if chain:
        hidden_relu, final = graph.node[1::2]
        if final.output[0] != targets[0]:
            raise ValueError('expected two stride-two Conv-ReLU stages')
        _, _, height, width = shapes[0]
        kernel = params[nodes[0].input[1]]
        if len(kernel.dims) != 4:
            raise ValueError('expected OIHW Conv weights')
        hidden = (1, kernel.dims[0], (height + 1) // 2, (width + 1) // 2)
        intermediate = {hidden_relu.input[0]: hidden, hidden_relu.output[0]: hidden, final.input[0]: shapes[1]}
        sources.append(hidden_relu.output[0])
        targets = [hidden_relu.input[0], final.input[0]]
        shapes = [shapes[0], hidden, hidden, shapes[1]]
    if calibration is not None:
        if pairs != 1 or affine is not None:
            raise ValueError('Conv calibration requires one image input and no explicit affines')
        images = calibration[sources[0]] if isinstance(calibration, dict) else _array(calibration)
        if (images.dtype != np.float32 or not images.size or images.shape[1:] != shapes[0][1:]
                or not np.isfinite(images).all()):
            raise ValueError('expected finite float32 calibration images [N,C,H,W] matching the Conv input')
        source = _affine(images)
    data = b''
    for i, node in enumerate(nodes):
        attrs = defaults | {a.name: helper.get_attribute_value(a) for a in node.attribute}
        if node.input[0] != sources[i] or (not tail and list(node.output) != [targets[i]]):
            raise ValueError('unexpected Conv operand order')
        batch, channels, height, width = shapes[i]
        output = shapes[count + i]
        outputs = output[1]
        kernel = params[node.input[weight_index]]
        offset = params.get(node.input[bias_index]) if len(node.input) > bias_index else None
        if len(kernel.dims) != 4:
            raise ValueError('expected OIHW Conv weights')
        k = kernel.dims[2]
        stride = attrs['strides'][0] if attrs['strides'] else 0
        if k not in (1, 3, 5, 7) or stride not in (1, 2):
            raise ValueError('unsupported Conv geometry')
        pads = _padding(attrs, (height, width), (k, k), (stride, stride))
        if len(pads) != 4 or any(not 0 <= p <= k // 2 for p in pads):
            raise ValueError('unsupported Conv padding')
        if count != 1 and (k, pads, stride) != (3, [int(chain)]*4, 1 + chain):
            raise ValueError('unexpected paired Conv geometry')
        groups = attrs['group']
        if exact:
            pointwise = groups in (1, outputs) and not channels % groups and (k, pads, stride) == (1, [0]*4, 1)
            direct = (dtype == TensorProto.INT8 and groups == channels == outputs
                      and ((k == 3 and width >= 4)
                           or (k == 5 and pads == [0]*4 and min(width, height) >= 5
                               and max(width, height, channels) <= 65535)))
            if not pointwise and not direct:
                raise ValueError('expected packed Q31 groups or a direct depthwise 3x3 or unpadded 5x5')
        elif groups != 1 and (groups != channels or outputs != channels or count != 1):
            raise ValueError('expected a single depthwise Conv with one filter per channel')
        if (attrs.pop('kernel_shape', [k]*2) != [k]*2
                or attrs != dict(defaults, group=groups, strides=[stride]*2)):
            raise ValueError('unexpected Conv attributes for this topology')
        spatial = tuple(1 + (d + a + b - k) // stride for d, a, b in zip((height, width), pads, pads[2:]))
        for after in tail:
            intermediate[after.input[0]] = (1, outputs, *spatial)
        if pool:
            if stride != 1 or groups != 1:
                raise ValueError('fused MaxPool requires ungrouped Conv with stride one')
            spatial = tuple((d + (pool == 3)) // 2 for d in spatial)
        if (batch != 1 or output != (1, outputs, *spatial)
                or tuple(kernel.dims) != (outputs, channels // groups, k, k) or
                (offset is not None and tuple(offset.dims) != (outputs,))):
            raise ValueError('expected one NCHW image, square OIHW weights and one bias per output channel')
        weights = numpy_helper.to_array(kernel)
        bias = (numpy_helper.to_array(offset) if offset is not None
                else np.zeros(outputs, dtype=np.int32 if encoded else np.float32))
        if not encoded and (not np.isfinite(weights).all() or not np.isfinite(bias).all()):
            raise ValueError('Conv weights and bias must be finite')
        if calibration is not None:
            images = _forward(images, weights, bias, chain or relu, stride, pads)
            if pool:
                # Max commutes with positive affine quantization and saturation.
                if pool == 3:
                    padding = tuple((d % 2, 1) for d in images.shape[-2:])
                    images = np.pad(images, ((0, 0), (0, 0), *padding), constant_values=-np.inf)
                windows = np.lib.stride_tricks.sliding_window_view(images, (pool, pool), axis=(2, 3))
                images = windows[:, :, ::2, ::2].max(axis=(-2, -1))
            if isinstance(calibration, dict):
                calibration[targets[i]] = images
            target = _affine(images)
            layer = source + _affine(weights) + target
            source = target
        else:
            layer = affine[i * step:(i + 1) * step]
        # UINT8 saturation implements ReLU only when code zero means zero.
        if relu and int(layer[-1]) != 0:
            raise ValueError('fused Relu requires UINT8 output zero point zero')
        if exact:
            command, data = _dot(weights, bias, layer, channel_scales, groups, spatial,
                                 (height, width), stride, pads)
            continue
        args, payload = _parameters(weights, bias, layer, signed, encoded)
        command.extend((str(width), str(height), str(channels), str(outputs), *args))
        if count == 1 and (pool or groups != 1 or (k, pads, stride) != (3, [0]*4, 1)):
            command.extend((str(k), _pad_arg(pads), str(stride)))
        if pool or groups != 1:
            command.append(str(groups))
        if pool:
            command.append('maxpool3' if pool == 3 else 'maxpool')
        data += payload
        if channel_scales is not None:
            data += channel_scales.astype('<f4', copy=False).tobytes()
    for value in graph.value_info:
        if shape(value) != intermediate.pop(value.name, None):
            raise ValueError('unexpected Conv intermediate')
    return command, data
