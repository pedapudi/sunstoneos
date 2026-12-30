"""Storage conversions lowered to the same typed expressions as the rest of the graph."""
import math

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
    'BFLOAT16': (8, 7, 127, 'ieee'),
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
    return {T.FLOAT: T.UINT32, T.DOUBLE: T.UINT64, T.FLOAT16: T.UINT16, T.BFLOAT16: T.UINT16}.get(dtype, T.UINT8)


def _scale(x, peer, encode, emit, lit, saturate, rounding):
    # E8M0 uses the binary32 exponent bias: code 0 denotes 2^-127 (subnormal
    # in binary32, normal in binary64), and code 255 denotes NaN.
    e, m, bias, _ = FORMATS[peer]
    word = _bits(peer)
    delta = bias - 127
    inf = ((1 << e) - 1) << m
    lo = (delta << m) if delta else (1 << (m - 1))
    hi = (delta + 254) << m

    def u(v):
        return lit(v, word)

    if not encode:
        exp = emit('Cast', x, to=word)
        biased = emit('Add', exp, u(delta)) if delta else exp
        bits = emit('BitShift', biased, u(m), direction='LEFT')
        if not delta:
            bits = emit('Where', emit('Equal', exp, u(0)), u(lo), bits)
        bits = emit('Where', emit('Equal', exp, u(255)), u(inf | (1 << (m - 1))), bits)
        return emit('BitCast', bits, to=peer)
    bits = emit('BitwiseAnd', emit('BitCast', x, to=word), u((1 << (e + m)) - 1))
    exp = emit('BitShift', bits, u(m), direction='RIGHT')
    if rounding != b'down':
        if rounding not in (b'nearest', b'up'):
            raise ValueError('invalid E8M0 rounding mode')
        threshold = (1 << (m - 1)) if rounding == b'nearest' else 1
        if delta:
            bound = u(threshold)
        else:
            # Between 2^-127 and 2^-126 the binary32 fraction itself is the significand.
            sub = (3 << (m - 2)) if rounding == b'nearest' else lo + 1
            bound = emit('Where', emit('Equal', exp, u(0)), u(sub), u(threshold))
        inc = emit('GreaterOrEqual', emit('BitwiseAnd', bits, u((1 << m) - 1)), bound)
        exp = emit('Where', inc, emit('Add', exp, u(1)), exp)
    if delta:
        exp = emit('Where', emit('Less', exp, u(delta)), u(0), emit('Sub', exp, u(delta)))
    code = emit('Min', exp, u(254 if saturate else 255))
    # Check the unrounded input. With saturation disabled, even a value
    # just outside the representable interval must map to NaN.
    special = (emit('Greater', bits, u(inf)) if saturate else
               emit('Or', emit('Less', bits, u(lo)), emit('Greater', bits, u(hi))))
    return emit('Cast', emit('Where', special, u(255), code), to=T.UINT8)


def _widen(bits, src, dst, emit, lit):
    """Widen unsigned floating-point codes already in the destination word type."""
    e, m, bias, kind = FORMATS[src]
    we, wm, wide_bias, _ = FORMATS[dst]
    word = _bits(dst)
    magbits, wbits = e + m, we + wm
    delta, shift = wide_bias - bias, wm - m
    inf = ((1 << e) - 1) << m
    wide_inf = ((1 << we) - 1) << wm
    maximum = inf - 1 if kind == 'ieee' else (1 << magbits) - 1 - (kind == 'fn')

    def u(v):
        return lit(v, word)

    def sh(v, k):
        return emit('BitShift', v, u(k), direction='LEFT')

    def mask(v, b):
        return emit('BitwiseAnd', v, u(b))

    def select(op, v, limit, yes, no):
        return emit('Where', emit(op, v, u(limit)), yes, no)

    mag = mask(bits, (1 << magbits) - 1)
    sign = sh(mask(bits, 1 << magbits), wbits - magbits)
    # A subnormal's fraction is at most 23 bits. I2F normalizes it
    # exactly, then the exponent is adjusted by 1 - bias - m.
    fraction = mask(bits, (1 << m) - 1)
    if word == T.UINT64:
        fraction = emit('Cast', fraction, to=T.UINT32)
    sub = emit('BitCast', emit('Cast', fraction, to=T.FLOAT), to=T.UINT32)
    if word == T.UINT64:
        sub = sh(emit('Cast', sub, to=word), wm - 23)
    adjustment = wide_bias - 127 + 1 - bias - m
    sub = emit('Add' if adjustment >= 0 else 'Sub', sub, u(abs(adjustment) << wm))
    normal = emit('Add', sh(mag, shift), u(delta << wm))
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


