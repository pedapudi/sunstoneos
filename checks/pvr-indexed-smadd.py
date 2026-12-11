#!/usr/bin/env python3
"""Check indexed coefficient operands in signed SMADD32 queue programs."""

import argparse
import json
from pathlib import Path
import re

GATE_WAIVED = ('inputs | needs two pinned Mesa compiler captures of the '
               'recognition tile and checks/pvr-indexed-smadd-mutation.cl')


def groups(directory):
    blob = (directory / 'program.bin').read_bytes()
    # The precompiled shader header contains a size in words.
    assert len(blob) == 8 + 4 * int.from_bytes(blob[5:7], 'little')
    at = 8
    while at < len(blob):
        size = (blob[at] & 15 or 16) * 2
        end = at + size
        assert end <= len(blob)
        yield blob[at:end]
        at = end


def indexed_smadds(directory):
    # Decode P0 SMADD32 and the six-byte lower source map from Mesa's
    # pco_isa.py:182–280,316–446,565–587,1059–1069,1169–1177,1559–1589.
    bases = []
    for group in groups(directory):
        if group[1] & 0x70 or (group[1] & 0x80 and group[2] & 0x60):
            continue
        opcode_offset = group[0] >> 4
        opcode = group[opcode_offset]
        if (opcode & 0xEB) != 0xEA:
            continue
        lower = group[opcode_offset + 1 + bool(opcode & 0x10):]
        if (len(lower) < 6 or not (lower[0] & 0x80) or
            (lower[1] & 0xC0) != 0x40 or not (lower[2] & 0x80) or
            not (lower[4] & 4)):
            continue
        bank = ((lower[0] >> 6) & 1) | ((lower[2] >> 3) & 2) | ((lower[4] >> 1) & 4)
        if bank != 6:
            continue
        offset = ((lower[0] & 63) | ((lower[2] & 4) << 4) |
                  ((lower[4] & 2) << 6) | ((lower[5] & 7) << 8))
        if (offset & 7) == 2:
            bases.append(offset >> 3)
    return bases


def final_groups(directory):
    log = (directory / 'usc.log').read_text()
    evidence = 'shader ir local-memory compiler evidence:\n'
    if evidence in log:
        return log.split(evidence, 1)[1].split('\nSUNSTONE_META ', 1)[0]
    return log.split('shader ir after passes:\n', 1)[1].split('\nCS shader:', 1)[0]


def compare_inputs(before, after):
    manifests = [json.loads((d / 'manifest.json').read_text())
                 for d in (before, after)]
    for key in ('source_sha256', 'spirv_sha256', 'sysval_ranges'):
        assert manifests[0][key] == manifests[1][key], key
    assert manifests[0]['metadata'][1:] == manifests[1]['metadata'][1:]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('baseline', type=Path)
    parser.add_argument('candidate', type=Path)
    parser.add_argument('mutation_baseline', type=Path)
    parser.add_argument('mutation_candidate', type=Path)
    parser.add_argument('--expected-macs', required=True, type=int)
    args = parser.parse_args()

    compare_inputs(args.baseline, args.candidate)
    assert not indexed_smadds(args.baseline)
    bases = indexed_smadds(args.candidate)
    printed = re.findall(r's0 = cf(\d+)\[idx0\][^\n]*\bp0: imadd32\.s ',
                         final_groups(args.candidate))
    assert bases == [int(value) for value in printed]
    assert len(bases) == args.expected_macs

    compare_inputs(args.mutation_baseline, args.mutation_candidate)
    # Confirm the first coefficient read feeds the MAC after an intervening
    # write to the same indexed address, so this actually tests invalidation.
    assert re.search(
        r's0 = (cf\d+\[idx0\])[^\n]*w0 = (r\d+)[^\n]*\n'
        r'.*?w0 = \1[^\n]*\n.*?s0 = \2[^\n]*\bp0: imadd32\.s ',
        final_groups(args.mutation_candidate), re.DOTALL,
    )
    assert (args.mutation_baseline / 'program.bin').read_bytes() == (
        args.mutation_candidate / 'program.bin').read_bytes()
    print(f'PASS {len(bases)} indexed S0 SMADD32 groups and coefficient mutation fallback')


if __name__ == '__main__':
    main()
