"""Lower binary64 arithmetic to unsigned NPU operations with one final rounding."""
from onnx import TensorProto as T


def arithmetic(op, x, y, emit, lit):
    sign, one = 1 << 63, 1 << 52
    inf = 2047 * one
    # Exponents stay positive in unsigned arithmetic, even for a squared
    # minimum subnormal. All paths hand the packer a biased exponent plus pad.
    pad = 4096

    def u(n):
        return lit(n, T.UINT64)

    def mask(a, bits):
        return emit('BitwiseAnd', a, u(bits))

    def left(a, k):
        return emit('BitShift', a, u(k), direction='LEFT')

    def right(a, k):
        return emit('BitShift', a, u(k), direction='RIGHT')

    def bit(cond):
        return emit('Where', cond, u(1), u(0))

    def jam(a, count):
        # Retain whether any discarded bit was set, including underflow.
        k = emit('Min', count, u(56))
        high = emit('BitShift', a, k, direction='RIGHT')
        restored = emit('BitShift', high, k, direction='LEFT')
        return emit('BitwiseOr', high, emit('Where', emit('Equal', a, restored), u(0), u(1)))

    def normalize(sig, exponent):
        # Move the leading one to bit 55. Zero is handled separately.
        k = emit('Sub', emit('Clz', sig), u(8))
        return emit('BitShift', sig, k, direction='LEFT'), emit('Sub', exponent, k)

    def unpack(mag, normal):
        e = right(mag, 52)
        frac = mask(mag, one-1)
        hidden = emit('Where', emit('Equal', e, u(0)), u(0), u(one))
        sig = left(emit('BitwiseOr', frac, hidden), 3)
        exp = emit('Add', emit('Max', e, u(1)), u(pad))
        if not normal:
            return sig, exp
        sig, exp = normalize(sig, exp)
        # Division executes for masked-out lanes too. Supply a safe divisor.
        return emit('Max', right(sig, 3), u(one)), exp

    def pack(sig, exp):
        # Three low bits carry guard, round and sticky. Shift before rounding
        # for subnormals. Adding the hidden bit carries into the exponent.
        biased = emit('Max', exp, u(pad+1))
        sig = jam(sig, emit('Sub', biased, exp))
        mant = right(sig, 3)
        threshold = emit('Sub', u(4), mask(mant, 1))
        inc = bit(emit('Greater', mask(sig, 7), threshold))
        field = left(emit('Sub', biased, u(pad+1)), 52)
        result = emit('Add', field, emit('Add', mant, inc))
        return emit('Where', emit('GreaterOrEqual', exp, u(pad+2047)), u(inf), result)

    a = emit('BitCast', x, to=T.UINT64)
    b = a if x == y else emit('BitCast', y, to=T.UINT64)
    if op == 'Sub':
        b = emit('BitwiseXor', b, u(sign))
    ma, mb = mask(a, sign-1), mask(b, sign-1)
    hi, lo = emit('Max', ma, mb), emit('Min', ma, mb)
    nan = emit('Greater', hi, u(inf))
    neg = mask(emit('BitwiseXor', a, b), sign)
    if op in ('Add', 'Sub'):
        different = emit('Equal', neg, u(sign))
        neg = mask(emit('Where', emit('Less', ma, mb), b, a), sign)
        high, eh = unpack(hi, False)
        low, el = unpack(lo, False)
        low = jam(low, emit('Sub', eh, el))
        total = emit('Where', different, emit('Sub', high, low), emit('Add', high, low))
        carry = bit(emit('GreaterOrEqual', total, u(1 << 56)))
        sig, exp = normalize(jam(total, carry), emit('Add', eh, carry))
        mag = emit('Where', emit('Equal', hi, u(inf)), u(inf), pack(sig, exp))
        # Only two negative zeros can sum to a negative zero.
        zero = mask(emit('BitwiseAnd', a, b), sign)
        bits = emit('Where', emit('Equal', total, u(0)), zero, emit('BitwiseOr', neg, mag))
        nan = emit('Or', nan, emit('And', different, emit('Equal', lo, u(inf))))
    else:
        m, e = unpack(ma, True)
        n, f = (m, e) if x == y else unpack(mb, True)
        if op == 'Mul':
            # Exact 53 by 53 product. The two cross products fit in 54 bits.
            low32 = (1 << 32) - 1
            a0, a1 = mask(m, low32), right(m, 32)
            b0, b1 = mask(n, low32), right(n, 32)
            p = emit('Mul', a0, b0)
            cross = emit('Add', emit('Mul', a0, b1), emit('Mul', a1, b0))
            mid = emit('Add', right(p, 32), cross)
            low = emit('BitwiseOr', mask(p, low32), left(mid, 32))
            high = emit('Add', emit('Mul', a1, b1), right(mid, 32))
            # Leading bit 104 or 105. Merge the top 56 or 57 bits and jam the rest.
            carry = right(high, 41)
            sig = emit('BitwiseOr', left(high, 15), jam(low, u(49)))
            sig = jam(sig, carry)
            exp = emit('Sub', emit('Add', emit('Add', e, f), carry), u(pad+1023))
            zero, infinite = emit('Equal', lo, u(0)), emit('Equal', hi, u(inf))
        elif op == 'Div':
            # Extract quotient digits in base 2^11. The remainder is less
            # than a 53-bit divisor so every intermediate fits in 64 bits.
            small = emit('Less', m, n)
            r = emit('Sub', emit('Where', small, left(m, 1), m), n)
            exp = emit('Sub', emit('Add', e, u(pad+1023)), emit('Add', f, bit(small)))
            sig = u(1)
            for _ in range(5):
                num = left(r, 11)
                digit = emit('Div', num, n)
                r = emit('Sub', num, emit('Mul', digit, n))
                sig = emit('BitwiseOr', left(sig, 11), digit)
            sig = emit('BitwiseOr', sig, bit(emit('Greater', r, u(0))))
            zero = emit('Or', emit('Equal', ma, u(0)), emit('Equal', mb, u(inf)))
            infinite = emit('Or', emit('Equal', ma, u(inf)), emit('Equal', mb, u(0)))
        elif op in ('Mod', 'Fmod'):
            # Invalid when either operand is NaN, x is infinite, or y is zero.
            nan = emit('Or', nan, emit('Or', emit('Equal', ma, u(inf)), emit('Equal', mb, u(0))))
            # The largest finite exponent gap is 1023 - (-1074).
            gap = emit('Sub', emit('Max', e, f), f)
            rem = emit('ModShift', m, n, gap)
            sig, exp = normalize(left(rem, 3), f)
            mag = emit('Where', emit('Equal', rem, u(0)), u(0), pack(sig, exp))
            trunc = emit('Where', emit('Less', ma, mb), a, emit('BitwiseOr', mask(a, sign), mag))
            if op == 'Fmod':
                bits = trunc
            else:
                trunc_zero = emit('Equal', mask(trunc, sign-1), u(0))
                # Floor uses the divisor's sign. For a nonzero remainder
                # of the opposite sign, add the divisor with one rounding.
                adjust = emit('Equal', neg, u(sign))
                t = emit('BitCast', trunc, to=T.DOUBLE)
                shifted = emit('BitCast', arithmetic('Add', t, y, emit, lit), to=T.UINT64)
                bits = emit('Where', trunc_zero, mask(b, sign),
                            emit('Where', adjust, shifted, trunc))
        else:
            raise ValueError(f'unsupported DOUBLE arithmetic {op}')
        if op in ('Mul', 'Div'):
            nan = emit('Or', nan, emit('And', zero, infinite))
            mag = emit('Where', zero, u(0), emit('Where', infinite, u(inf), pack(sig, exp)))
            bits = emit('BitwiseOr', neg, mag)
    return emit('BitCast', emit('Where', nan, u(inf | (one >> 1)), bits), to=T.DOUBLE)