def floating(x, src, dst, emit, lit, saturate=1, rounding=b'up'):
    """Convert between distinct binary formats with a single nearest-even rounding."""
    if saturate not in (0, 1):
        raise ValueError('saturate must be 0 or 1')
    if src == dst:
        return emit('Identity', x)
    if src in SMALL and dst in SMALL:
        # Every small format (including E8M0) widens losslessly to binary32.
        return floating(floating(x, src, T.FLOAT, emit, lit), T.FLOAT, dst, emit, lit, saturate, rounding)
    if src in (T.FLOAT16, T.BFLOAT16) and dst in SMALL:
        return floating(emit('Cast', x, to=T.FLOAT), T.FLOAT, dst, emit, lit, saturate, rounding)
    if dst in (T.FLOAT16, T.BFLOAT16) and src in SMALL:
        return emit('Cast', floating(x, src, T.FLOAT, emit, lit), to=dst)
    if {src, dst} == {T.FLOAT16, T.BFLOAT16}:
        return emit('Cast', emit('Cast', x, to=T.FLOAT), to=dst)
    if E8 in (src, dst):
        peer = src if dst == E8 else dst
        if peer not in (T.FLOAT, T.DOUBLE):
            raise ValueError('unsupported E8M0 peer')
        return _scale(x, peer, dst == E8, emit, lit, saturate, rounding)
    if src not in FORMATS or dst not in FORMATS:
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
        return _widen(emit('Cast', bits, to=word), src, dst, emit, lit)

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


_WIDE = {T.INT64, T.UINT64}
_INT_SPEC = {
    T.INT8: (8, True), T.UINT8: (8, False),
    T.INT16: (16, True), T.UINT16: (16, False),
    T.INT32: (32, True), T.UINT32: (32, False),
    T.INT64: (64, True), T.UINT64: (64, False),
}
_INTS = _INT_SPEC.keys() | {T.BOOL}


def wide_cast(src, dst):
    return ((src in _WIDE and dst in (T.FLOAT, T.FLOAT16, T.BFLOAT16)) or
            (dst in _WIDE and src in (T.FLOAT, T.FLOAT16, T.BFLOAT16)) or
            (src in (T.INT32, T.UINT32) and dst == T.BFLOAT16))


