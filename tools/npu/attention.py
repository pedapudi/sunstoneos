"""Streaming attention requires no learned parameters."""
from mimus_calibration import calibration, first_shift, second_shift


def extract(graph):
    *ports, desc, _ = calibration(graph)
    q, k, position, v, context, previous_sum, maximum, total, output = ports

    def shift(i):
        return first_shift(desc[i])

    # Each addition shifts its operands into the result's units.
    mask = shift(12)
    combined = mask - shift(13)
    content = combined - shift(11)
    relative = combined - second_shift(desc[11])
    diff = shift(18)
    delta = maximum + shift(21)
    weight = shift(30)
    weighted = weight + v + shift(31)
    prior_delta = shift(35)
    gain = shift(37)
    # The final multiply rescales the numerator by its inverse code scale.
    numerator = -shift(50)
    history = numerator - shift(47)
    formats = [q, k, position, v, context, previous_sum, maximum, total, output,
               content, relative, combined, mask, diff, weight, weighted,
               delta, prior_delta, gain, numerator, history]
    return formats, [], []


def inputs(model, layer, formats, steps, books):
    return b''
