#!/usr/bin/env python3
"""Rebuild the first feed-forward block and attention projections in each Mimus layer.

The base and overlay .mimus files supply normalization and projection
parameters. The graph pack supplies fixed-point positions and channel scales.
"""
import numpy as np

from compare_mimus import (calibration, compare, dequantize, projection,
                           quantize_projection, second_shift)
from feedforward import feedforward

SLOTS = range(0, 96, 6)


def parameters(graph, model, layer):
    xfl, residual, qfl, kfl, vfl, desc, coeffs = calibration(graph)
    formats, data = feedforward(model, layer, 'feed_forward1', 'norm_self_att',
                                desc, coeffs[:5], residual)
    attention = second_shift(desc[27])
    query, value, key = coeffs[5:]

    def tensor(name):
        return model[f'encoder.layers.{layer}.self_attn.{name}']

    # The content and position queries share a matrix but have different
    # offsets. Both include the attention scale for a 44-channel head.
    divisor = np.sqrt(44)
    qw = np.tile(dequantize(tensor('linear_q.weight')), (2, 1)).astype(float) / divisor
    bias = tensor('linear_q.bias')[3].astype(float)
    qb = np.concatenate([bias + tensor(f'pos_bias_{c}')[3].ravel() for c in 'uv']) / divisor
    _, _, q = quantize_projection(query, qw.astype('f4'), qb.astype('f4'), xfl=attention, yfl=qfl)

    # Each value head carries a constant one after its 44 channels.
    vw = dequantize(tensor('linear_v.weight')).reshape(4, 44, 176)
    vw = np.pad(vw, ((0, 0), (0, 1), (0, 0))).reshape(180, 176)
    vb = tensor('linear_v.bias')[3].reshape(4, 44)
    vb = np.pad(vb, ((0, 0), (0, 1)), constant_values=1).ravel()
    _, _, v = quantize_projection(value, vw, vb, xfl=attention, yfl=vfl)
    _, _, k = projection(key, tensor('linear_k.weight'), tensor('linear_k.bias')[3],
                         xfl=attention, yfl=kfl)
    return (xfl, *formats, residual, attention, qfl, kfl, vfl), data + q + v + k


if __name__ == '__main__':
    compare(__doc__, 'entry', SLOTS, parameters)