def _integer_float(x, src, dst, emit, lit, saturate=1, rounding=b'up'):
    """Normalize a magnitude once. Round before dropping any low bits."""
    if saturate not in (0, 1):
        raise ValueError('saturate must be 0 or 1')

    def u(v):
        return lit(v, T.UINT64)

    def shift(v, k):
        return emit('BitShift', v, u(k), direction='RIGHT')

    signed = src in (T.INT64, T.INT32, T.INT16, T.INT8)
    if src not in _WIDE:
        src = T.INT64 if signed else T.UINT64
        x = emit('Cast', x, to=src)
    mag = x
    if signed:
        mag = emit('Cast', x, to=T.UINT64)
        negative = emit('Less', x, lit(0, src))
        mag = emit('Where', negative, emit('Sub', u(0), mag), mag)
    zeros = emit('Clz', mag)
    norm = emit('BitShift', mag, zeros, direction='LEFT')
    if dst == E8:
        # Nonzero 64-bit integers lie in [1, 2^64-1], so floor exponent 63-zeros
        # maps to E8M0 codes [127, 190] without underflow or overflow.
        exp = emit('Sub', u(190), zeros)
        if rounding != b'down':
            if rounding not in (b'nearest', b'up'):
                raise ValueError('invalid E8M0 rounding mode')
            bound = u(1 << 62 if rounding == b'nearest' else 1)
            inc = emit('GreaterOrEqual', emit('BitwiseAnd', norm, u((1 << 63) - 1)), bound)
            exp = emit('Where', inc, emit('Add', exp, u(1)), exp)
        code = emit('Where', emit('Equal', mag, u(0)), u(0 if saturate else 255), exp)
        return emit('Cast', code, to=T.UINT8)

    e, m, bias, kind = FORMATS[dst]
    cut = 63 - m
    top = shift(norm, cut)
    tail = emit('BitwiseAnd', norm, u((1 << cut) - 1))
    odd = emit('BitwiseAnd', top, u(1))
    increment = shift(emit('Add', tail, emit('Add', odd, u((1 << (cut-1)) - 1))), cut)
    # The leading one contributes one exponent unit. Carry from rounding
    # can supply a second, including overflow to half precision infinity.
    exp = emit('Sub', u(bias + 62), zeros)
    exp = emit('BitShift', exp, u(m), direction='LEFT')
    bits = emit('Add', exp, emit('Add', top, increment))
    bits = emit('Where', emit('Equal', mag, u(0)), u(0), bits)
    over = None
    if dst == T.FLOAT16:
        bits = emit('Min', bits, u(31 << m))
    elif dst in SMALL:
        magbits = e + m
        inf = ((1 << e) - 1) << m
        maximum = inf - 1 if kind == 'ieee' else (1 << magbits) - 1 - (kind == 'fn')
        nan = inf + (1 << (m - 1)) if kind == 'ieee' else (1 << magbits) - 1
        overflow = maximum if (kind == 'finite' or saturate) else (inf if kind == 'ieee' else nan)
        over = emit('Greater', bits, u(maximum))
        bits = emit('Where', over, u(overflow), bits)
    if signed:
        bits = emit('Where', negative, emit('BitwiseOr', bits, u(1 << (e+m))), bits)
    if over is not None and kind == 'fnuz' and not saturate:
        bits = emit('Where', over, u(1 << (e+m)), bits)
    if dst != T.DOUBLE:
        bits = emit('Cast', bits, to=_bits(dst))
    return bits if dst in SMALL else emit('BitCast', bits, to=dst)


def _float_integer(x, src, dst, emit, lit):
    """Shift the normalized significand to integer units, truncating toward zero."""
    if dst not in _INT_SPEC:
        raise ValueError('unsupported float-to-integer destination')
    if src in (T.FLOAT16, T.BFLOAT16):
        src, x = T.FLOAT, emit('Cast', x, to=T.FLOAT)
    def u(v):
        return lit(v, T.UINT64)

    e, m, bias, _ = FORMATS[src]
    width, signed = _INT_SPEC[dst]
    bits = emit('BitCast', x, to=_bits(src))
    if src != T.DOUBLE:
        bits = emit('Cast', bits, to=T.UINT64)
    mag = emit('BitwiseAnd', bits, u((1 << (m+e)) - 1))
    negative = emit('Greater', bits, mag)
    exp = emit('BitShift', mag, u(m), direction='RIGHT')
    sig = emit('BitwiseOr', emit('BitwiseAnd', bits, u((1 << m) - 1)), u(1 << m))
    norm = emit('BitShift', sig, u(63-m), direction='LEFT')
    count = emit('Sub', u(bias+63), emit('Min', exp, u(bias+63)))
    value = emit('BitShift', norm, count, direction='RIGHT')
    limit = 1 << (width - 1 if signed else width)
    over = emit('Greater', exp, u(bias + (width - 2 if signed else width - 1)))
    value = emit('Where', over, u(limit-1), value)
    if signed:
        neg = emit('Where', over, u(limit), emit('Sub', u(0), value))
    else:
        neg = u(0)
    result = emit('Where', negative, neg, value)
    nan = emit('Greater', mag, u(((1 << e) - 1) << m))
    result = emit('Where', nan, u(0), result)
    return result if dst == T.UINT64 else emit('Cast', result, to=dst)


