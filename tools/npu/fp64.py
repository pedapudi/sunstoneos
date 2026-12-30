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
        for k in (32, 16, 8, 4, 2, 1):
            small = emit('Less', sig, u(1 << (56-k)))
            sig = emit('Where', small, left(sig, k), sig)
            exponent = emit('Where', small, emit('Sub', exponent, u(k)), exponent)
        return sig, exponent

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
        else:
            raise ValueError(f'unsupported DOUBLE arithmetic {op}')
        nan = emit('Or', nan, emit('And', zero, infinite))
        mag = emit('Where', zero, u(0), emit('Where', infinite, u(inf), pack(sig, exp)))
        bits = emit('BitwiseOr', neg, mag)
    return emit('BitCast', emit('Where', nan, u(inf | (one >> 1)), bits), to=T.DOUBLE)
