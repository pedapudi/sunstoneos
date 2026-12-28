#!/usr/bin/env python3
"""Rebuild and compare the second feed-forward stage in all 16 Mimus encoder layers.

The base and overlay .mimus files supply both layer normalizations and
both linear projections. The graph pack supplies fixed-point positions
and channel scales.
"""
from compare_mimus import calibration, compare, projection, second_shift

SLOTS = range(4, 96, 6)


def feedforward(model, layer, block, final_norm, desc, coeffs, residual):
    _, first, _, second, _ = coeffs
    norm = second_shift(desc[8])
    # The residual adder aligns x and half the second projection.
    linear2 = residual - second_shift(desc[18]) - 1

    def tensor(name):
        return model[f'encoder.layers.{layer}.{name}']

    data = b''.join(tensor(f'{name}.{field}')[3].astype('<f4').tobytes()
                    for name in (f'norm_{block}', final_norm)
                    for field in ('bias', 'weight'))
    _, linear1, up = projection(first, tensor(f'{block}.linear1.weight'),
                                tensor(f'{block}.linear1.bias')[3], xfl=norm)
    swish, _, down = projection(second, tensor(f'{block}.linear2.weight'),
                                tensor(f'{block}.linear2.bias')[3], yfl=linear2)
    return (norm, linear1, swish, linear2), data + up + down


def parameters(graph, model, layer):
    xfl, yfl, desc, coeffs = calibration(graph)
    add = desc[18]
    shift = (add[2] >> 27) | ((add[15] >> 28 & 3) << 5) | ((add[27] >> 30 & 1) << 7)
    residual = xfl + shift - 127
    formats, data = feedforward(model, layer, 'feed_forward2', 'norm_out', desc, coeffs, residual)
    return (xfl, *formats, residual, yfl), data


if __name__ == '__main__':
    compare(__doc__, 'feedforward', SLOTS, parameters)
