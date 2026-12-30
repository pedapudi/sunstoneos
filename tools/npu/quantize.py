"""Fixed-point scaling and calibration for quantized projections."""

import math

import numpy as np

SIGN_FLIP = bytes(range(128, 256)) + bytes(range(128))


def q31(scale):
    """Represent a multiplier as a signed Q31 significand and a binary exponent."""
    if not math.isfinite(scale):
        raise ValueError('expected a finite fixed-point multiplier')
    m, shift = math.frexp(abs(scale))
    q = math.floor(m * (1 << 31) + .5)
    if q == 1 << 31:
        q, shift = q >> 1, shift + 1
    if shift < -31:
        return 0, 0
    if shift > 30:
        raise ValueError('fixed-point shift exceeds signed accumulator width')
    return (-q if scale < 0 else q), shift


def requantize_i32(nodes, constants, src, dst, gain, zero, dtype, *, divisor=1, limits=None):
    """Append LiteRT's two integer rounding steps and a saturating integer cast."""
    from onnx import TensorProto as T, helper

    dtype = np.dtype(dtype)
    if dtype not in (np.dtype('i1'), np.dtype('u1'), np.dtype('i2'), np.dtype('i4')) or gain < 0:
        raise ValueError('expected a nonnegative gain and supported integer output')
    bounds = np.iinfo(dtype)
    if not bounds.min <= zero <= bounds.max or int(zero) != zero:
        raise ValueError('invalid output zero point')
    zero = int(zero)
    q, shift = q31(gain)
    if not isinstance(divisor, (int, np.integer)) or divisor <= 0:
        raise ValueError('expected a positive integer divisor')
    if divisor != 1:
        # LiteRT Mean divides the rounded multiplier, preserving a
        # signed 64-bit numerator and at most 31 right-shift bits.
        divisor = int(divisor)
        n = min(divisor.bit_length() - 1, 32, 31 + shift)
        q, shift = (q << n) // divisor, shift - n
    low, hi_lim = limits if limits is not None else (bounds.min, bounds.max)
    if not bounds.min <= low <= zero <= hi_lim <= bounds.max or int(low) != low or int(hi_lim) != hi_lim:
        raise ValueError('invalid activation range')
    # Widen NumPy scalar limits before subtracting and packing their bits.
    low, hi_lim = int(low), int(hi_lim)
    z_lo, h_z = zero - low, hi_lim - zero
    out_type = helper.np_dtype_to_tensor_dtype(dtype)

    def scalar(v, typ=np.uint32):
        name = f'{dst}_q31_{np.dtype(typ).name}_{v}'
        constants[name] = np.asarray(v, typ)
        return name

    def op(kind, *args, **attrs):
        name = f'{dst}_q31_{len(nodes)}'
        nodes.append(helper.make_node(kind, args, [name], **attrs))
        return name

    def right(v, n):
        return op('BitShift', v, n, direction='RIGHT')

    def left(v, n):
        return op('BitShift', v, n, direction='LEFT')

    u_src = op('Cast', src, to=T.UINT32)
    if q == 0:
        res = op('Add', op('Sub', u_src, u_src), scalar(zero & 0xffffffff))
        nodes.append(helper.make_node('Cast', [res], [dst], to=out_type))
        return

    # Pack shift, limits and low zero-point bits into 1-2 uint32 scalars and
    # derive tensor-shaped powers of two from one so the Q31 multiply, shift
    # and rounding stays in one expression-u32 shader (<= 5 external operands,
    # <= 10 live registers). Asymmetric INT32 clamps in INT32 after the cast.
    one = op('Add', op('Sub', u_src, u_src), scalar(1))
    q_c = scalar(q)
    byte_out = dtype in (np.dtype('i1'), np.dtype('u1'))
    sym_i16 = dtype == np.dtype('i2') and zero == 0 and low == -32768 and hi_lim == 32767
    i32_out = dtype == np.dtype('i4')
    sh_abs = abs(shift)
    if byte_out:
        pack = scalar(z_lo | (h_z << 8) | ((zero & 0xff) << 16) | (sh_abs << 24))
    elif sym_i16 or i32_out:
        sh_c = scalar(sh_abs) if sh_abs else None
    else:
        pack_lim = scalar(z_lo | (h_z << 16))
        pack_z = scalar((zero & 0xffff) | (sh_abs << 16))

    c2 = op('Add', one, one)
    c4 = op('Add', c2, c2)
    c8 = op('Add', c4, c4)
    c16 = op('Add', c8, c8)

    def shift_amount():
        if byte_out:
            return right(pack, op('Add', c16, right(c16, one)))
        if dtype == np.dtype('i2') and not sym_i16:
            return right(pack_z, c16)
        return sh_c

    sign = left(one, op('Sub', op('Add', c16, c16), one))
    # Bias the signed input by 2^31. When shift > 0, clamp and left-shift
    # in biased unsigned space: (clamp(u, 2^31-lim, 2^31+lim-1) - (2^31-lim)) << s
    # equals (clamp(src, -lim, lim-1) << s) + 2^31 for every int32 input.
    x = op('BitwiseXor', u_src, sign)
    if shift > 0:
        sh = shift_amount()
        lim = right(sign, sh)
        lo_u = op('Sub', sign, lim)
        hi_u = op('Add', sign, op('Sub', lim, one))
        x = left(op('Sub', op('Min', op('Max', x, lo_u), hi_u), lo_u), sh)

    mask = op('Sub', left(one, c16), one)
    lo, hi = op('BitwiseAnd', x, mask), right(x, c16)
    if q & 65535:
        a = op('BitwiseAnd', q_c, mask)
        mid = op('Add', op('Mul', hi, a), right(op('Mul', lo, a), c16))
        mid_lo = op('BitwiseAnd', mid, mask)  # Free mask before b to keep live <= 10.
        mid_hi = right(mid, c16)
        b = right(q_c, c16)
        top = op('Add', op('Mul', hi, b), mid_hi)
        rest = op('Add', op('Mul', lo, b), mid_lo)
    else:
        b = right(q_c, c16)
        top, rest = op('Mul', hi, b), op('Mul', lo, b)
    c15 = op('Sub', c16, one)
    # top*2^32 + rest*2^16 omits only the low 16 bits. Bit 30
    # rounds the high product up even at a negative midpoint.
    high = op('Add', op('Add', top, top), right(op('Add', rest, left(one, op('Sub', c15, one))), c15))
    neg = op('Less', high, q_c)
    mag = op('Where', neg, op('Sub', q_c, high), op('Sub', high, q_c))
    if shift < 0:
        sh = shift_amount()
        # Unlike the high product, the right shift rounds ties away from zero.
        mag = right(op('Add', mag, left(one, op('Sub', sh, one))), sh)
    if i32_out:
        # |h| <= q <= 2^31 - 1 fits in signed int32; apply asymmetric bounds/zero
        # in int32 after the cast without increasing unsigned register pressure.
        z0 = op('Sub', one, one)
        result = op('Where', neg, op('Sub', z0, mag), mag)
        val = op('Cast', result, to=out_type)
        lo_diff = max(-(1 << 31) + 1, low - zero)
        hi_diff = min((1 << 31) - 1, hi_lim - zero)
        if lo_diff > -(1 << 31) + 1:
            val = op('Max', val, scalar(lo_diff, np.int32))
        if hi_diff < (1 << 31) - 1:
            val = op('Min', val, scalar(hi_diff, np.int32))
        if zero:
            nodes.append(helper.make_node('Add', [val, scalar(zero, np.int32)], [dst]))
        else:
            nodes[-1].output[0] = dst
        return
    if byte_out:
        s8 = right(c16, one)
        m8 = op('Sub', left(one, s8), one)
        z_lo_v = op('BitwiseAnd', pack, m8)
        h_z_v = op('BitwiseAnd', right(pack, s8), m8)
        z_v = op('BitwiseAnd', right(pack, c16), m8)
    elif sym_i16:
        z_lo_v = left(one, op('Sub', c16, one))
        h_z_v = op('Sub', z_lo_v, one)
        z_v = op('Sub', one, one)
    else:
        m16 = op('Sub', left(one, c16), one)
        z_lo_v = op('BitwiseAnd', pack_lim, m16)
        h_z_v = right(pack_lim, c16)
        z_v = op('BitwiseAnd', pack_z, m16)
    lower = op('Sub', z_v, op('Min', mag, z_lo_v))
    upper = op('Add', z_v, op('Min', mag, h_z_v))
    result = op('Where', neg, lower, upper)
    nodes.append(helper.make_node('Cast', [result], [dst], to=out_type))


