"""The two Mimus feed-forward blocks share the same residual computation."""
from mimus_calibration import (calibration, dequantize, first_shift, projection,
                               scales, second_shift, swish)


def feedforward_scales(desc, coeffs, residual):
    _, first, activation, second, _ = coeffs
    norm = second_shift(desc[8])
    linear1, silu = swish(activation, 16)
    # The residual adder aligns x and half the second projection.
    linear2 = residual - second_shift(desc[18]) - 1
    steps = [scales(first, 704, norm, linear1), scales(second, 176, silu, linear2)]
    return (norm, linear1, silu, linear2), steps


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
    residual = xfl + first_shift(desc[18])
    formats, steps = feedforward_scales(desc, coeffs, residual)
    return [xfl, *formats, residual, yfl], steps, []


def inputs(model, layer, formats, steps, books):
    return feedforward(model, layer, 'feed_forward2', 'norm_out', formats, steps)
