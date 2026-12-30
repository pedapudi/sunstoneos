"""Lower fixed-length recurrent layers to shared projections and state updates."""
import math

from onnx import TensorProto as T, helper
from import_onnx import _check_unroll, _new_nodes
from tensor_ops import shape


def lower_recurrent(model, index, *, cell_clip=0):
    graph = model.graph
    node = graph.node[index]
    kind = node.op_type
    attr = {a.name: helper.get_attribute_value(a) for a in node.attribute}
    direction = attr.get('direction', b'forward')
    layout = attr.get('layout', 0)
    if (model.opset_import[0].version < 10 or direction not in (b'forward', b'reverse', b'bidirectional')
            or layout not in (0, 1) or attr.get('input_forget', 0) not in (0, 1)
            or attr.get('linear_before_reset', 0) not in (0, 1) or not attr.get('clip', 0) >= 0):
        raise ValueError('invalid recurrent attributes or unsupported opset')
    directions = 2 if direction == b'bidirectional' else 1
    gates, default = {'RNN': (1, [b'Tanh']), 'GRU': (3, [b'Sigmoid', b'Tanh']),
                      'LSTM': (4, [b'Sigmoid', b'Tanh', b'Tanh'])}[kind]
    acts = attr.get('activations', default * directions)
    # Only activations that use a parameter consume an entry. Use ONNX
    # operator defaults, or the ONNX Runtime fallback for Affine and
    # ScaledTanh, which have no standalone standard operator.
    defaults = {
        b'Relu': (), b'Tanh': (), b'Sigmoid': (), b'Softplus': (), b'Softsign': (),
        b'LeakyRelu': (0.01,), b'ThresholdedRelu': (1.0,), b'Elu': (1.0,),
        b'Affine': (0., 0.), b'ScaledTanh': (0., 0.), b'HardSigmoid': (0.2, 0.5),
    }
    if len(acts) != directions * len(default) or any(a not in defaults for a in acts):
        raise ValueError('unsupported recurrent activations')
    alphas = iter(attr.get('activation_alpha', ()))
    betas = iter(attr.get('activation_beta', ()))
    act_specs = []
    for name in acts:
        params = defaults[name]
        alpha = next(alphas, params[0]) if params else 0.
        beta = next(betas, params[1]) if len(params) == 2 else 0.
        if not math.isfinite(alpha) or not math.isfinite(beta):
            raise ValueError('recurrent activation parameters must be finite')
        act_specs.append((name, alpha, beta))
    if next(alphas, None) is not None or next(betas, None) is not None:
        raise ValueError('excess recurrent activation parameters')
    values = {v.name: v for v in (*graph.input, *graph.value_info, *graph.output)}
    values.update({t.name: helper.make_tensor_value_info(t.name, t.data_type, t.dims) for t in graph.initializer})
    args = list(node.input) + [''] * (8 - len(node.input))
    x = values[args[0]]
    dtype = x.type.tensor_type.elem_type
    steps, batch, width = shape(x)
    if layout:
        batch, steps = steps, batch
    _, _, recurrent_width = shape(values[args[2]])
    hidden = attr.get('hidden_size', recurrent_width)
    size = gates * hidden
    state = (batch, directions, hidden) if layout else (directions, batch, hidden)
    expected = (shape(x), (directions, size, width), (directions, size, hidden), (directions, size * 2),
                (batch,), state, state, (directions, 3 * hidden))
    if dtype not in (T.FLOAT, T.FLOAT16) or hidden <= 0:
        raise ValueError('expected a floating point recurrent layer with positive hidden size')
    model.ir_version = max(model.ir_version, 4)
    nodes, _, literal, emit = _new_nodes(graph)
    for i, (name, dims) in enumerate(zip(args, expected)):
        if name:
            if (shape(values[name]) != dims or
                    values[name].type.tensor_type.elem_type != (T.INT32 if i == 4 else dtype)):
                raise ValueError(f'invalid recurrent input {name!r}')
            if dtype == T.FLOAT16 and i != 4:
                args[i] = emit('Cast', name, to=T.FLOAT)
    x, w, r, bias, lengths, h0, c0, p = args
    y, yh, yc = list(node.output) + [''] * (3 - len(node.output))

    def part(a, start, stop, axis=1):
        return emit('Slice', a, literal((start,)), literal((stop,)), literal((axis,)))

    def add(a, b):
        return emit('Add', a, b) if b else a

    def mul(a, b):
        return emit('Mul', a, b)

    def complement(a):
        return emit('Sub', literal(1, T.FLOAT), a)

    def stack(xs, dims):
        a = emit('Concat', *xs, axis=0) if len(xs) > 1 else xs[0]
        return emit('Reshape', a, literal(dims))

    def activate(i, a):
        if 'clip' in attr:
            bound = attr['clip']
            a = emit('Max', literal(-bound, T.FLOAT), emit('Min', a, literal(bound, T.FLOAT)))
        name, alpha, beta = act_specs[d * len(default) + i]
        if name in (b'Tanh', b'Sigmoid', b'Relu', b'Softplus'):
            return emit(name.decode(), a)
        if name == b'Softsign':
            return emit('Div', a, emit('Add', literal(1, T.FLOAT), emit('Abs', a)))
        if name == b'Elu':
            return emit('Elu', a, alpha=alpha)
        if name == b'LeakyRelu':
            return emit('Where', emit('Less', a, zero), mul(literal(alpha, T.FLOAT), a), a)
        if name == b'ThresholdedRelu':
            return emit('Where', emit('Greater', a, literal(alpha, T.FLOAT)), a, zero)
        if name == b'Affine':
            return add(mul(literal(alpha, T.FLOAT), a), literal(beta, T.FLOAT))
        if name == b'ScaledTanh':
            return mul(literal(alpha, T.FLOAT), emit('Tanh', mul(literal(beta, T.FLOAT), a)))
        # HardSigmoid: min(max(alpha * x + beta, 0), 1)
        lin = add(mul(literal(alpha, T.FLOAT), a), literal(beta, T.FLOAT))
        return emit('Max', zero, emit('Min', literal(1, T.FLOAT), lin))

    before = attr.get('linear_before_reset', 0)
    if layout:
        x = emit('Transpose', x, perm=[1, 0, 2])
    if lengths:
        lengths = emit('Reshape', lengths, literal((batch, 1)))
    zero = literal(0, T.FLOAT)
    if not h0 or (kind == 'LSTM' and not c0):
        empty = emit('Expand', zero, literal((batch, hidden)))
    hs, cs, seq = [], [], []
    for d in range(directions):
        def select(a, axis=0):
            return emit('Gather', a, literal(d), axis=axis)

        h = select(h0, layout) if h0 else empty
        if kind == 'LSTM':
            c = select(c0, layout) if c0 else empty
        if p:
            peepholes = select(p)
            peepholes = [part(peepholes, i * hidden, (i + 1) * hidden, 0) for i in range(3)]
        wb = rb = candidate_bias = None
        if bias:
            b = select(bias)
            wb, rb = part(b, 0, size, 0), part(b, size, 2 * size, 0)
        # One input projection per direction. Keep the gate columns together
        # until the activation or reset operation needs separate tensors.
        projected = add(emit('MatMul', x, emit('Transpose', select(w), perm=[1, 0])), wb)
        recurrent = emit('Transpose', select(r), perm=[1, 0])
        if kind == 'GRU' and not before:
            candidate = part(recurrent, 2 * hidden, size)
            recurrent = part(recurrent, 0, 2 * hidden)
            if rb:
                candidate_bias = part(rb, 2 * hidden, size, 0)
                rb = part(rb, 0, 2 * hidden, 0)

        reverse = d == 1 or direction == b'reverse'
        for t in (reversed(range(steps)) if reverse else range(steps)):
            start = len(nodes)
            a = emit('Gather', projected, literal(t), axis=0)
            b = add(emit('MatMul', h, recurrent), rb)
            if kind == 'RNN':
                next_h = activate(0, add(a, b))
            elif kind == 'GRU':
                zr = activate(0, add(part(a, 0, 2 * hidden), part(b, 0, 2 * hidden) if before else b))
                z, reset = part(zr, 0, hidden), part(zr, hidden, 2 * hidden)
                if before:
                    term = mul(reset, part(b, 2 * hidden, size))
                else:
                    term = add(emit('MatMul', mul(reset, h), candidate), candidate_bias)
                proposal = activate(1, add(part(a, 2 * hidden, size), term))
                next_h = add(mul(complement(z), proposal), mul(z, h))
            else:
                summed = add(a, b)

                def gate(i, cell):
                    lo, hi = i * hidden, (i + 1) * hidden
                    value = part(summed, lo, hi)
                    if p:
                        value = add(value, mul(peepholes[i], cell))
                    return activate(0, value)

                inp = gate(0, c)
                forget = complement(inp) if attr.get('input_forget') else gate(2, c)
                proposal = activate(1, part(summed, 3 * hidden, size))
                next_c = add(mul(forget, c), mul(inp, proposal))
                if cell_clip:
                    # LiteRT clips the updated state before both output paths.
                    # ONNX's clip attribute instead bounds activation inputs.
                    next_c = emit('Max', literal(-cell_clip, T.FLOAT),
                                  emit('Min', next_c, literal(cell_clip, T.FLOAT)))
                next_h = mul(gate(1, next_c), activate(2, next_c))
            # A reverse scan skips the padded suffix before its first update.
            if lengths:
                valid = emit('Greater', lengths, literal(t, T.INT32))
                next_h = emit('Where', valid, next_h, h)
                if kind == 'LSTM':
                    next_c = emit('Where', valid, next_c, c)
            h = next_h
            if kind == 'LSTM':
                c = next_c
            if y:
                seq.append(emit('Where', valid, h, zero) if lengths else h)
            _check_unroll((len(nodes) - start) * steps * directions)
        if reverse and y:
            seq[-steps:] = reversed(seq[-steps:])
        hs.append(h)
        if kind == 'LSTM':
            cs.append(c)

    def publish(name, xs, dims, perm):
        if name:
            a = stack(xs, dims)
            if perm:
                a = emit('Transpose', a, perm=perm)
            if dtype == T.FLOAT16:
                a = emit('Cast', a, to=dtype)
            nodes.append(helper.make_node('Identity', [a], [name]))

    publish(y, seq, (directions, steps, batch, hidden), [2, 1, 0, 3] if layout else [1, 0, 2, 3])
    for name, states in ((yh, hs), (yc, cs)):
        publish(name, states, (directions, batch, hidden), [1, 0, 2] if layout else None)
    nodes.extend(graph.node[index + 1:])
    del graph.node[index:]
    graph.node.extend(nodes)