def _validate(samples, weights, bias):
    if samples.ndim != 2 or weights.ndim != 2 or not samples.size or not weights.size:
        raise ValueError('expected nonempty calibration and weight matrices')
    outputs, width = weights.shape
    if samples.shape[1] != width or bias.shape != (outputs,):
        raise ValueError('expected calibration rows [M,K], weights [N,K] and bias [N]')
    if any(a.dtype != np.float32 or not np.isfinite(a).all() for a in (samples, weights, bias)):
        raise ValueError('expected finite float32 samples, weights and bias')


def dfp_weight_scales(first_sample, weights, bias):
    """Derive Mimus channel steps from a projection's first float32 input tile.

    The mixed DFP export retains weights from the initial INT8 pass. That
    pass converts each channel step to bias units and back in float32.
    Later tiles expand activation ranges without changing these steps.
    """
    _validate(first_sample, weights, bias)
    with np.errstate(over='raise', invalid='raise', divide='raise'):
        lo = min(first_sample.min(), np.float32(0))
        hi = max(first_sample.max(), np.float32(0))
        step = (hi - lo) / np.float32(255)
        if step == 0:
            raise ValueError('first input tile must span a nonzero range')
        peak = np.abs(weights).max(axis=1)
        bias_step = (peak / np.float32(127)) * step
        # An all-zero row produces a constant, such as the extra V output
        # in each attention head. Use the signed 16-bit range for its bias.
        zero = peak == 0
        bias_step[zero] = np.abs(bias[zero]) / np.float32(32767)
        bias_step[zero & (bias == 0)] = step
        scales = bias_step / step
        if (scales <= 0).any():
            raise ValueError('channel scale underflow')
        return scales