def cast(x, src, dst, attrs, emit, lit):
    """Bridge the declared types at a Cast, keeping all computation on the NPU."""
    if src in INTEGER:
        x = integer(x, src, False, emit, lit)
        src = T.INT8 if INTEGER[src][1] else T.UINT8
    if src in SMALL and dst in (_INTS | INTEGER.keys()):
        # Every small format widens losslessly to binary32.
        return cast(floating(x, src, T.FLOAT, emit, lit), T.FLOAT, dst, attrs, emit, lit)
    if src in _INTS and (dst == T.DOUBLE or dst in SMALL or wide_cast(src, dst)):
        return _integer_float(x, src, dst, emit, lit, attrs.get('saturate', 1), attrs.get('round_mode', b'up'))
    if src == T.DOUBLE and dst == T.BOOL:
        bits = emit('BitCast', x, to=T.UINT64)
        return emit('Greater', emit('BitwiseAnd', bits, lit((1 << 63)-1, T.UINT64)), lit(0, T.UINT64))
    if dst in _INTS and (src == T.DOUBLE or wide_cast(src, dst)):
        return _float_integer(x, src, dst, emit, lit)
    if dst in INTEGER:
        if src in (T.INT64, T.UINT64, T.UINT32):
            return emit('Cast', emit('BitwiseAnd', x, lit((1 << INTEGER[dst][0]) - 1, src)), to=T.UINT8)
        if src in (T.DOUBLE, T.FLOAT, T.FLOAT16, T.BFLOAT16):
            # A float outside the destination range after truncation has
            # undefined Cast semantics. Choose zero, as in the ONNX evaluator.
            bits, signed = INTEGER[dst]
            bound = 1 << (bits - signed)
            lo = -bound if signed else 0
            if src == T.DOUBLE:
                valid = emit('And',
                             double('Greater', (x, lit(float(lo - 1), T.DOUBLE)), {}, emit, lit),
                             double('Less', (x, lit(float(bound), T.DOUBLE)), {}, emit, lit))
                x = emit('Where', valid, _float_integer(x, T.DOUBLE, T.INT32, emit, lit), lit(0, T.INT32))
                return integer(x, dst, True, emit, lit)
            if src != T.FLOAT:
                x = emit('Cast', x, to=T.FLOAT)
            x = emit('Where', emit('IsNaN', x), lit(0), x)
            valid = emit('And', emit('Greater', x, lit(lo - 1)), emit('Less', x, lit(bound)))
            x = emit('Where', valid, x, lit(0))
        if src != T.INT32:
            x = emit('Cast', x, to=T.INT32)
        return integer(x, dst, True, emit, lit)
    if src in SMALL or dst in SMALL or T.DOUBLE in (src, dst):
        return floating(x, src, dst, emit, lit, attrs.get('saturate', 1), attrs.get('round_mode', b'up'))
    return emit('Cast', x, to=dst)


DOUBLE_ARITHMETIC = frozenset({'Add', 'Sub', 'Mul', 'Div'})
DOUBLE_MATH = frozenset({'Log', 'Exp', 'Log1p', 'Expm1', 'Erf'})
DOUBLE_OPS = DOUBLE_ARITHMETIC | DOUBLE_MATH | {
    'Mod', 'Abs', 'Neg', 'IsNaN', 'IsInf', 'Where',
    'Equal', 'Less', 'LessOrEqual', 'Greater', 'GreaterOrEqual',
}