def _lstm_parameters(store, xs, y, opts, width, hidden, sequence):
    import numpy as np
    from tflite import ActivationFunctionType as act

    if (not 0 <= opts.CellClip() < math.inf or opts.ProjClip() or opts.AsymmetricQuantizeInputs()
            or (opts.DiagonalRecurrentTensors() if sequence else opts.KernelType())
            or any(a is not None for a in (*xs[16:18], *xs[20:]))):
        raise ValueError('expected full LSTM without projection, diagonal weights or layer norm')
    cifg = xs[1] is None

    def pack(label, first, dims):
        # Convert LiteRT I,F,C,O (peepholes I,F,O) to ONNX I,O,F,C.
        size = 3 if label == 'p' else 4
        gates = xs[first:first + size]
        if ((gates[0] is None) != cifg or
                any(a is None or a.shape != dims or not np.isfinite(a).all() for a in gates[int(cifg):])):
            raise ValueError(f'invalid LSTM gate parameters starting at operand {first}')
        if cifg:
            # LiteRT couples I = 1-F, ONNX couples F = 1-I. Negate
            # the entire forget preactivation since sigmoid(-v) = 1-sigmoid(v).
            gates[0], gates[1] = -gates[1], np.zeros_like(gates[1])
        gates.insert(1, gates.pop())
        if label == 'b':
            gates.append(np.zeros(4 * hidden, np.float32))  # no second bias
        return store(y + '_' + label, np.concatenate(gates)[None])

    w = pack('w', 1, (hidden, width))
    r = pack('r', 5, (hidden, hidden))
    b = pack('b', 12, (hidden,))
    peephole = [pack('p', 9, (hidden,))] if any(a is not None for a in xs[9:12]) else []
    attrs = {}
    if cifg:
        attrs['input_forget'] = 1
    if opts.FusedActivationFunction() == act.RELU:
        attrs['activations'] = ['Sigmoid', 'Relu', 'Relu']
    elif opts.FusedActivationFunction() != act.TANH:
        raise ValueError('unsupported LSTM activation')

    return [w, r, b], [xs[18], xs[19]], peephole, attrs


