"""Factor static ONNX Fourier transforms into batched FP32 matrix products."""
import math

import numpy as np
from onnx import TensorProto as T, helper, numpy_helper


def _scalar(n, i, constants, default=None):
    if len(n.input) <= i or not n.input[i]:
        return default
    t = constants.get(n.input[i])
    if (t is None or t.dims or t.data_type not in (T.INT32, T.INT64)
            or t.data_location or t.external_data or t.HasField('segment')):
        raise ValueError(f'{n.op_type} needs a constant integer scalar at input {i}')
    return numpy_helper.to_array(t).item()


def window(n, constants, version):
    a = {v.name: helper.get_attribute_value(v) for v in n.attribute}
    size = _scalar(n, 0, constants)
    periodic = a.get('periodic', 1)
    if periodic not in (0, 1) or not 1 <= size <= 65535 or size + periodic == 1:
        raise ValueError('expected a nonempty window with a nonzero period fitting a Gather axis')
    angle = math.tau * np.arange(size) / (size - 1 + periodic)
    if n.op_type == 'BlackmanWindow':
        samples = .42 - .5 * np.cos(angle) + .08 * np.cos(2 * angle)
    else:
        alpha, beta = .5, .5
        if n.op_type == 'HammingWindow':
            alpha, beta = (25/46, 21/46) if version < 29 else (a.get('alpha', .54), a.get('beta', .46))
        samples = alpha - beta * np.cos(angle)
    dtype = helper.tensor_dtype_to_np_dtype(a.get('output_datatype', T.FLOAT))
    return numpy_helper.from_array(samples.astype(dtype), n.output[0])


def _radices(length):
    # Two radix-two passes use as many real multiply-adds on complex
    # data as one radix-four pass. Merge them to save a transpose.
    # Put the largest factors first to minimize their twiddle tables.
    factors = []
    p = 2
    while p * p <= length:
        if length % p:
            p += 1
            continue
        r = 4 if p == 2 and length % 4 == 0 else p
        factors.append(r)
        length //= r
    if length > 1 or not factors:
        factors.append(length)
    return sorted(factors, reverse=True)


# Bound synthesized tables by the space for one full radix-four stage
# at the maximum Gather length. A prime must never force unbounded N² storage.
_TABLE_WORDS = 4 * 4 * 65535


def _weights(m, r, width, src, dst, inverse):
    # For each already computed frequency f, combine r subtransforms.
    # Input j contributes exp(±2πi j k / (m*r)) to frequency k = f + m*p.
    # Represent complex multiplication by a real matrix on interleaved pairs.
    if m * r * width * src * dst > _TABLE_WORDS:
        raise ValueError('DFT factor requires an oversized coefficient table')
    k = np.arange(m * width).reshape(width, m).T
    period = m * r
    phase = np.arange(r)[None, :, None] * k[:, None, :] % period
    angle = (math.tau if inverse else -math.tau) * phase / period
    real, imag = np.cos(angle), np.sin(angle)
    # Exact quadrant roots avoid spurious components in DC and Nyquist bins.
    twice = 2 * phase % period
    real[2 * twice == period] = 0
    imag[twice == 0] = 0
    if inverse:
        real /= r
        imag /= r
    w = np.empty((m, r, src, width, dst), np.float32)
    w[:, :, 0, :, 0] = real
    if dst == 2:
        w[:, :, 0, :, 1] = imag
    if src == 2:
        w[:, :, 1, :, 0] = -imag
        if dst == 2:
            w[:, :, 1, :, 1] = real
    return w.reshape(m, r*src, width*dst)


