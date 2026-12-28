"""Measure Mimus projection inputs and activation ranges from a training window.

Mimus prepares the inputs to each graph in float64, then stores each tile
as float32. Evaluate the internals of each graph from those rounded inputs.
The first tile determines the dense weight steps. Later tiles and windows
extend activation ranges without changing the steps. Bias codes use the final
input fraction when the compiler builds the graph.
"""
import numpy as np

import attention
from entry import qvk
from mimus_calibration import dequantize
from quantize import dfp_weight_scales

TILE = 128


def sigmoid(x):
    with np.errstate(over='ignore'):
        return 1 / (1 + np.exp(-x))


def calibrate_layer(model, layer, x, position, *, first=True):
    """Return channel steps in coefficient order and activations in CLI order.

    x contains the valid rows of one layer input. The projected position
    table has shape [4, 44, 2*frames-1], centered on displacement zero.
    Set first=False after the initial window to measure only activations.
    Attention returns its peaks, mask and initial maximum directly.
    """
    frames = len(x)
    if not frames or x.shape != (frames, 176) or position.shape != (4, 44, 2 * frames - 1):
        raise ValueError('expected a layer input and its centered position table')
    padding = -frames % TILE

    def padded(a):
        return np.pad(a, ((0, padding), (0, 0)))

    def tensor(name):
        return model[f'encoder.layers.{layer}.{name}']

    def norm(a, name):
        centered = a - a.mean(axis=1, keepdims=True)
        y = centered / np.sqrt(a.var(axis=1, keepdims=True) + 1e-5)
        return y * tensor(name + '.weight')[3] + tensor(name + '.bias')[3]

    def dense(name):
        return dequantize(tensor(name + '.weight')), tensor(name + '.bias')[3]

    def linear(a, params, steps=None):
        weights, bias = params
        if first and steps is not None:
            steps.append(dfp_weight_scales(a[:TILE], weights, bias).tolist())
        return a @ weights.T + bias

    def ff(a, block, final_norm, steps=None):
        n = norm(a, 'norm_' + block)
        h = linear(n, dense(block + '.linear1'), steps)
        activated = h * sigmoid(h)
        out = linear(activated, dense(block + '.linear2'), steps)
        residual = a + 0.5 * out
        return a, n, h, activated, out, residual, norm(residual, final_norm)

    def context(a, residual, steps=None):
        out = linear(a, dense('self_attn.linear_out'), steps)
        added = out + residual
        n = norm(added, 'norm_conv')
        gate = linear(n, dense('conv.pointwise_conv1'), steps)
        return a, out, added, n, gate, gate[:, :176] * sigmoid(gate[:, 176:])

    def temporal(window, residual, steps=None):
        taps = tensor('conv.depthwise_conv.weight')[3]
        pre = np.zeros_like(residual)
        for j, tap in enumerate(taps.T):
            pre += window[j:j + len(residual)] * tap
        pre += tensor('conv.depthwise_conv.bias')[3]
        activated = pre * sigmoid(pre)
        out = linear(activated, dense('conv.pointwise_conv2'), steps)
        return window, taps, pre, activated, out, residual + out

    # Full-precision graph boundaries follow npu_encoder_tiles.calibration.
    # Keys and queries stop at the last real frame. Temporal convolution
    # still runs across all 128 rows of the final tile with a zero halo.
    *_, x1, a = ff(x.astype(np.float64), 'feed_forward1', 'norm_self_att')

    def heads(name):
        return linear(a, dense('self_attn.linear_' + name)).reshape(frames, 4, 44).transpose(1, 0, 2)

    q = heads('q')
    qu, qv = (q + tensor('self_attn.pos_bias_' + c)[3][:, None, :] for c in 'uv')
    ctx, stats = attention.activate(qu, qv, heads('k'), heads('v'), position.astype(np.float64))
    ctx = ctx.transpose(1, 0, 2).reshape(frames, 176)
    _, _, x2, _, _, gate = context(ctx, x1)
    window = np.pad(gate, ((15, 15 + padding), (0, 0)))
    x3 = temporal(window, padded(x2))[-1]

    # Match the physical order of the dense projections, including Q,V,K.
    steps = {stage: [] for stage in ('entry', 'context', 'temporal', 'feedforward')}
    start = ff(padded(x).astype('f4'), 'feed_forward1', 'norm_self_att', steps['entry'])
    query, value, key = (linear(start[-1], pair, steps['entry']) for pair in qvk(model, layer))
    activations = {
        'entry': (*start, query, key, value),
        'attention': stats,
        'context': context(padded(ctx).astype('f4'), padded(x1).astype('f4'), steps['context']),
        'temporal': temporal(window.astype('f4'), padded(x2).astype('f4'), steps['temporal']),
        'feedforward': ff(x3.astype('f4'), 'feed_forward2', 'norm_out', steps['feedforward']),
    }
    return steps if first else {}, activations


def calibrate(model, windows):
    """Use measured peak magnitudes and preserve the encoder's shift directions."""
    from mimus_calibration import fraction

    samples = []
    for inputs, tables in windows:
        x, p = (np.load(path, mmap_mode='r', allow_pickle=False) for path in (inputs, tables))
        if (x.ndim != 3 or x.shape[0] != 16 or x.shape[2] != 176 or not x.shape[1]
                or p.shape != (16, 4, 44, 2*x.shape[1]-1)
                or any(a.dtype != np.float32 or not np.isfinite(a).all() for a in (x, p))):
            raise ValueError('expected float32 X[16,T,176] and positions[16,4,44,2T-1]')
        samples.append((x, p))

    graphs = []
    previous = -1  # fixed subsampler output
    for layer in range(16):
        maxima, scores = {}, []
        for i, (x, p) in enumerate(samples):
            learned, acts = calibrate_layer(model, layer, x[layer], p[layer], first=i == 0)
            if not i:
                steps = learned
            scores.append(acts.pop('attention'))
            for name, tensors in acts.items():
                peaks = [np.abs(t).max() for t in tensors]
                maxima[name] = np.maximum(maxima.get(name, 0.), peaks)
        peaks, mask, initial = attention.aggregate(scores)
        formats = {k: [fraction(v, 16 if k == 'entry' and j >= 7 else 15)
                       for j, v in enumerate(row)] for k, row in maxima.items()}
        entry, ctx, conv, ff = (formats[k] for k in ('entry', 'context', 'temporal', 'feedforward'))
        # Each receiver may round right. A left shift could clip a producer's
        # valid codes. The residual adds half the down-projection.
        entry[0] = min(entry[0], previous)
        attn = attention.formats(peaks)
        for j, slot in enumerate((0, 1, 3)):
            attn[slot] = min(attn[slot], entry[7+j])
        ctx[0] = min(ctx[0], attn[8])
        conv[0] = min(conv[0], ctx[-1])
        ff[0] = min(ff[0], conv[-1])
        for block in (entry, ff):
            block[5] = min(block[5], block[0], block[4]+1)
        previous = ff[-1]
        formats['attention'] = attn
        for name in ('entry', 'attention', 'context', 'temporal', 'feedforward'):
            graph = dict(stage=name, formats=formats[name], steps=steps.get(name, []), dictionaries=[])
            if name == 'attention':
                graph.update(alias=True, mask=[mask, initial], check_midpoint=True)
            graphs.append(graph)
    graphs.append(dict(stage='subsample', formats=[], steps=[], dictionaries=[]))
    return graphs
