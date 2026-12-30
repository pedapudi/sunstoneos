"""Factor static ONNX Fourier transforms into batched FP32 matrix products."""
import math

import numpy as np
from onnx import TensorProto as T, checker, helper, numpy_helper

# The runtime maps graph slots above 0x10000000 in the A733's 32-bit address space.
_DEVICE_BYTES = 2**32 - 0x10000000


def _scalar(n, i, constants, default=None):
    if len(n.input) <= i or not n.input[i]:
        return default
    t = constants.get(n.input[i])
    if (t is None or t.dims or t.data_type not in (T.INT32, T.INT64)
            or t.data_location or t.external_data or t.HasField('segment')):
        raise ValueError(f'{n.op_type} needs a constant integer scalar at input {i}')
    return numpy_helper.to_array(t).item()


def transform_parameters(n, a, src, dst, values, graph, version):
    """Recover only scalar controls forced by the transform dimensions."""
    from tensor_ops import shape

    def arg(i):
        return n.input[i] if i < len(n.input) else ''

    constants = {t.name: t for t in graph.initializer if t.name in n.input}
    for v in graph.input:
        constants.pop(v.name, None)
    if n.op_type == 'DFT':
        if len(src) != len(dst) or len(src) < 2:
            return {}
        changed = [i for i in range(len(src)-1) if src[i] != dst[i]]
        if len(changed) > 1:
            return {}
        if changed or len(src) == 2:
            axis = changed[0] if changed else 0
        elif arg(2):
            axis = _scalar(n, 2, constants)
        else:
            axis = a.get('axis', 1) if version < 20 else -2
        if not -len(src) <= axis < len(src) or axis % len(src) == len(src) - 1:
            return {}
        # A one-sided forward transform drops the parity of the length.
        length = None if a.get('onesided') and not a.get('inverse') else dst[axis]
        return {1: length, 2: axis}

    if len(src) != 3 or len(dst) != 4:
        return {}
    frames, bins = dst[1:3]
    half = a.get('onesided', 1)
    if arg(2):
        lengths = constants[arg(2)].dims if arg(2) in constants else shape(values[arg(2)])
        if len(lengths) != 1:
            return {}
    elif not arg(3) or arg(3) in constants:
        lengths = [_scalar(n, 3, constants, src[1])]
    else:
        lengths = [2*bins-2, 2*bins-1] if half else [bins]
    # frames-1 <= (samples-length)/step < frames. Each possible
    # length yields an integer interval of steps.
    step = _scalar(n, 1, constants) if arg(1) in constants else None
    choices = []
    for length in lengths:
        if not 0 < length <= src[1] or (length//2 + 1 if half else length) != bins:
            continue
        span = src[1] - length
        lo = span // frames + 1
        hi = span // (frames - 1) if frames > 1 else 2**63 - 1
        if lo <= hi and (step is None or lo <= step <= hi):
            choices.append((length, lo, hi))
    if not choices:
        return {}
    length, lo, hi = choices[0]
    return {3: length if len(choices) == 1 else None,
            1: lo if all(left == right == lo for _, left, right in choices) else None}


def window(n, constants, version):
    a = {v.name: helper.get_attribute_value(v) for v in n.attribute}
    size = _scalar(n, 0, constants)
    periodic = a.get('periodic', 1)
    dtype = helper.tensor_dtype_to_np_dtype(a.get('output_datatype', T.FLOAT))
    if periodic not in (0, 1) or size < 1 or size + periodic == 1:
        raise ValueError('expected a nonempty window with a nonzero period')
    if size * dtype.itemsize > checker.MAXIMUM_PROTOBUF:
        raise ValueError('window exceeds the ONNX inline tensor limit')
    angle = math.tau * np.arange(size) / (size - 1 + periodic)
    if n.op_type == 'BlackmanWindow':
        samples = .42 - .5 * np.cos(angle) + .08 * np.cos(2 * angle)
    else:
        alpha, beta = .5, .5
        if n.op_type == 'HammingWindow':
            alpha, beta = (25/46, 21/46) if version < 29 else (a.get('alpha', .54), a.get('beta', .46))
        samples = alpha - beta * np.cos(angle)
    return numpy_helper.from_array(samples.astype(dtype), n.output[0])


def mel_weight_matrix(n, constants, version):
    """Build the triangular filter bank from fixed ONNX scalar controls."""
    from tensor_ops import TYPES
    attrs = {v.name: helper.get_attribute_value(v) for v in n.attribute}
    code = attrs.get('output_datatype', T.FLOAT)
    if version < 17 or code not in TYPES or code == T.BOOL:
        raise ValueError('expected a numeric MelWeightMatrix from opset 17 or later')
    count, length, rate = (_scalar(n, i, constants) for i in range(3))
    edges = [constants.get(k) for k in n.input[3:]]
    if any(t is None or t.dims or t.data_type not in (T.FLOAT16, T.FLOAT, T.DOUBLE, T.BFLOAT16)
           or t.data_location or t.external_data or t.HasField('segment') for t in edges):
        raise ValueError('MelWeightMatrix requires fixed scalar frequency edges')
    low, high = (float(numpy_helper.to_array(t).item()) for t in edges)
    if min(count, length, rate) < 1 or not 0 <= low < high <= rate / 2:
        raise ValueError('invalid MelWeightMatrix size, sample rate or frequency range')
    height = length // 2 + 1
    dtype = helper.tensor_dtype_to_np_dtype(code)
    if max(height * count * dtype.itemsize, (count + 2) * 8) > checker.MAXIMUM_PROTOBUF:
        raise ValueError('MelWeightMatrix exceeds the ONNX inline tensor limit')

    # ONNX spaces count+2 edges in mel units. The multiplicative mel
    # constant cancels when mapping back to Hz. Floor each edge once.
    lo, hi = math.log1p(low / 700), math.log1p(high / 700)
    hz = 700 * np.expm1(lo + np.arange(count + 2) * ((hi - lo) / (count + 2)))
    bins = ((length + 1) * hz // rate).astype(np.int64)
    if bins[-2] >= height or bins[-1] > height:
        raise ValueError('MelWeightMatrix edge outside the spectrum')
    output = np.zeros((height, count), dtype=dtype)
    for i in range(count):
        left, center, right = bins[i:i+3]
        # Coincident bins still have a unit peak.
        if center > left:
            output[left:center, i] = np.arange(center-left) / (center-left)
        output[center, i] = 1
        if right > center:
            output[center+1:right, i] = np.arange(right-center-1, 0, -1) / (right-center)
    return numpy_helper.from_array(output, n.output[0])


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


def _stages(length, src, bins, out):
    # Each stage multiplies m matrices, one per low frequency. In each
    # signal, length/(m*r) groups share a matrix. The product of the six
    # extents counts the real multiply-adds. Only the last may drop bins.
    stages = []
    m = 1
    for r in _radices(length):
        last = m * r == length
        width = (bins + m - 1) // m if last else r
        dst = out if last else 2
        stages.append((length // (m*r), m, r, width, src, dst))
        m, src = m*r, dst
    return stages


def _plan(length, src, bins, out, batch):
    # Reject impossible lengths before factoring a caller-supplied INT64.
    if length < 1 or 4 * batch * length * src >= _DEVICE_BYTES:
        raise ValueError('invalid Fourier length or signal size')

    # Bluestein's circular convolution uses two FFTs and three complex
    # products. Compare real multiply-add counts before allocating any
    # tables. The power-of-two route bounds work and storage by O(N log N).
    direct = _stages(length, src, bins, out)
    size = 1 << (2 * length - 2).bit_length()
    fft = _stages(size, 2, size, 2)
    chirps = [(1, size, 1, 1, src, 2), (1, size, 1, 1, 2, 2), (1, bins, 1, 1, 2, out)]
    products = [*fft, *fft, *chirps]
    if sum(map(math.prod, direct)) <= sum(map(math.prod, products)):
        size, fft, products = length, direct, direct

    # ONNX serializes all inline weights. Count each product's input and
    # output, plus one read and write for every inter-stage transpose.
    # Final placement also needs room for page alignment and commands.
    weights = 4 * sum(math.prod(shape) for _, *shape in products)
    elements = sum(groups * m * (r*c + width*d * (3 if groups > 1 else 1))
                   for groups, m, r, width, c, d in products)
    if weights > checker.MAXIMUM_PROTOBUF or weights + 4 * batch * elements >= _DEVICE_BYTES:
        raise ValueError('Fourier products exceed the ONNX model or NPU address space')
    return size, fft


def _matrix(real, imag, src, dst):
    m, r, width = real.shape
    w = np.empty((m, r, src, width, dst), np.float32)
    w[:, :, 0, :, 0] = real
    if dst == 2:
        w[:, :, 0, :, 1] = imag
    if src == 2:
        w[:, :, 1, :, 0] = -imag
        if dst == 2:
            w[:, :, 1, :, 1] = real
    return w.reshape(m, r*src, width*dst)


def _weights(m, r, width, src, dst, inverse):
    # For each already computed frequency f, combine r subtransforms.
    # Input j contributes exp(±2πi j k / (m*r)) to frequency k = f + m*p.
    # Represent complex multiplication by a real matrix on interleaved pairs.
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
    return _matrix(real, imag, src, dst)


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
    if 4 * batch * size * src >= _DEVICE_BYTES:
        raise ValueError('invalid Fourier length or signal size')
    bins = length // 2 + 1 if half and not inverse else length
    out = 1 if real_out else 2
    work, stages = _plan(length, src, bins, out, batch * frames)
    if 8 * frames * work > checker.MAXIMUM_PROTOBUF:
        raise ValueError('frame indices exceed the ONNX inline tensor limit')
    order = [j for j in range(rank - 1) if j != axis] + [axis, rank - 1]
    if axis != rank - 2:
        x = emit('Transpose', x, perm=order)
    x = view(x, batch, size, src)

    def gather(data, index, rows, count=0):
        axis = int(count != 0)
        if (count or 1) * max(rows, len(index)) <= 65535:
            return emit('Gather', data, table(index.astype(np.int32)), axis=axis)
        # GatherND addresses tall planes. Expand its single index column
        # on the device so even very large batches share the same table.
        idx = index.astype(np.int64, copy=False)[:, None]
        indices = table(idx[None] if count else idx)
        if count > 1:
            indices = emit('Expand', indices, vector([count, len(index), 1]))
        return emit('GatherND', data, indices, batch_dims=axis)

    # One lookup frames the signal and reverses the time digits for
    # decimation in time. Chirp convolution also needs a zero-padded tail.
    rev = np.arange(work).reshape([s[2] for s in stages]).T.ravel()
    time = rev % length if work != length else rev
    index = np.minimum(time, length - time) if real_out else time
    valid = index < size
    index = np.where(valid, index, 0)
    if frames > 1:
        index = (step * np.arange(frames)[:, None] + index).ravel()
    if size != index.size or not np.array_equal(index, np.arange(size)):
        x = gather(x, index, size, batch)
    batch *= frames
    x = view(x, batch, work, src)
    if win:
        w = gather(win, time, length)
        x = emit('Mul', x, view(w, work, 1))
    if real_out or not valid.all():
        scale = np.repeat(valid[:, None], src, axis=1).astype(np.float32)
        if real_out:
            # Mirror the interior bins by conjugation. DC and the
            # Nyquist bin of an even-length transform are purely real.
            scale[:, 1] *= np.sign(length - 2*time)
            scale[time == 0, 1] = 0
        x = emit('Mul', x, table(scale))

    def fft(signal, backward, keep):
        for groups, m, r, width, c, d in stages:
            rows = batch * groups
            weights = _weights(m, r, width, c, d, backward)
            signal = emit('MatMul', view(signal, m, rows, r*c), table(weights))
            # Rotate the next time digit into the matrix columns.
            signal = view(signal, m, rows, width, d)
            signal = emit('Transpose', signal, perm=[1, 2, 0, 3] if groups == 1 else [2, 0, 1, 3])
        signal = view(signal, batch, m * width, d)
        if m * width > keep:
            signal = emit('Slice', signal, vector([0]), vector([keep]), vector([1]))
        return signal

    def rotate(signal, z, c, d):
        z = z[:, None, None]
        weights = _matrix(z.real, z.imag, c, d)
        signal = emit('Transpose', signal, perm=[1, 0, 2])
        signal = emit('MatMul', signal, table(weights))
        return emit('Transpose', signal, perm=[1, 0, 2])

    if work == length:
        x = fft(x, inverse, bins)
    else:
        # 2jk = j² + k² - (j-k)². The two outer factors are chirps,
        # the third is a fixed convolution kernel at both signed offsets.
        j = np.arange(length)
        chirp = np.exp((1j if inverse else -1j) * math.pi * (j*j % (2*length)) / length)
        kernel = np.zeros(work, np.complex128)
        kernel[j] = kernel[-j] = chirp.conj()
        x = rotate(x, np.where(rev < length, chirp[time], 0), src, 2)
        x = rotate(fft(x, False, work), np.fft.fft(kernel), 2, 2)
        x = fft(gather(x, rev, work, batch), True, bins)
        x = rotate(x, chirp[:bins] / (length if inverse else 1), 2, out)
    if stft:
        emit('Reshape', x, vector([dims[0], frames, bins, out]), dst=y)
    else:
        dims[axis], dims[-1] = bins, out
        x = emit('Reshape', x, vector([dims[i] for i in order]), dst=y if axis == rank - 2 else None)
        if axis != rank - 2:
            emit('Transpose', x, perm=[order.index(i) for i in range(rank)], dst=y)