def fraction(values):
    """Largest Q position whose symmetric INT16 range covers the samples."""
    peak = float(np.abs(values).max())
    if not math.isfinite(peak) or not peak:
        raise ValueError('fixed-point calibration requires a finite nonzero range')
    return min(126, math.floor(math.log2(32767 / peak)))


def calibrate(samples, weights, bias, weight_scales=None):
    """Return the input scale, output scale and stdin bytes for npucc compile linear.

    Supply float32 calibration rows [M,K], weights [N,K] and bias [N].
    Optional scales [N] preserve the channel steps of a quantized model.
    """
    return _calibrate(samples, weights, bias, weight_scales)[:3]


def _calibrate(samples, weights, bias, weight_scales, input_fl=None):
    _validate(samples, weights, bias)
    outputs = weights.shape[0]

    ws = weight_scales
    if ws is None:
        ws = np.abs(weights).max(axis=1) / np.float32(127)
        # A constant output needs no weight codes. Set its step after calibration.
        zero = ~weights.any(axis=1)
        ws[zero] = 1
    if (ws.shape != (outputs,) or ws.dtype != np.float32
            or not np.isfinite(ws).all() or (ws <= 0).any()):
        raise ValueError('expected one finite positive float32 scale per output')

    xs = (np.abs(samples).max() / np.float32(32767) if input_fl is None
          else np.float32(2.0 ** -input_fl))
    if xs == 0:
        raise ValueError('calibration rows must span a nonzero input range')
    with np.errstate(over='raise', invalid='raise', divide='raise'):
        w = np.rint(weights / ws[:, None])
        if (np.abs(w) > 127).any():
            raise ValueError('weight codes exceed the symmetric INT8 range')
        # Follow the Mimus readout order. A static graph shares one input
        # step across rows. The calibration reference uses the original bias.
        # A subnormal step can overflow the reciprocal even for bounded codes.
        x = samples / xs if xs < np.finfo(np.float32).tiny else samples * (np.float32(1) / xs)
        x = np.rint(x).clip(-32767, 32767)
        sums = x.astype(np.int64) @ w.astype(np.int64).T
        reference = sums.astype(np.float32) * ws * xs + bias
        # Match the output headroom in the Mimus linear simulator study.
        ys = (np.float32(float(np.abs(reference).max()) * 1.0001 / 32767) if input_fl is None
              else np.float32(2.0 ** -fraction(reference)))
        if ys == 0:
            raise ValueError('calibration rows must span a nonzero output range')

        if weight_scales is None and zero.any():
            # Encode constants directly in output units, independent of other kernels.
            ws[zero] = min(float(ys) / float(xs), float(np.finfo(np.float32).max))
        # The per-channel multiplier is rounded once, independent of banking.
        m = (ws.astype(np.float64) * xs / ys).astype(np.float32)
        step = xs * ws
        if m.min() < np.finfo(np.float32).tiny or m.max() >= 2:
            raise ValueError('linear requires normal float32 channel multipliers below 2')
        # The simulator rounds both the bias step and quotient to binary32.
        b = np.rint(bias / step)
        if (b < -2**31).any() or (b >= 2**31).any():
            raise ValueError('quantized bias exceeds int32')
    return xs, ys, w.astype('i1').tobytes() + b.astype('<i4').tobytes() + ws.astype('<f4').tobytes(), reference


