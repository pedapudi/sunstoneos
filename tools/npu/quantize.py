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
        # A zero channel can use any step. Give its bias the widest
        # channel's range, or a unit step if all weights are zero.
        ws[~weights.any(axis=1)] = ws.max() or 1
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
        b = np.rint(bias / (xs * ws))
        if (b < -2**31).any() or (b >= 2**31).any():
            raise ValueError('quantized bias exceeds int32')

        # Follow the Mimus readout order. A static graph shares one input
        # step across rows. The calibration reference uses the original bias.
        x = np.rint(samples * (np.float32(1) / xs)).clip(-32767, 32767)
        sums = x.astype(np.int64) @ w.astype(np.int64).T
        reference = sums.astype(np.float32) * ws * xs + bias
        # Match the output headroom in the Mimus linear simulator study.
        ys = np.float32(float(np.abs(reference).max()) * 1.0001 / 32767)
        if ys == 0:
            raise ValueError('calibration rows must span a nonzero output range')
    return xs, ys, w.astype('i1').tobytes() + b.astype('<i4').tobytes() + ws.astype('<f4').tobytes()


def _array(path):
    with open(path, 'rb') as f:
        return np.lib.format.read_array(f, allow_pickle=False)


def linear(graph, shapes, calibration, weight_scales=None):
    """Import a checked float32 ONNX MatMul followed by a channel bias Add."""
    from onnx import numpy_helper

    matmul, add = graph.node
    params = {t.name: t for t in graph.initializer}
    if (len(graph.input) != 1 or len(params) != 2 or matmul.input[0] != graph.input[0].name
            or matmul.input[1] not in params or matmul.output[0] not in add.input):
        raise ValueError('expected input times constant matrix followed by a bias Add')
    kernel = params.pop(matmul.input[1])
    offset = next(iter(params.values()))
    if offset.name not in add.input:
        raise ValueError('expected Add with a constant bias')
    (rows, width), (out_rows, outputs) = shapes
    if rows != out_rows or tuple(kernel.dims) != (width, outputs) or tuple(offset.dims) != (outputs,):
        raise ValueError('expected input [R,K], weights [K,N], bias [N] and output [R,N]')

    scales = _array(weight_scales) if weight_scales is not None else None
    xs, ys, data = calibrate(_array(calibration), numpy_helper.to_array(kernel).T,
                             numpy_helper.to_array(offset), scales)
    return ['compile', 'linear', str(rows), str(width), str(outputs),
            format(xs, '.9g'), format(ys, '.9g')], data