def lite_recurrent(nodes, store, xs, y, opts, width, hidden, *, sequence, cell_clips):
    """Use the ONNX recurrent path, with explicit [batch, hidden] state ports."""
    import numpy as np
    from tflite import ActivationFunctionType as act

    if len(xs) == 5:
        kind = 'RNN'
        activation = {act.RELU: 'Relu', act.TANH: 'Tanh'}.get(opts.FusedActivationFunction())
        if not activation or opts.AsymmetricQuantizeInputs():
            raise ValueError('expected a floating RNN with ReLU or tanh activation')
        _, w, r, b, state = xs
        if any(a is None or a.shape != dims or not np.isfinite(a).all()
               for a, dims in ((w, (hidden, width)), (r, (hidden, hidden)), (b, (hidden,)))):
            raise ValueError('invalid RNN input weights, recurrent weights or bias')
        params = [store(y + '_w', w[None]), store(y + '_r', r[None]),
                  store(y + '_b', np.concatenate((b, np.zeros_like(b)))[None])]
        states, peephole, attrs = [state], [], dict(activations=[activation])
    else:
        kind = 'LSTM'
        params, states, peephole, attrs = _lstm_parameters(store, xs, y, opts, width, hidden, sequence)
    layout = int(sequence and not opts.TimeMajor())
    axis = store(y + '_state_axis', np.array([layout], 'i8'))

    def expand(x, suffix):
        nodes.append(helper.make_node('Unsqueeze', [x, axis], [y + suffix]))
        return y + suffix

    x = xs[0] if sequence else expand(xs[0], '_x')
    initial = [expand(s, suffix) for s, suffix in zip(states, ('_h0', '_c0'))]
    seq = y + '_seq' if sequence else ''
    final = [y + '_yh'] if kind == 'RNN' else [y + '_yh', y + '_yc']
    if kind == 'LSTM' and opts.CellClip():
        cell_clips[final[0]] = opts.CellClip()
    nodes.append(helper.make_node(kind, [x, *params, '', *initial, *peephole], [seq, *final],
                                  hidden_size=hidden, layout=layout, **attrs))
    if sequence:
        direction = store(y + '_seq_axis', np.array([layout + 1], 'i8'))
        nodes.append(helper.make_node('Squeeze', [seq, direction], [y]))
    outputs = (y + '_h' if sequence else y, y + '_c')[:len(final)]
    for src, dst in zip(final, outputs):
        nodes.append(helper.make_node('Squeeze', [src, axis], [dst]))
    return outputs


