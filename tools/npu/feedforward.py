#!/usr/bin/env python3
"""Rebuild and compare the second feed-forward stage in all 16 Mimus encoder layers.

The base and overlay .mimus files supply both layer normalizations and
both linear projections. The graph pack supplies fixed-point positions
and channel scales.
"""
from compare_mimus import calibration, compare, projection, second_shift

SLOTS = range(4, 96, 6)


def parameters(graph, model, layer):
    xfl, yfl, desc, (_, first, _, second, _) = calibration(graph)
    norm = second_shift(desc[8])
    # The residual adder aligns x and half the second projection.
    add = desc[18]
    shift = (add[2] >> 27) | ((add[15] >> 28 & 3) << 5) | ((add[27] >> 30 & 1) << 7)
    residual = xfl + shift - 127
    linear2 = residual - second_shift(add) - 1

    def tensor(name):
        return model[f'encoder.layers.{layer}.{name}']

    data = b''.join(tensor(f'{name}.{field}')[3].astype('<f4').tobytes()
                    for name in ('norm_feed_forward2', 'norm_out')
                    for field in ('bias', 'weight'))
    _, linear1, up = projection(first, tensor('feed_forward2.linear1.weight'),
                                tensor('feed_forward2.linear1.bias')[3], xfl=norm)
    swish, _, down = projection(second, tensor('feed_forward2.linear2.weight'),
                                tensor('feed_forward2.linear2.bias')[3], yfl=linear2)
    return (xfl, norm, linear1, swish, linear2, residual, yfl), data + up + down


if __name__ == '__main__':
    compare(__doc__, 'feedforward', SLOTS, parameters)
