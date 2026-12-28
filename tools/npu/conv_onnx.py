"""Quantize independent 3x3 convolutions or two stride-two ReLU stages from checked ONNX."""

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


def convolution(graph, shapes, affine, signed=False, chain=False):
    """Use one input, weight and output affine per UINT8 branch.
    INT8 branches need input and output affines. Derive one symmetric
    weight scale from the peak magnitude of each output kernel.
    """
    nodes = graph.node[::2] if chain else graph.node
    count = len(nodes)
    step = 4 if signed else 6
    if count not in (1, 2) or len(affine) != count * step:
        raise ValueError('expected one set of affine parameters per Conv')
    params = {t.name: t for t in graph.initializer}
    pairs = 1 if chain else count
    if (len(graph.input) != pairs or len(graph.output) != pairs or len(params) != 2 * count
            or {name for node in nodes for name in node.input[1:]} != params.keys()):
        raise ValueError('each Conv requires one image input, constant weights and bias, and one output')
    defaults = dict(kernel_shape=[3, 3], strides=[1, 1], pads=[0, 0, 0, 0],
                    dilations=[1, 1], group=1, auto_pad=b'NOTSET')
    names = ('conv-i8', 'dual-i8') if signed else ('conv', 'dual-u8')
    command = ['compile', 'subsample2' if chain else names[count - 1]]
    sources = [v.name for v in graph.input]
    targets = [v.name for v in graph.output]
    if chain:
        relu, final = graph.node[1::2]
        if shapes != [(1, 1, 8, 8), (1, 2, 2, 2)] or final.output[0] != targets[0]:
            raise ValueError('expected two stride-two Conv-ReLU stages from 1x8x8 to 2x2x2')
        sources.append(relu.output[0])
        targets = [relu.input[0], final.input[0]]
        shapes = [shapes[0], (1, 2, 4, 4), (1, 2, 4, 4), shapes[1]]
    expected = dict(defaults, strides=[2, 2], pads=[1]*4) if chain else defaults
    data = b''
    for i, node in enumerate(nodes):
        attrs = defaults | {a.name: helper.get_attribute_value(a) for a in node.attribute}
        if attrs != expected:
            raise ValueError('unexpected Conv attributes for this topology')
        if len(node.input) != 3 or node.input[0] != sources[i] or list(node.output) != [targets[i]]:
            raise ValueError('unexpected Conv operand order')
        batch, channels, height, width = shapes[i]
        output = shapes[count + i]
        outputs = output[1]
        kernel, offset = (params[name] for name in node.input[1:])
        if (batch != 1 or (not chain and output != (1, outputs, height - 2, width - 2))
                or tuple(kernel.dims) != (outputs, channels, 3, 3) or tuple(offset.dims) != (outputs,)):
            raise ValueError('expected one NCHW image, 3x3 OIHW weights and one bias per output channel')
        weights, bias = numpy_helper.to_array(kernel), numpy_helper.to_array(offset)
        if not np.isfinite(weights).all() or not np.isfinite(bias).all():
            raise ValueError('Conv weights and bias must be finite')
        args, payload = _parameters(weights, bias, affine[i * step:(i + 1) * step], signed)
        command.extend((str(width), str(height), str(channels), str(outputs), *args))
        data += payload
    return command, data
