#!/usr/bin/env python3
"""Rebuild and compare all 16 Mimus attention output and convolution gate graphs.

The base and overlay .mimus files supply the normalization and both
projections. The graph pack supplies fixed-point positions and channel scales.
"""
from compare_mimus import calibration, compare, projection, second_shift

SLOTS = range(2, 96, 6)


def parameters(graph, model, layer):
    xfl, residual, yfl, desc, (attention, _, pointwise) = calibration(graph)
    norm = second_shift(desc[28])

    def tensor(name):
        return model[f'encoder.layers.{layer}.{name}']

    data = b''.join(tensor(f'norm_conv.{field}')[3].astype('<f4').tobytes()
                    for field in ('bias', 'weight'))
    _, project, out = projection(attention, tensor('self_attn.linear_out.weight'),
                                 tensor('self_attn.linear_out.bias')[3], xfl=xfl)
    _, gate, inputs = projection(pointwise, tensor('conv.pointwise_conv1.weight'),
                                 tensor('conv.pointwise_conv1.bias')[3], xfl=norm)
    return (xfl, project, residual, norm, gate, yfl), data + out + inputs


if __name__ == '__main__':
    compare(__doc__, 'context', SLOTS, parameters)
