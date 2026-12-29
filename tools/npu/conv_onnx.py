"""Quantize independent convolutions or two stride-two ReLU stages from checked ONNX."""

import numpy as np
from onnx import helper, numpy_helper

from quantize import _array


def _affine(values):
    lo = float(values.min(initial=0))
    hi = float(values.max(initial=0))
    scale = np.float32((hi - lo) / 255)
    if not np.isfinite(scale) or scale <= 0:
        raise ValueError('Conv calibration requires a finite nonzero range for each tensor')
    # Use the stored binary32 scale, but round the zero point directly
    # to an integer. Rounding the quotient to binary32 can create a tie.
    return scale, min(255, round(-lo / float(scale)))


def _forward(images, weights, bias, relu, stride, pad):
    if pad:
        images = np.pad(images, ((0, 0), (0, 0), (pad, pad), (pad, pad)))
    patches = np.lib.stride_tricks.sliding_window_view(images, weights.shape[2:], axis=(2, 3))
    patches = patches[:, :, ::stride, ::stride]
    # Fix the float32 reduction order across host BLAS implementations.
    batch, channels, height, width = patches.shape[:4]
    result = np.zeros((batch, len(weights), height, width), dtype=np.float32)
    with np.errstate(over='raise', invalid='raise'):
        for y, x, c in np.ndindex(*weights.shape[2:], weights.shape[1]):
            source = patches[:, :, :, :, y, x] if weights.shape[1] != channels else patches[:, None, c, :, :, y, x]
            result += source * weights[:, c, y, x, None, None]
        result += bias[:, None, None]
    return np.maximum(result, 0) if relu else result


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
    if (bias < -2**31).any() or (bias >= 2**31).any():
        raise ValueError('quantized bias exceeds int32')
    data = codes.astype('i1' if signed else 'u1').tobytes() + bias.astype('<i4').tobytes()
    if signed:
        data += ws.astype('<f4').tobytes()
    args = []
    for scale, zero in zip(scales, zeros):
        args.extend((format(scale, '.9g'), str(zero)))
    return args, data


