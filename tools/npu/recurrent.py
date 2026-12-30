"""Lower fixed-length recurrent layers to shared projections and state updates."""
from onnx import TensorProto as T, helper
from import_onnx import _check_unroll, _new_nodes
from tensor_ops import shape


def lower_recurrent(model, index):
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
    if (len(acts) != directions * len(default) or attr.get('activation_alpha') or attr.get('activation_beta')
            or any(a not in (b'Tanh', b'Sigmoid', b'Relu', b'Softplus') for a in acts)):
        raise ValueError('unsupported recurrent activations')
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
        return emit(acts[d * len(default) + i].decode(), a)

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
