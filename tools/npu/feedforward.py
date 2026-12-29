"""The two Mimus feed-forward blocks share the same residual computation."""
from mimus_calibration import (calibration, dequantize, first_shift, projection,
                               scales, second_shift, swish)


def feedforward_scales(desc, coeffs, xfl):
    # The two layouts place the sum immediately before the final ten
    # normalization steps. The native layout has no transposes around Swish.
    if len(desc) not in (27, 29):
        raise ValueError('unknown feed-forward layout')
    residual = xfl + first_shift(desc[-11])
    _, first, activation, second, _ = coeffs
    norm = second_shift(desc[8])
    linear1, silu = swish(activation, 16)
    # The residual adder aligns x and half the second projection.
    linear2 = residual - second_shift(desc[-11]) - 1
    steps = [scales(first, 704, norm, linear1), scales(second, 176, silu, linear2)]
    return (norm, linear1, silu, linear2, residual), steps


def feedforward(model, layer, block, final_norm, formats, steps):
    def tensor(name):
        return model[f'encoder.layers.{layer}.{name}']

    data = b''.join(tensor(f'{name}.{field}')[3].astype('<f4').tobytes()
                    for name in (f'norm_{block}', final_norm)
                    for field in ('bias', 'weight'))
    for i in (0, 1):
        name = f'{block}.linear{i + 1}'
        data += projection(steps[i], dequantize(tensor(name + '.weight')),
                           tensor(name + '.bias')[3], formats[1 + 2 * i])
    return data


def extract(graph):
    xfl, yfl, desc, coeffs = calibration(graph)
    formats, steps = feedforward_scales(desc, coeffs, xfl)
    return [xfl, *formats, yfl], steps, []


def inputs(model, layer, formats, steps, books):
    return feedforward(model, layer, 'feed_forward2', 'norm_out', formats, steps)
