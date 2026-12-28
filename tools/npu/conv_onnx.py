"""Quantize one or two independent 3x3 convolutions from checked ONNX."""

import numpy as np
from onnx import helper, numpy_helper


def _parameters(weights, bias, affine, signed):
    scales = list(map(np.float32, affine[::2]))
    zeros = list(map(int, affine[1::2]))
    low, high = (-128, 127) if signed else (0, 255)
    if (not all(np.isfinite(s) and s > 0 for s in scales)
            or not all(low <= z <= high for z in zeros)):
        raise ValueError('expected positive finite scales and zero points in the tensor range')
    xs = scales[0]
    if signed:
        ws = np.abs(weights).max(axis=(1, 2, 3)) / np.float32(127)
        ws[~weights.any(axis=(1, 2, 3))] = ws.max() or 1
        step, wz = ws[:, None, None, None], 0
    else:
        step = ws = scales[1]
        wz = zeros[1]

    with np.errstate(over='raise', invalid='raise', divide='raise'):
        offsets = weights / step
        bias = np.rint(bias / (xs * ws))
    # A half-step tie can round just beyond a UINT8 endpoint. Saturate
    # that tie while rejecting weights outside the endpoint bins.
    if (offsets < low - wz - .5).any() or (offsets > high - wz + .5).any():
        raise ValueError('Conv weights exceed the quantized range')
    codes = (np.rint(offsets) + wz).clip(low, high)
    if (np.abs(codes - wz) > 128).any():
        raise ValueError('Conv weight offsets must be within 128 of the zero point')
    if (bias < -2**31).any() or (bias >= 2**31).any():
        raise ValueError('quantized bias exceeds int32')
    data = codes.astype('i1' if signed else 'u1').tobytes() + bias.astype('<i4').tobytes()
    if signed:
        data += ws.astype('<f4').tobytes()
    args = []
    for scale, zero in zip(scales, zeros):
        args.extend((format(scale, '.9g'), str(zero)))
    return args, data


def convolution(graph, shapes, affine, signed=False):
    """Use one input, weight and output affine per UINT8 branch.
    INT8 branches need input and output affines. Derive one symmetric
    weight scale from the peak magnitude of each output kernel.
    """
    count = len(graph.node)
    step = 4 if signed else 6
    if count not in (1, 2) or (signed and count != 2) or len(affine) != count * step:
        raise ValueError('expected one set of affine parameters per Conv')
    params = {t.name: t for t in graph.initializer}
    if (len(graph.input) != count or len(graph.output) != count or len(params) != 2 * count
            or {name for node in graph.node for name in node.input[1:]} != params.keys()):
        raise ValueError('each Conv requires one image input, constant weights and bias, and one output')
    defaults = dict(kernel_shape=[3, 3], strides=[1, 1], pads=[0, 0, 0, 0],
                    dilations=[1, 1], group=1, auto_pad=b'NOTSET')
    command = ['compile', 'conv' if count == 1 else 'dual-i8' if signed else 'dual-u8']
    data = b''
    for i, node in enumerate(graph.node):
        if any(a.name not in defaults or helper.get_attribute_value(a) != defaults[a.name]
               for a in node.attribute):
            raise ValueError('expected a 3x3 Conv with unit strides and dilation, one group and zero padding')
        if (len(node.input) != 3 or node.input[0] != graph.input[i].name
                or list(node.output) != [graph.output[i].name]):
            raise ValueError('expected independent Conv nodes in graph input and output order')
        batch, channels, height, width = shapes[i]
        output = shapes[count + i]
        outputs = output[1]
        kernel, offset = (params[name] for name in node.input[1:])
        if (batch != 1 or output != (1, outputs, height - 2, width - 2)
                or tuple(kernel.dims) != (outputs, channels, 3, 3) or tuple(offset.dims) != (outputs,)):
            raise ValueError('expected one NCHW image, 3x3 OIHW weights and one bias per output channel')
        weights, bias = numpy_helper.to_array(kernel), numpy_helper.to_array(offset)
        if not np.isfinite(weights).all() or not np.isfinite(bias).all():
            raise ValueError('Conv weights and bias must be finite')
        args, payload = _parameters(weights, bias, affine[i * step:(i + 1) * step], signed)
        command.extend((str(width), str(height), str(channels), str(outputs), *args))
        data += payload
    return command, data