_LN2_HI = float.fromhex('0x1.62e42feep-1')         # 32-bit exact split: k * _LN2_HI exact for |k| < 2^21
_LN2_LO = float.fromhex('0x1.a39ef35793c76p-33')   # _LN2_HI + _LN2_LO = ln(2) to 85 bits
_INV_LN2 = float.fromhex('0x1.71547652b82fep+0')   # 1 / ln(2)
_ROUND_MAGIC = float.fromhex('0x1.8p+52')          # 2^52 + 2^51 (ULP = 1 for |s| < 2^51)
_INT_MAGIC = float.fromhex('0x1.0000000000800p+52')  # 2^52 + 2048

# 2 * B_{2n} / (2n)! for n = 1..6: on |r| <= ln(2)/2, |Delta c(r)| <= 9.65e-18.
_EXP_Q = (1 / 6, -1 / 360, 1 / 15120, -1 / 604800, 1 / 23950080, -691 / 653837184000)
# 2 / (2n + 1) for n = 1..9: on |s| <= 3 - 2*sqrt(2), |Delta ln(1+f)| <= 8.22e-18.
_LOG_P = tuple(2 / (2 * n + 1) for n in range(1, 10))


def unary(op, x, emit, lit):
    """Approximate binary64 Exp, Expm1, Log and Log1p via fp64.arithmetic and UINT64 ops."""
    if op not in ('Exp', 'Expm1', 'Log', 'Log1p'):
        raise ValueError(f'unsupported DOUBLE unary op {op!r}')

    sign = 1 << 63
    mag_mask = sign - 1
    one_bits = 0x3ff0000000000000
    neg_one_bits = 0xbff0000000000000
    inf = 0x7ff0000000000000
    ninf = sign | inf
    qnan = 0x7ff8000000000000
    frac_mask = (1 << 52) - 1
    tiny = 0x3c90000000000000        # 2^-54: exp(x)=1, expm1(x)=log1p(x)=x to < 0.25 ULP
    quarter = 0x3fd0000000000000     # 0.25
    sqrt2_frac = 0x0006a09e667f3bcd  # frac(sqrt(2))
    exp_hi = 0x4086300000000000      # 710.0 > ln(DBL_MAX)
    exp_lo = 0x4087500000000000      # 746.0 > -ln(2^-1075)
    bias = 2048

    def u(v):
        return lit(v, T.UINT64)

    def d(v):
        return lit(v, T.DOUBLE)

    def add(a, b):
        return arithmetic('Add', a, b, emit, lit)

    def sub(a, b):
        return arithmetic('Sub', a, b, emit, lit)

    def mul(a, b):
        return arithmetic('Mul', a, b, emit, lit)

    def div(a, b):
        return arithmetic('Div', a, b, emit, lit)

    def select_d(cond, a, b):
        return emit('BitCast', emit('Where', cond, emit('BitCast', a, to=T.UINT64),
                                    emit('BitCast', b, to=T.UINT64)), to=T.DOUBLE)

    def scale_pow2(val, k_off):
        # Split k = k_off - 2048 into floor(k/2) + ceil(k/2) so both powers of two
        # are normal binary64 values; the second Mul handles gradual underflow/overflow.
        half = emit('BitShift', k_off, u(1), direction='RIGHT')
        other = emit('Sub', k_off, half)
        p1 = emit('BitCast', emit('BitShift', emit('Sub', half, u(1)), u(52), direction='LEFT'), to=T.DOUBLE)
        p2 = emit('BitCast', emit('BitShift', emit('Sub', other, u(1)), u(52), direction='LEFT'), to=T.DOUBLE)
        return mul(mul(val, p1), p2)

    def i2d(k_off):
        bits = emit('BitwiseOr', u(0x4330000000000000), k_off)
        return sub(emit('BitCast', bits, to=T.DOUBLE), d(_INT_MAGIC))

    bx = emit('BitCast', x, to=T.UINT64)
    mx = emit('BitwiseAnd', bx, u(mag_mask))
    is_nan = emit('Greater', mx, u(inf))
    is_neg = emit('GreaterOrEqual', bx, u(sign))
    is_tiny = emit('Less', mx, u(tiny))

    if op in ('Exp', 'Expm1'):
        # Guard eager reduction against overflow, underflow, Inf and NaN.
        safe_x = emit('BitCast', emit('Where', emit('GreaterOrEqual', mx, u(exp_lo)), u(0), bx), to=T.DOUBLE)
        s = mul(safe_x, d(_INV_LN2))
        m = add(s, d(_ROUND_MAGIC))
        k_double = sub(m, d(_ROUND_MAGIC))
        k_off = emit('Sub', emit('BitCast', m, to=T.UINT64), u(0x4338000000000000 - bias))
        r_hi = sub(safe_x, mul(k_double, d(_LN2_HI)))
        r_lo = mul(k_double, d(_LN2_LO))
        r = sub(r_hi, r_lo)

        # e^r - 1 = r + r*t / (2 - t), t = r - r^2 * Q(r^2).
        z = mul(r, r)
        q = d(_EXP_Q[-1])
        for coeff in reversed(_EXP_Q[:-1]):
            q = add(d(coeff), mul(z, q))
        t = sub(r, mul(z, q))
        expm1_r = add(r, div(mul(r, t), sub(d(2.0), t)))

        exp_val = scale_pow2(add(d(1.0), expm1_r), k_off)
        if op == 'Exp':
            res = emit('BitCast', exp_val, to=T.UINT64)
            res = emit('Where', is_tiny, u(one_bits), res)
            under = emit('And', is_neg, emit('GreaterOrEqual', mx, u(exp_lo)))
            over = emit('And', emit('Less', bx, u(sign)), emit('GreaterOrEqual', mx, u(exp_hi)))
            res = emit('Where', under, u(0), res)
            res = emit('Where', over, u(inf), res)
            return emit('BitCast', emit('Where', is_nan, u(qnan), res), to=T.DOUBLE)

        # For k == 0, expm1_r avoids subtracting 1. For k != 0, Sterbenz's lemma
        # guarantees exp_val - 1 has no cancellation on [0.5, 2].
        expm1_val = select_d(emit('Equal', k_off, u(bias)), expm1_r, sub(exp_val, d(1.0)))
        res = emit('BitCast', expm1_val, to=T.UINT64)
        res = emit('Where', is_tiny, bx, res)
        under = emit('And', is_neg, emit('GreaterOrEqual', mx, u(exp_lo)))
        over = emit('And', emit('Less', bx, u(sign)), emit('GreaterOrEqual', mx, u(exp_hi)))
        res = emit('Where', under, u(neg_one_bits), res)
        res = emit('Where', over, u(inf), res)
        return emit('BitCast', emit('Where', is_nan, u(qnan), res), to=T.DOUBLE)

    # Shared reduction + polynomial for Log and Log1p.
    def reduce_pos(bu):
        e = emit('BitShift', bu, u(52), direction='RIGHT')
        frac = emit('BitwiseAnd', bu, u(frac_mask))
        # Normalize 52-bit subnormals to bit 52 (1..52 shifts).
        shift = emit('Sub', emit('Clz', frac), u(11))
        v = emit('BitShift', frac, shift, direction='LEFT')
        is_sub = emit('Equal', e, u(0))
        norm_frac = emit('Where', is_sub, emit('BitwiseAnd', v, u(frac_mask)), frac)
        k_off = emit('Where', is_sub, emit('Sub', u(bias - 1022), shift), emit('Add', e, u(bias - 1023)))
        # Center m in [sqrt(2)/2, sqrt(2)) so |s| = |(m-1)/(m+1)| <= 3 - 2*sqrt(2).
        high = emit('GreaterOrEqual', norm_frac, u(sqrt2_frac))
        k_off = emit('Where', high, emit('Add', k_off, u(1)), k_off)
        m_bits = emit('BitwiseOr', emit('Where', high, u(0x3fe0000000000000), u(one_bits)), norm_frac)
        return sub(emit('BitCast', m_bits, to=T.DOUBLE), d(1.0)), k_off

    if op == 'Log':
        bad = emit('Or', emit('Equal', mx, u(0)), emit('Or', is_neg, emit('GreaterOrEqual', mx, u(inf))))
        bu = emit('Where', bad, u(one_bits), bx)
        f, k_off = reduce_pos(bu)
        corr = d(0.0)
    else:
        invalid = emit('Or', is_nan, emit('Or', emit('Equal', bx, u(inf)),
                                          emit('And', is_neg, emit('GreaterOrEqual', mx, u(one_bits)))))
        safe_x = emit('BitCast', emit('Where', invalid, u(0), bx), to=T.DOUBLE)
        small_x = emit('Less', mx, u(quarter))
        # On |x| < 0.25, f = x directly with zero 1 + x rounding error.
        # Outside [-0.25, 0.25], FastTwoSum recovers the exact low part of 1 + x.
        u_val = add(d(1.0), safe_x)
        big_x = emit('GreaterOrEqual', mx, u(one_bits))
        hi_arg = select_d(big_x, safe_x, d(1.0))
        lo_arg = select_d(big_x, d(1.0), safe_x)
        c = sub(lo_arg, sub(u_val, hi_arg))
        f_u, k_u = reduce_pos(emit('BitCast', u_val, to=T.UINT64))
        f = select_d(small_x, safe_x, f_u)
        k_off = emit('Where', small_x, u(bias), k_u)
        corr = select_d(small_x, d(0.0), div(c, u_val))

    # ln(1 + f) = f - s * (f - w * P(w)), s = f / (2 + f), w = s^2.
    s = div(f, add(d(2.0), f))
    w = mul(s, s)
    p = d(_LOG_P[-1])
    for coeff in reversed(_LOG_P[:-1]):
        p = add(d(coeff), mul(w, p))
    ln_m = sub(f, mul(s, sub(f, mul(w, p))))

    k_double = i2d(k_off)
    lo_part = add(mul(k_double, d(_LN2_LO)), ln_m)
    if op == 'Log1p':
        lo_part = add(lo_part, corr)
    val = add(mul(k_double, d(_LN2_HI)), lo_part)
    res = emit('BitCast', val, to=T.UINT64)

    if op == 'Log':
        res = emit('Where', emit('Equal', bx, u(inf)), u(inf), res)
        res = emit('Where', emit('Equal', mx, u(0)), u(ninf), res)
        neg_nonzero = emit('And', is_neg, emit('Greater', mx, u(0)))
        return emit('BitCast', emit('Where', emit('Or', is_nan, neg_nonzero), u(qnan), res), to=T.DOUBLE)

    res = emit('Where', is_tiny, bx, res)
    res = emit('Where', emit('Equal', bx, u(inf)), u(inf), res)
    res = emit('Where', emit('Equal', bx, u(neg_one_bits)), u(ninf), res)
    lt_neg_one = emit('And', is_neg, emit('Greater', mx, u(one_bits)))
    return emit('BitCast', emit('Where', emit('Or', is_nan, lt_neg_one), u(qnan), res), to=T.DOUBLE)


