"""Calibrate an INT16 projection with symmetric INT8 weights per output."""

import numpy as np


def _validate(samples, weights, bias):
    if samples.ndim != 2 or weights.ndim != 2 or not samples.size or not weights.size:
        raise ValueError('expected nonempty calibration and weight matrices')
    outputs, width = weights.shape
    if samples.shape[1] != width or bias.shape != (outputs,):
        raise ValueError('expected calibration rows [M,K], weights [N,K] and bias [N]')
    if any(a.dtype != np.float32 or not np.isfinite(a).all() for a in (samples, weights, bias)):
        raise ValueError('expected finite float32 samples, weights and bias')


def dfp_weight_scales(first_sample, weights, bias):
    """Derive Mimus channel steps from a projection's first float32 input tile.

    The mixed DFP export retains weights from the initial INT8 pass. That
    pass converts each channel step to bias units and back in float32.
    Later tiles expand activation ranges without changing these steps.
    """
    _validate(first_sample, weights, bias)
    with np.errstate(over='raise', invalid='raise', divide='raise'):
        lo = min(first_sample.min(), np.float32(0))
        hi = max(first_sample.max(), np.float32(0))
        step = (hi - lo) / np.float32(255)
        if step == 0:
            raise ValueError('first input tile must span a nonzero range')
        peak = np.abs(weights).max(axis=1)
        bias_step = (peak / np.float32(127)) * step
        # An all-zero row produces a constant, such as the extra V output
        # in each attention head. Use the signed 16-bit range for its bias.
        zero = peak == 0
        bias_step[zero] = np.abs(bias[zero]) / np.float32(32767)
        bias_step[zero & (bias == 0)] = step
        scales = bias_step / step
        if (scales <= 0).any():
            raise ValueError('channel scale underflow')
        return scales


def calibrate(samples, weights, bias, weight_scales=None):
    """Return the input scale, output scale and stdin bytes for npucc compile linear.

    Supply float32 calibration rows [M,K], weights [N,K] and bias [N].
    Optional scales [N] preserve the channel steps of a quantized model.
    """
    _validate(samples, weights, bias)
    outputs = weights.shape[0]

    ws = weight_scales
    if ws is None:
        ws = np.abs(weights).max(axis=1) / np.float32(127)
        # A constant output needs no weight codes. Set its step after calibration.
        zero = ~weights.any(axis=1)
        ws[zero] = 1
    if (ws.shape != (outputs,) or ws.dtype != np.float32
            or not np.isfinite(ws).all() or (ws <= 0).any()):
        raise ValueError('expected one finite positive float32 scale per output')

    xs = np.abs(samples).max() / np.float32(32767)
    if xs == 0:
        raise ValueError('calibration rows must span a nonzero input range')
    with np.errstate(over='raise', invalid='raise', divide='raise'):
        w = np.rint(weights / ws[:, None])
        if (np.abs(w) > 127).any():
            raise ValueError('weight codes exceed the symmetric INT8 range')
        # Follow the Mimus readout order. A static graph shares one input
        # step across rows. The calibration reference uses the original bias.
        # A subnormal step can overflow the reciprocal even for bounded codes.
        x = samples / xs if xs < np.finfo(np.float32).tiny else samples * (np.float32(1) / xs)
        x = np.rint(x).clip(-32767, 32767)
        sums = x.astype(np.int64) @ w.astype(np.int64).T
        reference = sums.astype(np.float32) * ws * xs + bias
        # Match the output headroom in the Mimus linear simulator study.
        ys = np.float32(float(np.abs(reference).max()) * 1.0001 / 32767)
        if ys == 0:
            raise ValueError('calibration rows must span a nonzero output range')

        if weight_scales is None and zero.any():
            # Encode constants directly in output units, independent of other kernels.
            ws[zero] = min(float(ys) / float(xs), float(np.finfo(np.float32).max))
        # linear.c rounds the channel multiplier once. Its descriptor also
        # stores channel zero with the product rounded before division.
        m = (ws.astype(np.float64) * xs / ys).astype(np.float32)
        step = xs * ws
        if (m.min() < np.finfo(np.float32).tiny or m.max() >= 2
                or not np.finfo(np.float32).tiny <= step[0] / ys < 2):
            raise ValueError('linear requires normal float32 channel multipliers below 2')
        # The simulator rounds both the bias step and quotient to binary32.
        b = np.rint(bias / step)
        if (b < -2**31).any() or (b >= 2**31).any():
            raise ValueError('quantized bias exceeds int32')
    return xs, ys, w.astype('i1').tobytes() + b.astype('<i4').tobytes() + ws.astype('<f4').tobytes()


def _array(path):
    with open(path, 'rb') as f:
        return np.lib.format.read_array(f, allow_pickle=False)


def linear(graph, shapes, shape, calibration, weight_scales=None):
    """Fold a constant weight transpose into an eight-row projection."""
    from onnx import helper, numpy_helper

    params = {t.name: t for t in graph.initializer}
    if len(graph.input) != 1:
        raise ValueError('expected one activation matrix')
    (rows, width), (out_rows, outputs) = shapes
    node = graph.node[0]
    attrs = {a.name: helper.get_attribute_value(a) for a in node.attribute}
    alpha = beta = 1
    transpose = False
    intermediate = {}
    if node.op_type == 'Gemm':
        transpose = attrs.pop('transB', 0)
        if transpose not in (0, 1) or attrs.get('transA', 0):
            raise ValueError('expected Gemm with transA=0 and transB=0 or 1')
        alpha, beta = attrs.get('alpha', 1), attrs.get('beta', 1)
        x, weights = node.input[:2]
        bias = node.input[2] if len(node.input) == 3 else ''
    else:
        add = graph.node[-1] if graph.node[-1].op_type == 'Add' else None
        product = graph.node[-2] if add is not None else graph.node[-1]
        x, weights = product.input
        if node.op_type == 'Transpose':
            if attrs.get('perm', [1, 0]) != [1, 0] or weights != node.output[0]:
                raise ValueError('expected a matrix transpose feeding the constant weight input')
            intermediate[weights] = (width, outputs)
            weights = node.input[0]
            transpose = True
        result = product.output[0]
        bias = ''
        if add is not None:
            intermediate[result] = (rows, outputs)
            if result not in add.input:
                raise ValueError('expected the matrix product to feed the bias Add')
            bias = add.input[1] if add.input[0] == result else add.input[0]
    if x != graph.input[0].name or {weights, bias} - {''} != params.keys():
        raise ValueError('expected input times constant matrix with optional constant bias')
    for value in graph.value_info:
        if shape(value) != intermediate.pop(value.name, None):
            raise ValueError('unexpected projection intermediate')
    kernel = params[weights]
    dims = (outputs, width) if transpose else (width, outputs)
    if rows != out_rows or tuple(kernel.dims) != dims:
        raise ValueError('expected [R,K] times [K,N]')
    w = numpy_helper.to_array(kernel)
    if alpha != 1:
        w = w * alpha
    offset = np.zeros(outputs, dtype=np.float32)
    if bias:
        value = numpy_helper.to_array(params[bias])
        if value.shape not in ((), (1,), (1, 1), (outputs,), (1, outputs)):
            raise ValueError('expected a scalar or one bias per output')
        offset[:] = value.reshape(-1) * beta
    scales = _array(weight_scales) if weight_scales is not None else None
    xs, ys, data = calibrate(_array(calibration), w if transpose else w.T, offset, scales)
    return ['compile', 'linear', str(rows), str(width), str(outputs),
            format(xs, '.9g'), format(ys, '.9g')], data
