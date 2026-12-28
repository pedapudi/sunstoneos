#!/usr/bin/env python3
"""Rebuild and compare the 16 Mimus depthwise and pointwise graphs.

Supply the base and overlay .mimus files and the Mimus tensor reader
(sunstoneos/tools/npu-mimus-linear.py). They provide all weights and biases.
The reference pack supplies calibration (fixed-point positions and channel
scales) and compression dictionaries. This checks compilation with the
existing calibration. It does not recalibrate the model.
"""
import math
import struct

import numpy as np

from compare_mimus import calibration, compare, projection, second_shift

SLOTS = range(3, 96, 6)  # One temporal graph per encoder layer.


def activation_scales(table, accumulator_fl):
    """Recover fractional bits from the packed SiLU calibration table."""
    def value(index):
        word, = struct.unpack_from('<I', table, 4 * index)
        if not word & 0xfffff:
            return 0.
        magnitude = math.ldexp(1 + (word & 32767) / 32768, ((word >> 15) & 31) - 15)
        return -magnitude if word & 0x100000 else magnitude

    # At x = 1, SiLU(x) - SiLU(-x) = 1. At the
    # positive limit SiLU reaches the pre-activation clamp. If the
    # table saturates, choose the smallest shift that reaches its limit.
    i = ((accumulator_fl - 1) & 63) * 8
    silu = round(math.log2(value(i) - value(i + 512)))
    pre = silu - math.ceil(math.log2(value(255) / 32767))
    return pre, silu


def parameters(graph, model, layer):
    xfl, yfl, desc, (depth, pointwise) = calibration(graph)
    point = yfl - second_shift(desc[-1])

    def tensor(name):
        return model[f'encoder.layers.{layer}.conv.{name}']

    taps = tensor('depthwise_conv.weight')[3]
    wfl = 15 - math.ceil(math.log2(np.abs(taps).max()))
    pre, silu = activation_scales(depth[-4160:], xfl + wfl)
    dw = np.rint(np.ldexp(taps, wfl)).clip(-32768, 32767)
    db = np.rint(np.ldexp(tensor('depthwise_conv.bias')[3], xfl + wfl))

    if not np.isfinite(dw).all() or not np.isfinite(db).all():
        raise ValueError(f'non-finite parameters in layer {layer}')
    if db.min() < -2**31 or db.max() >= 2**31:
        raise ValueError(f'layer {layer} exceeds the calibrated range')
    _, _, pw = projection(pointwise, tensor('pointwise_conv2.weight'),
                          tensor('pointwise_conv2.bias')[3], xfl=silu, yfl=point)

    runs = [x + 1 for x in depth[2:2 + depth[1]]]
    ranks = bytes((x >> shift) & 15 for x in depth[20:24] for shift in (0, 4))
    data = struct.pack('<18H', *runs, *([0] * (18 - len(runs)))) + ranks
    data += dw.astype('<i2').tobytes() + db.astype('<i4').tobytes()
    return (xfl, wfl, pre, silu, point, yfl), data + pw


if __name__ == '__main__':
    compare(__doc__, 'temporal', SLOTS, parameters)
