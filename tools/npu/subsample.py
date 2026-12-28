"""Fold the feature mask and embedding gain into the Mimus subsampler."""
import math

import numpy as np

from mimus_calibration import calibration, dequantize, dictionary, pack_dictionary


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


def extract(graph):
    xfl, mask, yfl, _, (_, first, second, output, _) = calibration(graph)
    if (xfl, mask, yfl) != (12, 12, -1):
        raise ValueError('unexpected subsampler port scales')
    return [], [], [dictionary(c) for c in (first, second, output)]


def inputs(model, layer, formats, steps, books):
    # The fixed graph sets input and weight fractional bits for each convolution.
    layers = (('conv.0', 12, 13), ('conv.2', 11, 9), ('out', 7, 7))
    data = bytearray()
    for i, (name, input_fl, wfl) in enumerate(layers):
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
        if name == 'conv.0':
            # At most one live feature row reaches a removed output row.
            # Its two parity channels and the bias must lose to the mask
            # even for worst-case INT16 features (Mimus npu_fold_margin.py).
            taps = w[:, :2, 0].astype(np.float64)
            bound = np.maximum(32767*taps, -32768*taps).sum(axis=(1, 2), dtype=np.float64)
            mask = 32767 * w[:, 4, 0].sum(axis=1, dtype=np.float64)
            if (mask + bound + b >= 0).any():
                raise ValueError('folded mask cannot suppress all removed rows')
        data += pack_dictionary(books[i] if books else None)
        data += w.astype('<i2').tobytes() + b.astype('<i4').tobytes()
    return data