def _array(path):
    with open(path, 'rb') as f:
        return np.lib.format.read_array(f, allow_pickle=False)


def linear(graph, shapes, shape, calibration, weight_scales=None, positions=None):
    """Fold a constant weight transpose into a projection."""
    from onnx import helper, numpy_helper

    params = {t.name: t for t in graph.initializer}
    if len(graph.input) != 1:
        raise ValueError('expected one activation matrix')
    nodes = graph.node
    source, (out_rows, outputs) = shapes
    x_name = graph.input[0].name
    flat = nodes[0].op_type == 'Flatten'
    if flat:
        batch, channels, height, cols = source
        axis = next((a.i for a in nodes[0].attribute if a.name == 'axis'), 1)
        if batch != 1 or axis not in (1, -3) or len(nodes) < 2 or nodes[0].input[0] != x_name:
            raise ValueError('expected Flatten of one NCHW image along axis 1')
        rows, width = 1, channels * height * cols
        x_name = nodes[0].output[0]
        nodes = nodes[1:]
    else:
        rows, width = source
    node = nodes[0]
    attrs = {a.name: helper.get_attribute_value(a) for a in node.attribute}
    alpha = beta = 1
    transpose = False
    intermediate = {}
    if node.op_type == 'Gemm':
        transpose = attrs.pop('transB', 0)
        if transpose not in (0, 1) or attrs.get('transA', 0):
            raise ValueError('expected Gemm with transA=0 and transB=0 or 1')
        alpha, beta = attrs.get('alpha', 1), attrs.get('beta', 1)
        x, weights = node.input[:2]
        bias = node.input[2] if len(node.input) == 3 else ''
    else:
        add = nodes[-1] if nodes[-1].op_type == 'Add' else None
        product = nodes[-2] if add is not None else nodes[-1]
        x, weights = product.input
        if node.op_type == 'Transpose':
            if attrs.get('perm', [1, 0]) != [1, 0] or weights != node.output[0]:
                raise ValueError('expected a matrix transpose feeding the constant weight input')
            intermediate[weights] = (width, outputs)
            weights = node.input[0]
            transpose = True
        result = product.output[0]
        bias = ''
        if add is not None:
            intermediate[result] = (rows, outputs)
            if result not in add.input:
                raise ValueError('expected the matrix product to feed the bias Add')
            bias = add.input[1] if add.input[0] == result else add.input[0]
    if x != x_name or {weights, bias} - {''} != params.keys():
        raise ValueError('expected input times constant matrix with optional constant bias')
    for value in graph.value_info:
        if shape(value) != intermediate.pop(value.name, None):
            raise ValueError('unexpected projection intermediate')
    kernel = params[weights]
    dims = (outputs, width) if transpose else (width, outputs)
    if rows != out_rows or tuple(kernel.dims) != dims:
        raise ValueError('expected [R,K] times [K,N]')
    w = numpy_helper.to_array(kernel)
    if alpha != 1:
        w = w * np.float32(alpha)
    offset = np.zeros(outputs, dtype=np.float32)
    if bias:
        value = numpy_helper.to_array(params[bias])
        if value.shape not in ((), (1,), (1, 1), (outputs,), (1, outputs)):
            raise ValueError('expected a scalar or one bias per output')
        offset[:] = value.reshape(-1) * beta
    scales = _array(weight_scales) if weight_scales is not None else None
    weights = w if transpose else w.T
    if flat:
        from conv_onnx import _affine, _parameters
        images = calibration[graph.input[0].name]
        if images.shape[1:] != source[1:] or not np.isfinite(weights).all() or not np.isfinite(offset).all():
            raise ValueError('expected matching image calibration and finite classifier parameters')
        with np.errstate(over='raise', invalid='raise'):
            scores = images.reshape(-1, width) @ weights.T + offset
        calibration[graph.output[0].name] = scores
        affine = _affine(images) + _affine(weights) + _affine(scores)
        args, data = _parameters(weights, offset, affine, False)
        return ['compile', 'classifier', *map(str, (cols, height, channels, outputs)), *args], data
    if positions is None:
        xs, ys, data = calibrate(_array(calibration), weights, offset, scales)
    else:
        y = graph.output[0].name
        xs, ys, data, calibration[y] = _calibrate(calibration[x], weights, offset, scales, positions[x])
        positions[y] = -int(math.log2(ys))
    return ['compile', 'linear' if positions is None else 'linear-q', str(rows), str(width), str(outputs),
            format(xs, '.9g'), format(ys, '.9g')], data
