"""Attention output projection, residual and convolution gate."""
from mimus_calibration import calibration, dequantize, first_shift, projection, scales, second_shift


def extract(graph):
    xfl, residual, yfl, desc, (attention, _, pointwise) = calibration(graph)
    if len(desc) not in (18, 34):
        raise ValueError('unknown context layout')
    # Both layouts end with residual, normalization and the gate.
    project = residual - second_shift(desc[-15])
    norm = second_shift(desc[-6])
    gate = -first_shift(desc[-1])
    steps = [scales(attention, 176, xfl, project), scales(pointwise, 352, norm, gate)]
    return [xfl, project, residual, norm, gate, yfl], steps, []


def inputs(model, layer, formats, steps, books):
    def tensor(name):
        return model[f'encoder.layers.{layer}.{name}']

    data = b''.join(tensor(f'norm_conv.{field}')[3].astype('<f4').tobytes()
                    for field in ('bias', 'weight'))
    for i, name in enumerate(('self_attn.linear_out', 'conv.pointwise_conv1')):
        data += projection(steps[i], dequantize(tensor(name + '.weight')),
                           tensor(name + '.bias')[3], formats[3 * i])
    return data