def lite_svdf(nodes, store, xs, y, opts, width, state_width, *, quant=None):
    """Project features, append to each filter's history, then reduce time and rank."""
    import numpy as np
    from tflite import ActivationFunctionType as act

    x, feature, time, bias, state = xs
    rank = opts.Rank()
    if (feature is None or time is None or feature.ndim != 2 or time.ndim != 2
            or feature.shape != (time.shape[0], width) or state_width != time.size
            or rank <= 0 or time.shape[0] % rank):
        raise ValueError('inconsistent SVDF features, time, state or rank')
    filters, memory = time.shape
    units = filters // rank
    if bias is not None and bias.shape != (units,):
        raise ValueError('expected one SVDF bias per unit')

    def emit(suffix, op, *args, **attrs):
        nodes.append(helper.make_node(op, args, [y + suffix], **attrs))
        return y + suffix

    def vec(key, *dims):
        return store(y + key, np.array(dims, 'i8'))

    if quant:
        from quantize import requantize_i32
        constants, input_zero, state_gain, state_zero, state_dtype, output_gain, output_zero = quant
        x = emit('_x32', 'Cast', x, to=T.INT32)
        if input_zero:
            x = emit('_center', 'Sub', x, store(y + '_xz', np.int32(input_zero)))
        feature, time = feature.astype('i4'), time.astype('i4')
    newest = emit('_feat', 'MatMul', x, store(y + '_w_feat', feature.T))
    if quant:
        requantize_i32(nodes, constants, newest, y + '_new', state_gain, state_zero, state_dtype)
        newest = y + '_new'
    axes = vec('_axes2', 2)
    if memory > 1:
        history = emit('_state3d', 'Reshape', state, vec('_dims', -1, filters, memory))
        old = emit('_old', 'Slice', history, vec('_start', 1), vec('_end', memory), axes)
        window = emit('_new3d', 'Concat', old, emit('_now', 'Unsqueeze', newest, axes), axis=2)
        state = emit('_state', 'Reshape', window, vec('_flat', -1, state_width))
    else:
        state = window = newest
        time = time[:, 0]
    if quant:
        window = emit('_window32', 'Cast', window, to=T.INT32)
        if state_zero:
            window = emit('_wcenter', 'Sub', window, store(y + '_sz', np.int32(state_zero)))
    cur = emit('_weighted', 'Mul', window, store(y + '_w_time', time))
    if memory > 1:
        cur = emit('_time', 'ReduceSum', cur, axes, keepdims=0)
    if rank > 1:
        grouped = emit('_grouped', 'Reshape', cur, vec('_rank', -1, units, rank))
        cur = emit('_units', 'ReduceSum', grouped, axes, keepdims=0)
    if bias is not None:
        cur = emit('_biased', 'Add', cur, store(y + '_bias', bias))
    if quant:
        requantize_i32(nodes, constants, cur, y, output_gain, output_zero, np.int8)
        return state
    activation = opts.FusedActivationFunction()
    if activation in (act.RELU6, act.RELU_N1_TO_1):
        lo, hi = (0., 6.) if activation == act.RELU6 else (-1., 1.)
        lower = emit('_lower', 'Max', cur, store(y + '_lo', np.array(lo, 'f4')))
        emit('', 'Min', lower, store(y + '_hi', np.array(hi, 'f4')))
    elif activation in (act.RELU, act.TANH):
        emit('', 'Relu' if activation == act.RELU else 'Tanh', cur)
    elif activation == act.NONE:
        nodes[-1].output[0] = y
    else:
        raise ValueError('unsupported SVDF activation')
    return state
