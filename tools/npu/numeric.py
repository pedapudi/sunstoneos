"""Storage conversions lowered to the same typed expressions as the rest of the graph."""
from onnx import TensorProto as T

# The model format is distinct from its storage in a byte-addressed NPU port.
INTEGER = {getattr(T, name): (int(name[-1]), name.startswith('I'))
           for name in ('INT2', 'UINT2', 'INT4', 'UINT4') if hasattr(T, name)}
# Exponent bits, fraction bits, exponent bias, exceptional codes.
_FORMAT = {
    'FLOAT4E2M1': (2, 1, 1, 'finite'),
    'FLOAT8E4M3FN': (4, 3, 7, 'fn'),
    'FLOAT8E4M3FNUZ': (4, 3, 8, 'fnuz'),
    'FLOAT8E5M2': (5, 2, 15, 'ieee'),
    'FLOAT8E5M2FNUZ': (5, 2, 16, 'fnuz'),
    'FLOAT16': (5, 10, 15, 'ieee'),
    'FLOAT': (8, 23, 127, 'ieee'),
    'DOUBLE': (11, 52, 1023, 'ieee'),
}
FORMATS = {getattr(T, k): v for k, v in _FORMAT.items() if hasattr(T, k)}
E8 = getattr(T, 'FLOAT8E8M0', -1)
SMALL = {k for k, (e, m, _, _) in FORMATS.items() if e + m < 8} | {E8}
CODES = SMALL | INTEGER.keys()


def integer(x, dtype, encode, emit, lit):
    """A low-bit field is unsigned until its sign bit changes the bias."""
    bits, signed = INTEGER[dtype]
    mask = (1 << bits) - 1
    if encode:
        return emit('Cast', emit('BitwiseAnd', x, lit(mask, T.INT32)), to=T.UINT8)
    low = emit('BitwiseAnd', x, lit(mask, T.UINT8))
    if not signed:
        return low
    sign = 1 << (bits - 1)
    flipped = emit('BitwiseXor', low, lit(sign, T.UINT8))
    return emit('Sub', emit('Cast', flipped, to=T.INT8), lit(sign, T.INT8))


def _bits(dtype):
    return {T.FLOAT: T.UINT32, T.DOUBLE: T.UINT64, T.FLOAT16: T.UINT16}.get(dtype, T.UINT8)


def _scale(x, encode, emit, u, saturate, rounding):
    # E8M0 has the binary32 exponent bias. Code zero denotes 2^-127
    # (a binary32 subnormal), and 255 denotes NaN.
    if not encode:
        exp = emit('Cast', x, to=T.UINT32)
        bits = emit('BitShift', exp, u(23), direction='LEFT')
        bits = emit('Where', emit('Equal', exp, u(0)), u(1 << 22), bits)
        bits = emit('Where', emit('Equal', exp, u(255)), u(0x7fc00000), bits)
        return emit('BitCast', bits, to=T.FLOAT)
    bits = emit('BitwiseAnd', emit('BitCast', x, to=T.UINT32), u(0x7fffffff))
    exp = emit('BitShift', bits, u(23), direction='RIGHT')
    if rounding != b'down':
        if rounding not in (b'nearest', b'up'):
            raise ValueError('invalid E8M0 rounding mode')
        # Between 2^-127 and 2^-126 the fraction itself is the significand.
        threshold = (1 << 22) if rounding == b'nearest' else 1
        sub = (3 << 21) if rounding == b'nearest' else (1 << 22) + 1
        bound = emit('Where', emit('Equal', exp, u(0)), u(sub), u(threshold))
        inc = emit('GreaterOrEqual', emit('BitwiseAnd', bits, u(0x7fffff)), bound)
        exp = emit('Where', inc, emit('Add', exp, u(1)), exp)
    code = emit('Min', exp, u(254 if saturate else 255))
    # Check the unrounded input. With saturation disabled, even a value
    # just outside the representable interval must map to NaN.
    special = (emit('Greater', bits, u(0x7f800000)) if saturate else
               emit('Or', emit('Less', bits, u(1 << 22)), emit('Greater', bits, u(254 << 23))))
    return emit('Cast', emit('Where', special, u(255), code), to=T.UINT8)


