"""Encoder entry with paired content and position queries and padded values."""
import numpy as np

from mimus_calibration import calibration, dequantize, projection, scales, second_shift
from feedforward import feedforward, feedforward_scales


def extract(graph):
    xfl, residual, qfl, kfl, vfl, desc, coeffs = calibration(graph)
    # The reference expands each projection into several transpose tiles.
    end = {48: 29, 32: 26}.get(len(desc))
    if not end:
        raise ValueError('unknown entry layout')
    formats, steps = feedforward_scales(desc[:end], coeffs[:5], xfl)
    if formats[-1] != residual:
        raise ValueError('entry residual scale disagrees with its output')
    attention = second_shift(desc[end-2])
    query, value, key = coeffs[5:]
    steps.extend([scales(query, 352, attention, qfl), scales(value, 180, attention, vfl),
                  scales(key, 176, attention, kfl)])
    return [xfl, *formats, attention, qfl, kfl, vfl], steps, []


def qvk(model, layer):
    """Return weight and bias pairs in physical coefficient order."""
    def tensor(name):
        return model[f'encoder.layers.{layer}.self_attn.{name}']

    # The content and position queries share a matrix but have different
    # offsets. Both include the attention scale for a 44-channel head.
    divisor = np.sqrt(44)
    qw = np.tile(dequantize(tensor('linear_q.weight')), (2, 1)).astype(float) / divisor
    bias = tensor('linear_q.bias')[3].astype(float)
    qb = np.concatenate([bias + tensor(f'pos_bias_{c}')[3].ravel() for c in 'uv']) / divisor

    # Each value head carries a constant one after its 44 channels.
    vw = dequantize(tensor('linear_v.weight')).reshape(4, 44, 176)
    vw = np.pad(vw, ((0, 0), (0, 1), (0, 0))).reshape(180, 176)
    vb = tensor('linear_v.bias')[3].reshape(4, 44)
    vb = np.pad(vb, ((0, 0), (0, 1)), constant_values=1).ravel()
    k = dequantize(tensor('linear_k.weight')), tensor('linear_k.bias')[3]
    return (qw.astype('f4'), qb.astype('f4')), (vw, vb), k


def inputs(model, layer, formats, steps, books):
    data = feedforward(model, layer, 'feed_forward1', 'norm_self_att', formats, steps)
    for channel_steps, (weights, bias) in zip(steps[2:], qvk(model, layer)):
        data += projection(channel_steps, weights, bias, formats[6])
    return data
