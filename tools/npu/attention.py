"""Streaming attention requires no learned parameters."""
import math

import numpy as np

from mimus_calibration import calibration, first_shift, fraction, second_shift


def extract(graph):
    *ports, desc, _ = calibration(graph)
    q, k, position, v, context, previous_sum, maximum, total, output = ports

    if len(desc) not in (36, 57):
        raise ValueError('unknown attention schedule')
    direct = len(desc) == 36
    # Start at the sum of content and position. The reference graph
    # materializes a shifted copy immediately before this addition.
    score = desc[10 if direct else 11:]

    def shift(i):
        return first_shift(score[i])

    mask = shift(1)
    combined = mask - shift(2)
    content = combined - shift(0)
    relative = combined - second_shift(score[0])
    diff = shift(7)
    delta = mask + shift(11) if direct else maximum + shift(10)
    # Count from the weight conversion before the four weighted products.
    start = 13 if direct else 19
    weight = shift(start)
    weighted = weight + v + shift(start + 1)
    prior_delta = shift(start + 5)
    gain = shift(start + 7)
    numerator = output - 15 - shift(start + 12) if direct else -shift(start + 20)
    history = numerator - shift(start + (10 if direct else 17))
    formats = [q, k, position, v, context, previous_sum, maximum, total, output,
               content, relative, combined, mask, diff, weight, weighted,
               delta, prior_delta, gain, numerator, history]
    return formats, [], []


def inputs(model, layer, formats, steps, books):
    return b''


def activate(qu, qv, k, v, table):
    """Unscaled [4,T,44] heads and [4,44,2T-1] positions to context and calibration."""
    def peak(x):
        return float(np.abs(x).max())

    heads, frames, width = k.shape
    if not frames or table.shape != (heads, width, 2 * frames - 1):
        raise ValueError('attention requires a nonempty window and its relative position table')
    rows, keys = 64, 128
    qu, qv = qu / math.sqrt(width), qv / math.sqrt(width)
    # A row r against key j uses position T-1+j-r. The graph projects a
    # 191-column slice per query block before shifting each row into place.
    pos = np.pad(table, ((0, 0), (0, 0), (rows - 1, keys - 1)))
    cols = rows - 1 - np.arange(rows)[:, None] + np.arange(keys)
    content = relative = combined = diff = delta = prior_delta = 0.
    context = maximum = total = weighted = numerator = 0.
    low = 0.
    pad_high = -math.inf
    pad_low = pad_delta = row_min = math.inf
    m, mass, num = -math.inf, 0., 0.
    for j in range(0, frames, keys):
        key = k[:, j:j + keys]
        count = key.shape[1]
        ac = qu @ key.swapaxes(1, 2)
        content = max(content, peak(ac))
        scores = np.empty((heads, frames, keys))
        for r in range(0, frames, rows):
            start = frames - 1 + j - r
            bd = qv[:, r:r + rows] @ pos[:, :, start:start + rows + keys - 1]
            relative = max(relative, peak(bd))
            scores[:, r:r + rows] = np.take_along_axis(bd, cols[None, :bd.shape[1]], axis=2)
        live = scores[:, :, :count]
        live += ac
        combined = max(combined, peak(scores))
        low = min(low, live.min())
        row = live.max(axis=2, keepdims=True)
        row_min = min(row_min, row.min())
        new = np.maximum(m, row)
        if j:
            diff = max(diff, peak(m - row))
            prior_delta = max(prior_delta, peak(m - new))
        else:
            first_high = row.max()
        if count < keys:
            pad = scores[:, :, count:]
            pad_high, pad_low = pad.max(), pad.min()
            pad_delta = (pad - new).min()

        # Carry the unnormalized numerator. Its peak also bounds history,
        # since the previous numerator is multiplied by a gain in [0,1].
        gain = np.exp(m - new)
        m = new
        live -= m
        delta = max(delta, peak(live))
        p = np.exp(live)
        pv = p @ v[:, j:j + keys]
        psum = p.sum(axis=2, keepdims=True)
        weighted = max(weighted, peak(pv), peak(psum))
        num = num * gain + pv
        mass = mass * gain + psum
        out = num / mass
        maximum = max(maximum, peak(m))
        total = max(total, peak(mass))
        context = max(context, peak(out))
        numerator = max(numerator, peak(num))

    # State outputs become the next inputs, even if this window contains
    # only one key tile. V's last column is one for the running sum.
    peaks = np.array([max(peak(qu), peak(qv)), peak(k), peak(table), max(1., peak(v)),
                      context, total, maximum, total, context, content, relative, combined,
                      combined, diff, 1., weighted, delta, prior_delta, 1., numerator, numerator])
    return out, (peaks, row_min, low, first_high, pad_high, pad_low, pad_delta)


def aggregate(windows):
    """Derive one layer's peaks and runtime mask constants across independent windows."""
    if not windows:
        raise ValueError('expected at least one attention window')
    samples, row_min, low, first_high, pad_high, pad_low, pad_delta = zip(*windows)
    peaks = np.max(samples, axis=0)
    # Mimus leaves 25 log units below the weakest winning score
    # (exp(-25) < 1e-10), plus 25% for unseen speech. The largest padded
    # score and weakest winner can come from different windows.
    high, bottom, difference = max(pad_high), min(pad_low), min(pad_delta)
    if high == -math.inf:
        # All windows ended on a tile boundary. A future padded key has
        # zero content but still contributes its relative score.
        high = peaks[10]
        bottom, difference = -high, -high - peaks[6]
    mask = -max(20, 8 * math.ceil(1.25 * (max(high, 0.) - min(row_min) + 25) / 8))
    initial = min(-20, 4 * math.floor(1.25 * (min(low) - 25) / 4))
    # Apply those offsets only to padded keys and first-tile differences.
    masked, diff, delta, prior_delta = 12, 13, 16, 17  # attention.h order
    peaks[masked] = max(peaks[masked], abs(bottom + mask), abs(high + mask))
    peaks[delta] = max(peaks[delta], -difference - mask)
    first = max(first_high) - initial
    peaks[diff] = max(peaks[diff], first)
    peaks[prior_delta] = max(peaks[prior_delta], first)
    return peaks, mask, initial


def formats(peaks):
    """Fit measured ranges, respecting the graph's right-shift-only operations."""
    (q, k, position, v, context, previous_sum, maximum, total, output,
     content, relative, combined, mask, diff, weight, weighted,
     delta, prior_delta, gain, numerator, history) = (
        fraction(p, 16 if i < 4 else 15) for i, p in enumerate(peaks))
    content = min(content, q + k)
    relative = min(relative, q + position)
    combined = min(combined, content, relative)
    mask = min(mask, combined)
    maximum = min(maximum, diff)
    # The reciprocal shader tests the exact half-code midpoint against
    # 2^(15+total). Binary32 represents all half integers below 2^23.
    total = min(total, 8)
    history = min(history, context + previous_sum)
    result = [q, k, position, v, context, previous_sum, maximum, min(total, previous_sum), output,
              content, relative, combined, mask, diff, weight, min(weighted, weight + v),
              min(delta, maximum, mask), min(prior_delta, maximum), gain, min(numerator, history), history]
    if min(result) < 0 or min(mask, maximum, prior_delta) < 1:
        raise ValueError('attention range exceeds the available fixed-point formats')
    return result