def floating(x, src, dst, emit, lit, saturate=1, rounding=b'up'):
    """Convert between distinct binary formats with a single nearest-even rounding."""
    if saturate not in (0, 1):
        raise ValueError('saturate must be 0 or 1')
    if src == dst:
        return emit('Identity', x)
    if T.FLOAT16 in (src, dst) and (src in SMALL or dst in SMALL):
        # E8M0 shares the binary32 exponent bias.
        if src == T.FLOAT16:
            return floating(emit('Cast', x, to=T.FLOAT), T.FLOAT, dst, emit, lit, saturate, rounding)
        return emit('Cast', floating(x, src, T.FLOAT, emit, lit), to=dst)
    if E8 in (src, dst):
        if T.FLOAT not in (src, dst):
            raise ValueError('E8M0 requires a binary32 or binary16 peer')
        return _scale(x, dst == E8, emit, lambda v: lit(v, T.UINT32), saturate, rounding)
    if src not in FORMATS or dst not in FORMATS or (src in SMALL and dst in SMALL):
        raise ValueError('unsupported floating conversion')
    small, large = sorted((src, dst), key=lambda t: FORMATS[t][1])
    e, m, bias, kind = FORMATS[small]
    we, wm, wide_bias, _ = FORMATS[large]
    word = _bits(large)
    magbits, wbits = e + m, we + wm
    delta, shift = wide_bias - bias, wm - m
    inf = ((1 << e) - 1) << m
    wide_inf = ((1 << we) - 1) << wm
    maximum = inf - 1 if kind == 'ieee' else (1 << magbits) - 1 - (kind == 'fn')
    nan = inf + (1 << (m-1)) if kind == 'ieee' else (1 << magbits) - 1

    def u(v):
        return lit(v, word)

    def sh(v, k, direction='RIGHT'):
        return emit('BitShift', v, u(k), direction=direction)

    def mask(v, bits):
        return emit('BitwiseAnd', v, u(bits))

    def select(op, v, limit, yes, no):
        return emit('Where', emit(op, v, u(limit)), yes, no)

    bits = x if src in SMALL else emit('BitCast', x, to=_bits(src))
    if src == small:
        bits = emit('Cast', bits, to=word)
        mag = mask(bits, (1 << magbits) - 1)
        sign = sh(mask(bits, 1 << magbits), wbits - magbits, 'LEFT')
        # A subnormal's fraction is at most 23 bits. I2F normalizes it
        # exactly, then the exponent is adjusted by 1 - bias - m.
        fraction = mask(bits, (1 << m) - 1)
        if word == T.UINT64:
            fraction = emit('Cast', fraction, to=T.UINT32)
        sub = emit('BitCast', emit('Cast', fraction, to=T.FLOAT), to=T.UINT32)
        if word == T.UINT64:
            sub = sh(emit('Cast', sub, to=word), wm - 23, 'LEFT')
        adjustment = wide_bias - 127 + 1 - bias - m
        sub = emit('Add' if adjustment >= 0 else 'Sub', sub, u(abs(adjustment) << wm))
        normal = emit('Add', sh(mag, shift, 'LEFT'), u(delta << wm))
        value = select('Less', mag, 1 << m, sub, normal)
        value = select('Equal', mag, 0, u(0), value)
        if kind == 'ieee':
            value = select('Equal', mag, inf, u(wide_inf), value)
        if kind in ('ieee', 'fn'):
            limit = inf if kind == 'ieee' else maximum
            value = select('Greater', mag, limit, u(wide_inf | (1 << (wm-1))), value)
        value = emit('BitwiseOr', sign, value)
        if kind == 'fnuz':
            value = select('Equal', bits, 1 << magbits, u(wide_inf | (1 << (wm-1))), value)
        return emit('BitCast', value, to=dst)

    def rounded(v, amount, below_half):
        # Adding half a unit minus one plus the retained low bit resolves
        # exact halfway cases towards the even result. Carries raise the exponent.
        odd = mask(emit('BitShift', v, amount, direction='RIGHT'), 1)
        return emit('BitShift', emit('Add', emit('Add', v, below_half), odd), amount, direction='RIGHT')

    mag = mask(bits, (1 << wbits) - 1)
    sign = sh(mask(bits, 1 << wbits), wbits - magbits)
    exp = sh(mag, wm)
    normal = rounded(mag, u(shift), u((1 << (shift-1)) - 1))
    normal = emit('Sub', normal, u(delta << m))
    # Include the implicit one for subnormal outputs. Clamp the shift
    # before selection because both branches are evaluated.
    sig = emit('BitwiseOr', mask(mag, (1 << wm)-1), u(1 << wm))
    bounded = emit('Max', emit('Min', exp, u(delta)), u(delta - m))
    amount = emit('Sub', u(delta + 1 + shift), bounded)
    half = emit('BitShift', u(1), emit('Sub', amount, u(1)), direction='LEFT')
    sub = rounded(sig, amount, emit('Sub', half, u(1)))
    sub = select('Less', exp, delta - m, u(0), sub)
    value = select('Greater', exp, delta, normal, sub)
    overflow = inf if kind == 'ieee' else nan
    if kind == 'finite' or (dst in SMALL and saturate):
        overflow = maximum
    if kind == 'fnuz':
        signed = emit('BitwiseOr', sign, value)
        signed = select('Equal', value, 0, u(0), signed)
        over = emit('BitwiseOr', sign, u(maximum)) if saturate else u(1 << magbits)
        code = select('Greater', value, maximum, over, signed)
        code = select('Greater', mag, wide_inf, u(1 << magbits), code)
    else:
        value = select('Greater', value, maximum, u(overflow), value)
        value = select('Greater', mag, wide_inf, u(nan if kind != 'finite' else 0), value)
        code = emit('BitwiseOr', sign, value)
    code = emit('Cast', code, to=_bits(dst))
    return code if dst in SMALL else emit('BitCast', code, to=dst)


