#!/usr/bin/env python3
"""Rebuild the 16 Mimus attention graphs from fixed-point calibration.

Both attention slots in an encoder layer run the same graph. Attention
has no learned parameters, so only the calibrated graph pack is needed.
"""
import argparse
from pathlib import Path
import struct
import subprocess

from compare_mimus import calibration, second_shift

SLOTS = range(1, 96, 6)


def parameters(graph):
    *ports, desc, _ = calibration(graph)
    q, k, position, v, context, previous_sum, maximum, total, output = ports

    def shift(i):
        # The first multiplier's binary32 exponent spans three words.
        d = desc[i]
        return ((d[2] >> 27) | ((d[15] >> 28 & 3) << 5) | ((d[27] >> 30 & 1) << 7)) - 127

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
    return (q, k, position, v, context, previous_sum, maximum, total, output,
            content, relative, combined, mask, diff, weight, weighted,
            delta, prior_delta, gain, numerator, history)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--npucc', required=True)
    parser.add_argument('--pack', required=True, type=Path)
    parser.add_argument('--output', type=Path, help='also save each matching graph by slot number')
    args = parser.parse_args()
    subprocess.run([args.npucc, 'inspect', args.pack], check=True, stdout=subprocess.DEVNULL)
    pack = memoryview(args.pack.read_bytes())
    if pack[:4] != b'NMDL' or struct.unpack_from('<Q', pack, 8)[0] <= SLOTS[-1] + 4:
        parser.error('expected a Mimus pack containing slots 1 through 95')

    def graph(slot):
        offset, size = struct.unpack_from('<QQ', pack, 16 + 16 * slot)
        if not size:  # Version 2 copies name an earlier graph.
            offset, size = struct.unpack_from('<QQ', pack, 16 + 16 * offset)
        return pack[offset:offset + size]

    matched = {}
    for slot in SLOTS:
        formats = parameters(graph(slot))
        built = subprocess.check_output([args.npucc, 'compile', 'attention', *map(str, formats)])
        for member in (slot, slot + 4):
            if built != graph(member):
                raise SystemExit(f'slot {member} differs from the reference graph')
            matched[member] = built
    if args.output:
        args.output.mkdir(parents=True, exist_ok=True)
        for slot, built in matched.items():
            (args.output / f'{slot}.nb').write_bytes(built)
    print('Matched all 32 Mimus attention slots')


if __name__ == '__main__':
    main()
