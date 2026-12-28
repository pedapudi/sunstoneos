#!/usr/bin/env python3
"""Rebuild the Mimus subsampler from base model tensors and pack dictionaries."""
import math

import numpy as np

from compare_mimus import calibration, compare, dequantize, dictionary

SLOTS = (96,)


def fold(weights):
    # The four feature planes hold even and odd rows and columns. The
    # fifth plane suppresses masked rows before ReLU using two negative taps.
    taps = weights.reshape(176, 3, 3)
    kernel = np.zeros((176, 5, 2, 2), dtype=np.float32)
    for row in range(3):
        for col in range(3):
            kernel[:, 2 * (row % 2) + col % 2, row // 2, col // 2] = taps[:, row, col]
    kernel[:, 4, 0, :] = -np.abs(taps).max()
    return kernel


def parameters(graph, model, layer):
    xfl, mask, yfl, _, (_, first, second, output, _) = calibration(graph)
    if (xfl, mask, yfl) != (12, 12, -1):
        raise ValueError('unexpected subsampler port scales')
    # The fixed graph sets the input and weight fractional bits of each convolution.
    layers = (('conv.0', first, xfl, 13), ('conv.2', second, 11, 9), ('out', output, 7, 7))
    data = bytearray()
    for name, coeff, input_fl, wfl in layers:
        prefix = f'encoder.pre_encode.{name}'
        weights = dequantize(model[prefix + '.weight'])
        bias = model[prefix + '.bias'][3]
        if name == 'conv.0':
            weights = fold(weights)
        elif name == 'out':
            # The 1 x 20 projection includes the encoder embedding gain.
            gain = np.float32(math.sqrt(176))
            weights = weights * gain
            bias = bias * gain
        w = np.rint(np.ldexp(weights, wfl))
        if not np.isfinite(w).all() or w.min() < -32768 or w.max() > 32767:
            raise ValueError(f'{name} weight exceeds int16')
        b = np.rint(np.ldexp(bias, input_fl + wfl))
        if not np.isfinite(b).all() or b.min() < -2**31 or b.max() >= 2**31:
            raise ValueError(f'{name} bias exceeds int32')
        data += dictionary(coeff)
        data += w.astype('<i2').tobytes() + b.astype('<i4').tobytes()
    return (), data


if __name__ == '__main__':
    compare(__doc__, 'subsample', SLOTS, parameters)