def double(op, args, attrs, emit, lit):
    """Preserve binary64 semantics via UINT64 operations."""
    sign = 1 << 63
    mag = sign - 1
    inf = 0x7ff0000000000000

    def u(v):
        return lit(v, T.UINT64)

    def bits(x):
        return emit('BitCast', x, to=T.UINT64)

    if op == 'IsInf':
        if set(attrs) - {'detect_positive', 'detect_negative'}:
            raise ValueError('unsupported IsInf attribute')
        pos, neg = attrs.get('detect_positive', 1), attrs.get('detect_negative', 1)
        if pos not in (0, 1) or neg not in (0, 1):
            raise ValueError('expected binary IsInf flags')
        b = bits(args[0])
        if pos and neg:
            return emit('Equal', emit('BitwiseAnd', b, u(mag)), u(inf))
        if pos or neg:
            return emit('Equal', b, u(inf if pos else sign | inf))
        return emit('Less', b, u(0))
    if op == 'Mod':
        if set(attrs) - {'fmod'}:
            raise ValueError('unsupported Mod attribute')
        fmod = attrs.get('fmod', 0)
        if fmod not in (0, 1):
            raise ValueError('expected binary Mod fmod flag')
        from fp64 import arithmetic
        return arithmetic('Fmod' if fmod else 'Mod', *args, emit, lit)
    if attrs:
        raise ValueError(f'unsupported {op} attribute')
    if op in DOUBLE_ARITHMETIC:
        from fp64 import arithmetic
        return arithmetic(op, *args, emit, lit)
    if op in DOUBLE_MATH:
        from fp64 import unary
        return unary(op, args[0], emit, lit)
    if op == 'Abs':
        return emit('BitCast', emit('BitwiseAnd', bits(args[0]), u(mag)), to=T.DOUBLE)
    if op == 'Neg':
        return emit('BitCast', emit('BitwiseXor', bits(args[0]), u(sign)), to=T.DOUBLE)
    if op == 'IsNaN':
        return emit('Greater', emit('BitwiseAnd', bits(args[0]), u(mag)), u(inf))
    if op == 'Where':
        cond, x, y = args
        bx = bits(x)
        by = bx if y == x else bits(y)
        return emit('BitCast', emit('Where', cond, bx, by), to=T.DOUBLE)

    x, y = args
    bx = bits(x)
    by = bx if y == x else bits(y)
    mx = emit('BitwiseAnd', bx, u(mag))
    if op == 'Equal' and y == x:
        return emit('LessOrEqual', mx, u(inf))
    my = mx if y == x else emit('BitwiseAnd', by, u(mag))
    if op == 'Equal':
        same = emit('Equal', bx, by)
        both_zero = emit('Equal', emit('BitwiseOr', mx, my), u(0))
        return emit('And', emit('LessOrEqual', mx, u(inf)), emit('Or', same, both_zero))

    # Map non-NaN binary64 values monotonically into UINT64 with -0 and +0 both at 2^63.
    def key(b, m):
        return emit('Where', emit('Less', b, u(sign)), emit('BitwiseOr', b, u(sign)), emit('Sub', u(sign), m))

    ordered = emit('LessOrEqual', emit('Max', mx, my), u(inf))
    kx = key(bx, mx)
    ky = kx if y == x else key(by, my)
    return emit('And', ordered, emit(op, kx, ky))


_IQ4_NL = (-127.0, -104.0, -83.0, -65.0, -49.0, -35.0, -22.0, -10.0,
           1.0, 13.0, 25.0, 38.0, 53.0, 69.0, 89.0, 113.0)
_MXFP4 = (0.0, 1.0, 2.0, 3.0, 4.0, 6.0, 8.0, 12.0,
          0.0, -1.0, -2.0, -3.0, -4.0, -6.0, -8.0, -12.0)
# Block byte size, mode, affine min half, high-bit offset, payload offset, bias or lookup table.
_PACKED = {
    b'gguf:q4_0':   (18, 'nibble', False, None, 2, 8.0),
    b'gguf:q4_1':   (20, 'nibble', True,  None, 4, None),
    b'gguf:q5_0':   (22, 'nibble', False, 2,    6, 16.0),
    b'gguf:q5_1':   (24, 'nibble', True,  4,    8, None),
    b'gguf:q8_0':   (34, 'byte',   False, None, 2, None),
    b'gguf:q8_1':   (36, 'byte',   False, None, 4, None),
    b'gguf:iq4_nl': (18, 'table',  False, None, 2, _IQ4_NL),
    b'gguf:mxfp4':  (17, 'mxfp4',  False, None, 1, _MXFP4),
}
_PACKED_OUTPUTS = {T.FLOAT, T.FLOAT16, T.BFLOAT16, T.DOUBLE}


