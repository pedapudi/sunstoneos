#!/usr/bin/env python3
"""Rebuild and compare the 16 Mimus depthwise and pointwise graphs.

Supply the base and overlay .mimus files and the Mimus tensor reader
(sunstoneos/tools/npu-mimus-linear.py). They provide all weights and biases.
The reference pack supplies calibration (fixed-point positions and channel
scales) and compression dictionaries. This checks compilation with the
existing calibration. It does not recalibrate the model.
"""
import argparse
import math
from pathlib import Path
import runpy
import struct
import subprocess

import numpy as np

SLOTS = range(3, 96, 6)  # One temporal graph per encoder layer.


def activation_scales(table, accumulator_fl):
    """Recover fractional bits from the packed SiLU calibration table."""
    def value(index):
        word, = struct.unpack_from('<I', table, 4 * index)
        if not word & 0xfffff:
            return 0.
        magnitude = math.ldexp(1 + (word & 32767) / 32768, ((word >> 15) & 31) - 15)
        return -magnitude if word & 0x100000 else magnitude

    # At x = 1, SiLU(x) - SiLU(-x) = 1. At the
    # positive limit SiLU reaches the pre-activation clamp. If the
    # table saturates, choose the smallest shift that reaches its limit.
    i = ((accumulator_fl - 1) & 63) * 8
    silu = round(math.log2(value(i) - value(i + 512)))
    pre = silu - math.ceil(math.log2(value(255) / 32767))
    return pre, silu


def parameters(graph, model, layer):
    count, = struct.unpack_from('<I', graph, 56)
    sections = {kind: graph[start:start + size] for kind, start, _, size, *_ in
                struct.iter_unpack('<11I', graph[60:60 + 44 * count])}
    xfl, = struct.unpack_from('<i', sections[1], 40)
    yfl, = struct.unpack_from('<i', sections[2], 40)
    # The residual adder scales the pointwise result by 2^(yfl - point).
    add, _, _, _, high = struct.unpack_from('<5I', sections[7], -192 + 4 * 23)
    point = yfl + 127 - ((add >> 25) | ((high >> 31) << 7))
    (do, dn), (po, pn) = struct.iter_unpack('<II', sections[23])
    depth = sections[24][do:do + dn]
    pointwise = sections[24][po:po + pn]

    def tensor(name):
        return model[f'encoder.layers.{layer}.conv.{name}']

    taps = tensor('depthwise_conv.weight')[3]
    wfl = 15 - math.ceil(math.log2(np.abs(taps).max()))
    pre, silu = activation_scales(depth[-4160:], xfl + wfl)
    dw = np.rint(np.ldexp(taps, wfl)).clip(-32768, 32767)
    db = np.rint(np.ldexp(tensor('depthwise_conv.bias')[3], xfl + wfl))

    # Each channel ends in a six-byte bias and a binary32 multiplier.
    # Undo the change of units to recover the calibrated weight step.
    params = (176 * 10 + 63) & ~63
    gains = np.ndarray((176,), '<f4', pointwise, pn - params + 6, (10,))
    scales = np.ldexp(gains, silu - point)
    if not np.all(np.isfinite(scales) & (scales > 0)):
        raise ValueError(f'invalid channel scale in layer {layer}')
    codes, steps = tensor('pointwise_conv2.weight')[3:]
    weights = codes * steps.astype(np.float32)[:, None]
    pw = np.rint(weights / scales[:, None])
    pb = np.rint(np.ldexp(tensor('pointwise_conv2.bias')[3], silu) / scales)
    if not all(np.isfinite(v).all() for v in (dw, db, pw, pb)):
        raise ValueError(f'non-finite parameters in layer {layer}')
    if (np.abs(pw).max() > 127 or min(db.min(), pb.min()) < -2**31
            or max(db.max(), pb.max()) >= 2**31):
        raise ValueError(f'layer {layer} exceeds the calibrated range')

    runs = [x + 1 for x in depth[2:2 + depth[1]]]
    ranks = bytes((x >> shift) & 15 for x in depth[20:24] for shift in (0, 4))
    data = struct.pack('<18H', *runs, *([0] * (18 - len(runs)))) + ranks
    data += dw.astype('<i2').tobytes() + db.astype('<i4').tobytes()
    data += pw.astype('i1').tobytes() + pb.astype('<i4').tobytes() + scales.astype('<f4').tobytes()
    return (xfl, wfl, pre, silu, point, yfl), data


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--npucc', required=True)
    parser.add_argument('--loader', required=True, type=Path, help='trusted Mimus npu-mimus-linear.py')
    parser.add_argument('--pack', required=True, type=Path)
    parser.add_argument('--models', required=True, nargs='+', type=Path)
    parser.add_argument('--output', type=Path, help='also save each matching graph by slot number')
    args = parser.parse_args()
    tensors = runpy.run_path(str(args.loader))['tensors']
    model = {name: t for path in args.models for name, t in tensors(path).items()}
    subprocess.run([args.npucc, 'inspect', args.pack], check=True, stdout=subprocess.DEVNULL)
    pack = memoryview(args.pack.read_bytes())
    if pack[:4] != b'NMDL' or struct.unpack_from('<Q', pack, 8)[0] <= SLOTS[-1]:
        parser.error('expected a Mimus pack containing slots 3 through 93')
    matched = []
    for layer, slot in enumerate(SLOTS):
        offset, size = struct.unpack_from('<QQ', pack, 16 + 16 * slot)
        graph = pack[offset:offset + size]
        with np.errstate(over='raise', invalid='raise', divide='raise'):
            formats, data = parameters(graph, model, layer)
        command = [args.npucc, 'compile', 'temporal', *map(str, formats)]
        built = subprocess.check_output(command, input=data)
        if built != graph:
            raise SystemExit(f'slot {slot} differs from the reference graph')
        if args.output:
            matched.append((slot, built))
    if args.output:
        args.output.mkdir(parents=True, exist_ok=True)
        for slot, built in matched:
            (args.output / f'{slot}.nb').write_bytes(built)
    print('Matched all 16 Mimus temporal graphs')


if __name__ == '__main__':
    main()
