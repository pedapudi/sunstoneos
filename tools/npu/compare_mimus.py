"""Compare source-built Mimus encoder stages with a calibrated graph pack."""
import argparse
from pathlib import Path
import runpy
import struct
import subprocess

import numpy as np


def calibration(graph):
    count, = struct.unpack_from('<I', graph, 56)
    sections = {kind: graph[start:start + size] for kind, start, _, size, *_ in
                struct.iter_unpack('<11I', graph[60:60 + 44 * count])}
    # Read DFP ports in graph order. The context residual input uses floating point.
    fractions = [fl for kind in (1, 2) for quant, fl in
                 struct.iter_unpack('<36xIi68x', sections[kind]) if quant == 1]
    descriptors = list(struct.iter_unpack('<48I', sections[7]))
    coefficients = [sections[24][start:start + size] for start, size in
                    struct.iter_unpack('<II', sections[23])]
    return *fractions, descriptors, coefficients


def second_shift(desc):
    """Binary exponent of the second operand multiplier (see sp.c)."""
    return ((desc[23] >> 25) | ((desc[27] >> 31) << 7)) - 127


def dictionary(coeff):
    """Expand the coefficient header into 18 run lengths and eight ranks."""
    runs = [x + 1 for x in coeff[2:2 + coeff[1]]]
    ranks = bytes((x >> shift) & 15 for x in coeff[20:24] for shift in (0, 4))
    return struct.pack('<18H', *runs, *([0] * (18 - len(runs)))) + ranks


def dequantize(weight):
    codes, steps = weight[3:]
    return codes * steps.astype(np.float32)[:, None]


def projection(coeff, weight, bias, *, xfl=None, yfl=None):
    """Quantize source weights and bias using the calibrated channel gains."""
    return quantize_projection(coeff, dequantize(weight), bias, xfl=xfl, yfl=yfl)


def quantize_projection(coeff, weights, bias, *, xfl=None, yfl=None):
    channels = len(weights)
    # Each channel ends in a six-byte bias and a binary32 multiplier.
    params = (channels * 10 + 63) & ~63
    gains = np.ndarray((channels,), '<f4', coeff, len(coeff) - params + 6, (10,))
    if not np.all(np.isfinite(gains) & (gains > 0)):
        raise ValueError('invalid channel gain')
    if xfl is None or yfl is None:
        # A symmetric INT8 channel assigns its peak to code 127. The
        # multiplier includes the change of units by 2^(yfl - xfl).
        peak = np.abs(weights).max(axis=1)
        active = peak > 0
        shifts = np.rint(np.log2(gains[active] * 127 / peak[active]))
        if not shifts.size or not np.all(shifts == shifts[0]):
            raise ValueError('cannot recover a shared projection shift')
        if xfl is None:
            xfl = yfl - int(shifts[0])
        else:
            yfl = xfl + int(shifts[0])
    scales = np.ldexp(gains, xfl - yfl)
    w = np.rint(weights / scales[:, None])
    b = np.rint(np.ldexp(bias, xfl) / scales)
    if not np.isfinite(w).all() or not np.isfinite(b).all():
        raise ValueError('non-finite projection parameters')
    if np.abs(w).max() > 127 or b.min() < -2**31 or b.max() >= 2**31:
        raise ValueError('projection exceeds the calibrated range')
    data = w.astype('i1').tobytes() + b.astype('<i4').tobytes() + scales.astype('<f4').tobytes()
    return xfl, yfl, data


def compare(description, operation, slots, parameters):
    parser = argparse.ArgumentParser(description=description)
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
    if pack[:4] != b'NMDL' or struct.unpack_from('<Q', pack, 8)[0] <= slots[-1]:
        parser.error(f'expected a Mimus pack containing slots {slots[0]} through {slots[-1]}')
    matched = []
    for layer, slot in enumerate(slots):
        offset, size = struct.unpack_from('<QQ', pack, 16 + 16 * slot)
        graph = pack[offset:offset + size]
        with np.errstate(over='raise', invalid='raise', divide='raise'):
            formats, data = parameters(graph, model, layer)
        command = [args.npucc, 'compile', operation, *map(str, formats)]
        built = subprocess.check_output(command, input=data)
        if built != graph:
            raise SystemExit(f'slot {slot} differs from the reference graph')
        if args.output:
            matched.append((slot, built))
    if args.output:
        args.output.mkdir(parents=True, exist_ok=True)
        for slot, built in matched:
            (args.output / f'{slot}.nb').write_bytes(built)
    if len(slots) == 1:
        print(f'Matched the Mimus {operation} graph')
    else:
        print(f'Matched all {len(slots)} Mimus {operation} graphs')
