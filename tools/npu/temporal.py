"""Temporal depthwise convolution and pointwise residual."""
import numpy as np

from mimus_calibration import (calibration, dequantize, dictionary, pack_dictionary,
                               projection, scales, second_shift, swish)


def extract(graph):
    xfl, yfl, desc, (depth, pointwise) = calibration(graph)
    point = yfl - second_shift(desc[-1])
    acc, pre, silu = swish(depth[-4160:], 8)
    formats = [xfl, acc - xfl, pre, silu, point, yfl]
    return formats, [scales(pointwise, 176, silu, point)], [dictionary(depth)]


def inputs(model, layer, formats, steps, books):
    xfl, wfl, _, silu, _, _ = formats

    def tensor(name):
        return model[f'encoder.layers.{layer}.conv.{name}']

    taps = tensor('depthwise_conv.weight')[3]
    dw = np.rint(np.ldexp(taps, wfl)).clip(-32768, 32767)
    db = np.rint(np.ldexp(tensor('depthwise_conv.bias')[3], xfl + wfl))
    if not np.isfinite(dw).all() or not np.isfinite(db).all():
        raise ValueError(f'non-finite parameters in layer {layer}')
    if db.min() < -2**31 or db.max() >= 2**31:
        raise ValueError(f'layer {layer} exceeds the calibrated range')
    pw = projection(steps[0], dequantize(tensor('pointwise_conv2.weight')),
                    tensor('pointwise_conv2.bias')[3], silu)
    book = pack_dictionary(books[0] if books else None)
    return book + dw.astype('<i2').tobytes() + db.astype('<i4').tobytes() + pw