def convolution(graph, shapes, affine, shape, chain=False, calibration=None, relu=False):
    """Use one input, weight and output affine per UINT8 branch.
    For one input, calibration images can supply all UINT8 ranges.
    INT8 branches need input and output affines. Derive one symmetric
    weight scale from the peak magnitude of each output kernel.
    """
    nodes = graph.node[::2] if chain else graph.node
    count = len(nodes)
    signed = not chain and affine is not None and len(affine) == 4 * count
    step = 4 if signed else 6
    if count not in (1, 2) or (affine is not None and len(affine) != count * step):
        raise ValueError('expected one set of affine parameters per Conv')
    params = {t.name: t for t in graph.initializer}
    pairs = 1 if chain else count
    if (len(graph.input) != pairs or len(graph.output) != pairs or any(len(n.input) not in (2, 3) for n in nodes)
            or {name for node in nodes for name in node.input[1:] if name} != params.keys()):
        raise ValueError('each Conv requires one image, constant weights, optional bias and one output')
    defaults = dict(strides=[1, 1], pads=[0, 0, 0, 0],
                    dilations=[1, 1], group=1, auto_pad=b'NOTSET')
    names = ('conv-i8', 'dual-i8') if signed else ('conv', 'dual-u8')
    command = ['compile', 'subsample2' if chain else names[count - 1]]
    sources = [v.name for v in graph.input]
    targets = [v.name for v in graph.output]
    intermediate = {}
    if chain:
        hidden_relu, final = graph.node[1::2]
        if final.output[0] != targets[0]:
            raise ValueError('expected two stride-two Conv-ReLU stages')
        _, _, height, width = shapes[0]
        kernel = params[nodes[0].input[1]]
        if len(kernel.dims) != 4:
            raise ValueError('expected OIHW Conv weights')
        hidden = (1, kernel.dims[0], (height + 1) // 2, (width + 1) // 2)
        intermediate = {hidden_relu.input[0]: hidden, hidden_relu.output[0]: hidden, final.input[0]: shapes[1]}
        sources.append(hidden_relu.output[0])
        targets = [hidden_relu.input[0], final.input[0]]
        shapes = [shapes[0], hidden, hidden, shapes[1]]
    for value in graph.value_info:
        if shape(value) != intermediate.pop(value.name, None):
            raise ValueError('unexpected Conv intermediate')
    if calibration is not None:
        if pairs != 1 or affine is not None:
            raise ValueError('Conv calibration requires one image input and no explicit affines')
        images = calibration[sources[0]] if isinstance(calibration, dict) else _array(calibration)
        if (images.dtype != np.float32 or not images.size or images.shape[1:] != shapes[0][1:]
                or not np.isfinite(images).all()):
            raise ValueError('expected finite float32 calibration images [N,C,H,W] matching the Conv input')
        source = _affine(images)
    data = b''
    for i, node in enumerate(nodes):
        attrs = defaults | {a.name: helper.get_attribute_value(a) for a in node.attribute}
        if node.input[0] != sources[i] or list(node.output) != [targets[i]]:
            raise ValueError('unexpected Conv operand order')
        batch, channels, height, width = shapes[i]
        output = shapes[count + i]
        outputs = output[1]
        kernel = params[node.input[1]]
        offset = params[node.input[2]] if len(node.input) == 3 and node.input[2] else None
        if len(kernel.dims) != 4:
            raise ValueError('expected OIHW Conv weights')
        k = kernel.dims[2]
        pad, stride = (1, 2) if chain else (0, 1)
        if count == 1:
            if len(attrs['pads']) != 4 or len(attrs['strides']) != 2:
                raise ValueError('expected two spatial axes for Conv')
            pad, stride = attrs['pads'][0], attrs['strides'][0]
            if k not in (1, 3, 5, 7) or not 0 <= pad <= k // 2 or stride not in (1, 2):
                raise ValueError('unsupported Conv geometry')
        elif k != 3:
            raise ValueError('expected 3x3 kernels for paired Conv')
        groups = attrs['group']
        if groups != 1 and (groups != channels or outputs != channels or signed or count != 1):
            raise ValueError('expected a single UINT8 depthwise Conv with one filter per channel')
        if (attrs.pop('kernel_shape', [k]*2) != [k]*2
                or attrs != dict(defaults, group=groups, pads=[pad]*4, strides=[stride]*2)):
            raise ValueError('unexpected Conv attributes for this topology')
        spatial = tuple(1 + (d + 2*pad - k) // stride for d in (height, width))
        if (batch != 1 or output != (1, outputs, *spatial)
                or tuple(kernel.dims) != (outputs, channels // groups, k, k) or
                (offset is not None and tuple(offset.dims) != (outputs,))):
            raise ValueError('expected one NCHW image, square OIHW weights and one bias per output channel')
        weights = numpy_helper.to_array(kernel)
        bias = numpy_helper.to_array(offset) if offset is not None else np.zeros(outputs, dtype=np.float32)
        if not np.isfinite(weights).all() or not np.isfinite(bias).all():
            raise ValueError('Conv weights and bias must be finite')
        if calibration is not None:
            images = _forward(images, weights, bias, chain or relu, stride, pad)
            if isinstance(calibration, dict):
                calibration[targets[i]] = images
            target = _affine(images)
            layer = source + _affine(weights) + target
            source = target
        else:
            layer = affine[i * step:(i + 1) * step]
        args, payload = _parameters(weights, bias, layer, signed)
        command.extend((str(width), str(height), str(channels), str(outputs), *args))
        if count == 1 and (groups != 1 or (k, pad, stride) != (3, 0, 1)):
            command.extend(map(str, (k, pad, stride)))
        if groups != 1:
            command.append(str(groups))
        data += payload
    return command, data