def fourier(n, a, values, constants, version, emit, vector, g, fresh):
    def table(data):
        name = fresh()
        g.initializer.append(numpy_helper.from_array(data, name))
        return name

    def view(x, *shape):
        return emit('Reshape', x, vector(shape))

    x, y = n.input[0], n.output[0]
    dims = [d.dim_value for d in values[x].shape.dim]
    rank = len(dims)
    stft = n.op_type == 'STFT'
    inverse = a.get('inverse', 0)
    half = a.get('onesided', int(stft))
    if (not 2 <= rank <= 6 or min(dims) <= 0 or dims[-1] not in (1, 2)
            or half not in (0, 1) or inverse not in (0, 1) or (half and dims[-1] != 1 + inverse)):
        raise ValueError(f'invalid {n.op_type} signal shape or one-sided transform')
    real_out = half and inverse
    step, frames, win = 0, 1, ''
    if stft:
        if rank != 3:
            raise ValueError('STFT expects a batch of one-dimensional signals')
        axis = 1
        step = _scalar(n, 1, constants)
        win = n.input[2] if len(n.input) > 2 else ''
        shape = [d.dim_value for d in values[win].shape.dim] if win else []
        length = _scalar(n, 3, constants, shape[0] if shape else dims[axis])
        if not 0 < length <= dims[axis] or step <= 0 or (win and shape != [length]):
            raise ValueError('invalid STFT frame length, step or window')
        frames = 1 + (dims[axis] - length) // step
    else:
        axis = a.get('axis', 1) if version < 20 else _scalar(n, 2, constants, -2)
        if not -rank <= axis < rank or axis % rank == rank - 1:
            raise ValueError('DFT requires a signal axis')
        axis %= rank
        length = _scalar(n, 1, constants, 2 * (dims[axis] - 1) if real_out else dims[axis])

    size, src = dims[axis], dims[-1]
    batch = math.prod(dims) // (size * src)
    # Tall gathers use 64-bit indices. Each complex FP32 element
    # needs eight bytes in the device's 32-bit address space.
    if (not 1 <= length <= 65535 or 2 * frames * length > _TABLE_WORDS
            or 8 * batch * max(size, frames * length) >= 2**32):
        raise ValueError('invalid Fourier length, frame index table or FP32 tensor size')
    bins = length // 2 + 1 if half and not inverse else length
    out = 1 if real_out else 2
    order = [j for j in range(rank - 1) if j != axis] + [axis, rank - 1]
    if axis != rank - 2:
        x = emit('Transpose', x, perm=order)
    x = view(x, batch, size, src)

    # One lookup frames the signal and reverses the time digits for
    # decimation in time. Zero padding and conjugation act on this order.
    factors = _radices(length)
    time = np.arange(length).reshape(factors).T.ravel()
    index = np.minimum(time, length - time) if real_out else time
    valid = index < size
    index = np.where(valid, index, 0)
    if frames > 1:
        index = (step * np.arange(frames)[:, None] + index).ravel()
    if size != index.size or not np.array_equal(index, np.arange(size)):
        if batch * max(size, index.size) <= 65535:
            x = emit('Gather', x, table(index.astype(np.int32)), axis=1)
        else:
            # GatherND also addresses tall planes, with a shared time index.
            x = emit('Transpose', x, perm=[1, 0, 2])
            x = emit('GatherND', x, table(index.astype(np.int64)[:, None]))
            x = emit('Transpose', x, perm=[1, 0, 2])
    batch *= frames
    x = view(x, batch, length, src)
    if win:
        w = emit('Gather', win, table(time.astype(np.int32)), axis=0)
        x = emit('Mul', x, view(w, length, 1))
    if real_out or not valid.all():
        scale = np.repeat(valid[:, None], src, axis=1).astype(np.float32)
        if real_out:
            # Mirror the interior bins by conjugation. DC and the
            # Nyquist bin of an even-length transform are purely real.
            scale[:, 1] *= np.sign(length - 2*time)
            scale[time == 0, 1] = 0
        x = emit('Mul', x, table(scale))

    m = 1
    for r in factors:
        last = m * r == length
        width = (bins + m - 1) // m if last else r
        dst = out if last else 2
        rows = batch * length // (m*r)
        weights = _weights(m, r, width, src, dst, inverse)
        x = emit('MatMul', view(x, m, rows, r*src), table(weights))
        # Put the new digit above the low m frequencies. Intermediate
        # rows still carry the remaining time digits of each signal.
        x = view(x, m, rows, width, dst)
        x = emit('Transpose', x, perm=[1, 2, 0, 3] if last else [2, 0, 1, 3])
        if last and width * m > bins:
            x = emit('Slice', view(x, batch, -1, out), vector([0]), vector([bins]), vector([1]))
        m, src = m*r, dst
    if stft:
        emit('Reshape', x, vector([dims[0], frames, bins, out]), dst=y)
    else:
        dims[axis], dims[-1] = bins, out
        x = emit('Reshape', x, vector([dims[i] for i in order]), dst=y if axis == rank - 2 else None)
        if axis != rank - 2:
            emit('Transpose', x, perm=[order.index(i) for i in range(rank)], dst=y)