def cast(x, src, dst, attrs, emit, lit):
    """Bridge the declared types at a Cast, keeping all computation on the NPU."""
    if src in INTEGER:
        x = integer(x, src, False, emit, lit)
        src = T.INT8 if INTEGER[src][1] else T.UINT8
    if dst in INTEGER:
        if src in SMALL or src == T.DOUBLE:
            raise ValueError('unsupported narrow integer source')
        if src in (T.INT64, T.UINT64, T.UINT32):
            return emit('Cast', emit('BitwiseAnd', x, lit((1 << INTEGER[dst][0]) - 1, src)), to=T.UINT8)
        if src in (T.FLOAT, T.FLOAT16, T.BFLOAT16):
            # A float outside the destination range after truncation has
            # undefined Cast semantics. Choose zero, as in the ONNX evaluator.
            if src != T.FLOAT:
                x = emit('Cast', x, to=T.FLOAT)
            bits, signed = INTEGER[dst]
            bound = 1 << (bits - signed)
            lo = -bound if signed else 0
            valid = emit('And', emit('Greater', x, lit(lo - 1)), emit('Less', x, lit(bound)))
            x = emit('Where', valid, x, lit(0))
        if src != T.INT32:
            x = emit('Cast', x, to=T.INT32)
        return integer(x, dst, True, emit, lit)
    if src in SMALL or dst in SMALL or T.DOUBLE in (src, dst):
        return floating(x, src, dst, emit, lit, attrs.get('saturate', 1), attrs.get('round_mode', b'up'))
    return emit('Cast', x, to=dst)
