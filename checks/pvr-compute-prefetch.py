#!/usr/bin/env python3
"""Verify paired USC load/fence encodings and register lifetimes."""
import argparse
import json
import pathlib
import re

GATE_WAIVED = ('inputs | needs the pinned mimus shader and two separately built Mesa compiler '
               'captures. sdk/mesa/README.md gives the host reproduction commands.')


def counters(program):
    # Mesa 86c7176d pco_isa.py:182–235,1647–1658,1768–1777,1854–1912,
    # 2379–2393. Backend-only groups put the DMA opcode after the header.
    code = (program / 'program.bin').read_bytes()[8:]
    offset = 0
    while offset < len(code):
        end = offset + ((code[offset] & 15) or 16) * 2
        if end > len(code):
            raise ValueError('Instruction group exceeds USC size')
        group = code[offset:end]
        offset = end
        if not group[1] & 0x80:
            continue
        if group[2] & 0x60 == 0x60 and (group[2] >> 1 & 15) == 5:
            yield 'WDF', group[2] >> 7
        elif not group[2] & 0x60 and (group[1] >> 4 & 7) == 2:
            backend = group[3]
            if backend >> 5 == 7 and (backend & 7) == 1:
                yield 'LD', backend >> 3 & 1


REG = r'r(\d+)(?:\.\.(\d+))?'


def registers(match):
    start = int(match[0])
    end = int(match[1]) if match[1] else start
    return set(range(start, end + 1))


def verify_tile(program):
    shader = (program / 'usc.log').read_text().split('shader ir after passes:\n')[-1]
    tile = shader.split('block B12:\n', 1)[1].split('/* loop L1 interlogue start */', 1)[0]
    pending = {}
    pairs = 0
    for line in tile.splitlines():
        load = re.search(rf'\bs0 = {REG}, s3 = {REG} backend: ld s3, drc([01]),', line)
        if load:
            counter = int(load[5])
            address, result = registers(load.groups()[:2]), registers(load.groups()[2:4])
            protected = set().union(*(item for pair in pending.values() for item in pair))
            if counter in pending or (address | result) & protected or address & result:
                raise ValueError(f'Overlapping LD register or counter lifetime in {line.strip()}')
            if counter == 1:
                if 0 not in pending:
                    raise ValueError('DRC1 was issued with no outstanding DRC0 load')
                pairs += 1
            pending[counter] = address, result
            continue
        wait = re.search(r'ctrl: wdf drc([01]);', line)
        if wait:
            del pending[int(wait[1])]
            continue
        if pending:
            for address, result in pending.values():
                for read in re.findall(rf'\bs\d+ = {REG}', line):
                    if registers(read) & result:
                        raise ValueError(f'Premature result read in {line.strip()}')
                for write in re.findall(rf'\bw\d+ = {REG}', line):
                    if registers(write) & (result | address):
                        raise ValueError(f'Overwritten pending LD register in {line.strip()}')
    if pending or pairs != 6:
        raise ValueError(f'Expected six completed pairs per tile, found {pairs}')


def compare_inputs(serial, overlap):
    for name in ('source_sha256', 'spirv_sha256', 'metadata', 'sysval_ranges'):
        values = [json.loads((program / 'manifest.json').read_text())[name] for program in (serial, overlap)]
        if values[0] != values[1]:
            raise ValueError(f'Shader changed {name}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('serial', type=pathlib.Path, help='Exact Mimus shader with serial waits')
    parser.add_argument('overlap', type=pathlib.Path, help='Exact Mimus shader with overlapping loads')
    parser.add_argument('dependent_serial', type=pathlib.Path)
    parser.add_argument('dependent_overlap', type=pathlib.Path)
    args = parser.parse_args()

    compare_inputs(args.serial, args.overlap)
    serial = list(counters(args.serial))
    overlap = list(counters(args.overlap))
    if len(serial) != len(overlap) or any(event[1] for event in serial):
        raise ValueError('Serial and overlapping shaders differ in total LD/WDF count')
    pattern = [('LD', 0), ('LD', 1), ('WDF', 0), ('WDF', 1)]
    paired = [i for i, event in enumerate(overlap) if event == ('LD', 1)]
    if len(paired) != 6 or any(overlap[i - 1:i + 3] != pattern for i in paired):
        raise ValueError('Expected six encoded LD0, LD1, WDF0, WDF1 sequences')
    verify_tile(args.overlap)
    compare_inputs(args.dependent_serial, args.dependent_overlap)
    if (args.dependent_serial / 'program.bin').read_bytes() != (args.dependent_overlap / 'program.bin').read_bytes():
        raise ValueError('Dependent loads changed binary')
    print('PASS six encoded DRC pairs, retained physical addresses, dependent-load byte parity')


if __name__ == '__main__':
    main()