def aggregate(n, values, constants, emit, lit, vector):
    """Lower reductions and stable normalizations before binary64 arithmetic."""
    import numeric
    from double_reduce import extremum, reduction
    op, x = n.op_type, n.input[0]
    if op in ('Min', 'Max', 'Sum', 'Mean'):
        z = x
        for v in n.input[1:]:
            z = (extremum(op, z, v, emit, lit) if op in ('Min', 'Max')
                 else arithmetic('Add', z, v, emit, lit))
        if op == 'Mean' and len(n.input) > 1:
            z = arithmetic('Div', z, lit(len(n.input), T.DOUBLE), emit, lit)
        return z

    t = values[x]
    dims = tuple(d.dim_value for d in t.shape.dim)
    rank = len(dims)
    if not t.HasField('shape') or any(d <= 0 for d in dims):
        raise ValueError(f'{op} requires fixed positive extents')
    attrs = {a.name: a.i for a in n.attribute}
    keep = attrs.get('keepdims', 1)
    if op in ('LogSoftmax', 'Softmax'):
        axes = [attrs.get('axis', -1)]
    else:
        axis = n.input[1] if len(n.input) > 1 else ''
        if axis:
            from onnx import numpy_helper
            if axis not in constants or len(constants[axis].dims) != 1:
                raise ValueError('expected static reduction axes')
            axes = numpy_helper.to_array(constants[axis]).tolist()
        else:
            axes = []
        if not axes:
            if attrs.get('noop_with_empty_axes'):
                return x
            axes = list(range(rank))
    if any(not -rank <= a < rank for a in axes) or keep not in (0, 1):
        raise ValueError(f'invalid {op} axes or output shape')
    axes = [a % rank for a in axes]
    if len(set(axes)) != len(axes):
        raise ValueError(f'duplicate {op} axis')

    def fold(kind, data, keepdims=True):
        return reduction(kind, data, dims, axes, keepdims, emit, lit, vector)

    def calc(kind, *args):
        return numeric.double(kind, args, {}, emit, lit)

    if op not in ('LogSoftmax', 'Softmax', 'ReduceLogSumExp'):
        return fold(op, x, keep)
    peak = fold('ReduceMax', x)
    delta = calc('Sub', x, peak)
    terms = calc('Exp', delta)
    if op == 'Softmax':
        return calc('Div', terms, fold('ReduceSum', terms))
    # Sum the small terms separately so 1 + tiny does not round to 1.
    zero, one = lit(0., T.DOUBLE), lit(1., T.DOUBLE)
    top = calc('Equal', delta, zero)
    small = fold('ReduceSum', calc('Where', top, zero, terms))
    peaks = fold('ReduceSum', calc('Where', top, one, zero))
    log_sum = calc('Log1p', calc('Add', small, calc('Sub', peaks, one)))
    if op == 'LogSoftmax':
        return calc('Sub', delta, log_sum)
    total = calc('Where', calc('IsInf', peak), peak, calc('Add', peak, log_sum))
    return total if keep or not axes else emit('Squeeze', total, vector(axes))