def packed(x, attrs, size, emit, vector, lit):
    """Lower GGUF 32-element DequantizePacked blocks to typed device expressions."""
    unknown = set(attrs) - {'format', 'shape', 'output_dtype'}
    if unknown:
        raise ValueError(f'unsupported DequantizePacked attribute {sorted(unknown)[0]!r}')
    fmt = attrs.get('format')
    if not isinstance(fmt, bytes) or fmt not in _PACKED:
        raise ValueError('unsupported DequantizePacked format')
    shape = attrs.get('shape')
    if (not isinstance(shape, (list, tuple)) or not 1 <= len(shape) <= 6
            or any(isinstance(d, bool) or not isinstance(d, int) or d <= 0 for d in shape)
            or shape[-1] % 32):
        raise ValueError('DequantizePacked requires a positive rank 1..6 shape ending in a multiple of 32')
    output_dtype = attrs.get('output_dtype', T.FLOAT)
    if isinstance(output_dtype, bool) or output_dtype not in _PACKED_OUTPUTS:
        raise ValueError('unsupported DequantizePacked output_dtype')
    block_bytes, kind, has_min, qh_off, data_off, param = _PACKED[fmt]
    total = math.prod(shape)
    blocks = total // 32
    if isinstance(size, bool) or not isinstance(size, int) or size != blocks * block_bytes:
        raise ValueError('DequantizePacked input byte length disagrees with shape and format')
    width = 8 if output_dtype == T.DOUBLE else 4
    if total * width >= 2**32:
        raise ValueError('DequantizePacked tensor exceeds the address limit')

    def u(v):
        return lit(v, T.UINT32)

    raw = emit('Reshape', x, vector([blocks, block_bytes]))

    def take(offset, count):
        return emit('Slice', raw, vector([offset]), vector([offset + count]), vector([1]))

    def half(offset):
        lo = emit('Cast', take(offset, 1), to=T.UINT32)
        hi = emit('Cast', take(offset + 1, 1), to=T.UINT32)
        bits = emit('BitwiseOr', lo, emit('BitShift', hi, u(8), direction='LEFT'))
        return _widen(bits, T.FLOAT16, T.FLOAT, emit, lit)

    if kind == 'byte':
        val = emit('Cast', emit('BitCast', take(data_off, 32), to=T.INT8), to=T.FLOAT)
    else:
        qs = emit('Cast', take(data_off, 16), to=T.UINT32)
        lo = emit('BitwiseAnd', qs, u(0xf))
        hi = emit('BitShift', qs, u(4), direction='RIGHT')
        q = emit('Concat', lo, hi, axis=1)
        if qh_off is not None:
            qh = emit('Reshape', emit('Cast', take(qh_off, 4), to=T.UINT32), vector([blocks, 4, 1]))
            shifts = vector(list(range(8)), T.UINT32)
            if blocks * 4 > 65535:
                shifts = emit('Expand', shifts, vector([blocks, 4, 8]))
            bit4 = emit('BitShift', emit('BitwiseAnd', emit('BitShift', qh, shifts, direction='RIGHT'),
                                         u(1)), u(4), direction='LEFT')
            q = emit('BitwiseOr', emit('Reshape', q, vector([blocks, 4, 8])), bit4)
            q = emit('Reshape', q, vector([blocks, 32]))
        if kind == 'nibble':
            val = emit('Cast', q, to=T.FLOAT)
            if param is not None:
                val = emit('Sub', val, lit(param))
        else:
            val = emit('Gather', vector(param, T.FLOAT), emit('Cast', q, to=T.INT32), axis=0)

    if kind == 'mxfp4':
        # E=0,1 scales (2^-128, 2^-127) are binary32 subnormals that the A733
        # multiplier would flush to zero. Multiply by 2^4*scale and undo the
        # factor in integer bits so both normal and subnormal outputs stay exact.
        exp = emit('Cast', take(0, 1), to=T.UINT32)
        tiny = emit('Less', exp, u(2))
        adj = emit('Where', tiny, emit('Add', exp, u(3)), emit('Sub', exp, u(1)))
        scale = emit('BitCast', emit('BitShift', adj, u(23), direction='LEFT'), to=T.FLOAT)
        out = emit('Mul', val, scale)
        bits = emit('BitCast', out, to=T.UINT32)
        mag = emit('BitwiseAnd', bits, u(0x7fffffff))
        sign = emit('BitwiseXor', bits, mag)
        e = emit('BitShift', mag, u(23), direction='RIGHT')
        sig = emit('BitwiseOr', emit('BitwiseAnd', mag, u(0x7fffff)), u(0x800000))
        shift = emit('Sub', u(5), emit('Min', e, u(4)))
        sub = emit('BitwiseOr', sign, emit('BitShift', sig, shift, direction='RIGHT'))
        sub = emit('Where', emit('Equal', mag, u(0)), bits, sub)
        scaled = emit('Where', emit('Greater', e, u(4)), emit('Sub', bits, u(4 << 23)), sub)
        out = emit('BitCast', emit('Where', tiny, scaled, bits), to=T.FLOAT)
    else:
        out = emit('Mul', val, half(0))
        if has_min:
            out = emit('Add', out, half(2))

    if list(shape) != [blocks, 32]:
        out = emit('Reshape', out, vector(list(shape)))
    if output_dtype != T.FLOAT:
        out = cast(out, T.FLOAT, output_dtype, {}, emit, lit)
    return out
