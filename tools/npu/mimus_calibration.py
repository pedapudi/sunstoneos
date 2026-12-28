"""Decode calibration metadata and quantize Mimus source tensors."""
import math
import struct

import numpy as np


def fraction(peak, limit=15):
    """Signed INT16 power-of-two quantization used by the encoder."""
    if not math.isfinite(peak) or peak < 0:
        raise ValueError('expected a finite activation magnitude')
    return min(limit, 15 - math.ceil(math.log2(peak))) if peak else limit


def sections_of(graph):
    count, = struct.unpack_from('<I', graph, 56)
    return {kind: graph[start:start + size] for kind, start, _, size, *_ in
            struct.iter_unpack('<11I', graph[60:60 + 44 * count])}


def ports(sections):
    """External tensors in layer.h order. Kind 1 is fixed, 2 is half."""
    for kind in (1, 2):
        tensors = []
        for quant, fl in struct.iter_unpack('<36xIi68x', sections[kind]):
            if quant not in (0, 1):
                raise ValueError('expected fixed-point or half tensors')
            tensors.append((1, fl) if quant else (2, 0))
        if not 1 <= len(tensors) <= 8:
            raise ValueError('invalid tensor count')
        yield tensors


def calibration(graph):
    sections = sections_of(graph)
    # Read DFP ports in graph order. The context residual input uses floating point.
    fractions = [fl for tensors in ports(sections) for kind, fl in tensors if kind == 1]
    descriptors = list(struct.iter_unpack('<48I', sections[7]))
    coefficients = [sections[24][start:start + size] for start, size in
                    struct.iter_unpack('<II', sections[23])]
    return *fractions, descriptors, coefficients


def second_shift(desc):
    """Binary exponent of the second operand multiplier (see sp.c)."""
    return ((desc[23] >> 25) | ((desc[27] >> 31) << 7)) - 127


def first_shift(d):
    """Binary exponent of the first operand multiplier."""
    return ((d[2] >> 27) | ((d[15] >> 28 & 3) << 5) | ((d[27] >> 30 & 1) << 7)) - 127


def swish(table, step):
    """Recover the input and output fractional bits as in activation_swish_fractions."""
    def value(index):
        word, = struct.unpack_from('<I', table, 4 * index)
        if not word & 0xfffff:
            return 0.
        return math.ldexp(1 + (word & 32767) / 32768, ((word >> 15) & 31) - 15)

    # |SiLU(x) / SiLU(-x)| = exp(x). The first power of two whose
    # ratio exceeds two is one. SiLU(1) - SiLU(-1) = 1.
    lo, hi = 0, 30 if step == 8 else 15
    while lo < hi:
        mid = (lo + hi) // 2
        i = ((mid - 1) * step) & 511
        if value(i) > 2 * value(i + 512):
            hi = mid
        else:
            lo = mid + 1
    i = ((lo - 1) * step) & 511
    output = round(math.log2(value(i) + value(i + 512)))
    if step == 8:
        # The fused depthwise table clips the input before SiLU.
        pre = output - math.ceil(math.log2(value(255) / 32767))
        return lo, pre, output
    return lo, output


def dictionary(coeff):
    runs = [x + 1 for x in coeff[2:2 + coeff[1]]]
    ranks = [(x >> shift) & 15 for x in coeff[20:24] for shift in (0, 4)]
    return dict(runs=runs, ranks=ranks)


def pack_dictionary(book):
    layout = struct.Struct('<18H8B')
    if book is None:  # Let the native encoder select the dictionary.
        return bytes(layout.size)
    runs = book['runs']
    return layout.pack(*runs, *([0] * (18 - len(runs))), *book['ranks'])


def scales(coeff, channels, xfl, yfl):
    # Each channel ends in a six-byte bias and a binary32 multiplier.
    # Undo the change of units to leave just the calibrated weight step.
    params = (channels * 10 + 63) & ~63
    gains = np.ndarray((channels,), '<f4', coeff, len(coeff) - params + 6, (10,))
    return np.ldexp(gains, xfl - yfl).tolist()


def dequantize(weight):
    codes, steps = weight[3:]
    return codes * steps.astype(np.float32)[:, None]


def projection(steps, weights, bias, xfl):
    scales = np.asarray(steps, dtype='<f4')
    w = np.rint(weights / scales[:, None])
    b = np.rint(np.ldexp(bias, xfl) / scales)
    if not np.isfinite(w).all() or not np.isfinite(b).all():
        raise ValueError('non-finite projection parameters')
    if np.abs(w).max() > 127 or b.min() < -2**31 or b.max() >= 2**31:
        raise ValueError('projection exceeds the calibrated range')
    return w.astype('i1').tobytes() + b.astype('<i4').tobytes() + scales.tobytes()
