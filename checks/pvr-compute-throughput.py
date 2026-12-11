#!/usr/bin/env python3
"""Check PCO compute encodings and fallback behavior in the A/B compiler captures."""
import argparse
import collections
import pathlib
import re
import struct

GATE_WAIVED = ('inputs | needs pinned and patched Mesa compiler captures and the external mimus shader. '
               'sdk/mesa/README.md gives the host reproduction commands.')


def groups(blob):
    # pco_data.h:250–263 and pco_isa.py:199–238 in Mesa 86c7176d.
    code = blob[8:]
    if len(code) != int.from_bytes(blob[5:7], 'little') * 4:
        raise ValueError('USC binary length differs from the resource header')
    offset = 0
    while offset < len(code):
        words = code[offset] & 15 or 16
        end = offset + words * 2
        if end > len(code):
            raise ValueError('USC group extends beyond the binary')
        yield code[offset:end]
        offset = end


def fmad_groups(blob):
    # pco_isa.py:142–152 defines p0/p0_p1. Binary phases are written in reverse
    # order after decode-assist bytes (pco_binary.c:62–76). The FMAD opcode
    # and its extension bit are defined at pco_isa.py:925,1101–1102,1526–1556.
    counts = collections.Counter()
    for group in groups(blob):
        extended = group[1] & 0x80
        if extended and group[2] & 0x60:
            continue
        organization = group[1] >> 4 & 7
        if organization not in (0, 3):
            continue
        phase = group[0] >> 4
        first = group[phase]
        if organization == 0:
            if first >> 5 == 6:
                counts['single'] += 1
        else:
            second = group[phase + (2 if first & 16 else 1)]
            p1_fmad = (first >> 5 == 6)
            p0_fmad = (second >> 5 == 6)
            if not (p0_fmad or p1_fmad):
                continue
            if group[1] & 6 != 6:
                raise ValueError('Paired FMAD has the wrong destination encoding')
            if p0_fmad and p1_fmad:
                counts['paired'] += 1
            else:
                counts['mixed'] += 1
    return counts


def final_ir(directory, name):
    marker = f'shader ir after passes:\nname: "{name}"\n'
    return (directory / 'usc.log').read_text().split(marker, 1)[1].split('\nname:', 1)[0]


def shader_array(directory, name):
    generated = (directory / 'kernel.c').read_text()
    array = re.search(rf'static const uint32_t {name}_0_common\[\d+\] = \{{(.*?)\}};', generated, re.S)[1]
    return b''.join(struct.pack('<I', int(word, 16)) for word in re.findall(r'0x[0-9a-fA-F]+', array))


def width_guards(directory):
    ir = final_ir(directory, 'cs_bitfields_common')
    lines = re.findall(r'^\s+\d+: (.*)$', ir, re.M)
    widths = collections.Counter()
    guards = collections.Counter()
    for extract, successor in zip(lines, lines[1:]):
        if 'p0: msk_bbyp0s1 ' not in extract:
            continue
        width = re.search(r'\bs0 = (\w+)', extract)[1]
        width_class = width if width.startswith('sc') else 'dynamic'
        widths[width_class] += 1
        if 'p2_tst: tst.u32.z.phase2end' in successor and f's1 = {width},' in successor:
            dest = re.search(r'\bw0 = (\w+) }', extract)[1]
            if f's0 = {dest},' in successor:
                guards[width_class] += 1
    return widths, guards


def integer_loop(directory):
    ir = final_ir(directory, 'cs_mimus_linear_common')
    body = ir.split('block B12:\n', 1)[1].split('/* loop L1 interlogue start */', 1)[0]
    return (len(re.findall(r'^\s+\d+:', body, re.M)), body.count('imadd32.s '),
            body.count('shift.asr_mtb '), body.count('p2_mov: movc '),
            body.count('backend: ld '), body.count('ctrl: wdf '))


def expect(actual, expected, label):
    if actual != expected:
        if isinstance(actual, bytes):
            raise ValueError(f'{label}: bytes differ')
        raise ValueError(f'{label}: expected {expected}, found {actual}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('captures', type=pathlib.Path)
    parser.add_argument('--dense-fp32', type=pathlib.Path, help='Capture of the fully unrolled FP32 program')
    parser.add_argument('--interleaved-fp32', type=pathlib.Path, help='Capture of the four FP32 partial chains')
    parser.add_argument('--spaced-fp32', type=pathlib.Path, help='Capture of the eight FP32 partial chains')
    parser.add_argument('--general-groups', action='store_true',
                        help='Expect full multi-phase grouping (pco-general-groups.patch)')
    args = parser.parse_args()
    before, after = args.captures / 'fp32-baseline', args.captures / 'fp32-grouped'
    expect((before / 'kernel.spv').read_bytes(), (after / 'kernel.spv').read_bytes(), 'FP32 input')
    expect(fmad_groups((before / 'program.bin').read_bytes()), {'single': 16}, 'Baseline FMAD groups')
    expected_fp32 = {'paired': 8} if args.general_groups else {'single': 2, 'paired': 7}
    expect(fmad_groups((after / 'program.bin').read_bytes()), expected_fp32, 'Paired FMAD groups')

    if args.dense_fp32:
        dense = (args.dense_fp32 / 'program.bin').read_bytes()
        expect(fmad_groups(dense), {'single': 2, 'paired': 255}, 'Straight-line FMAD groups')
        ir = final_ir(args.dense_fp32, 'cs_fp32_throughput_common')
        fmad = [int(n) for n in re.findall(r'^\s*(\d+): [^\n]*p0: fmad ', ir, re.M)]
        expect(fmad, list(range(fmad[0], fmad[0] + 257)), 'Straight-line FMAD sequence')
        print(f'PASS straight-line FP32: {len(list(groups(dense)))} groups, {len(dense) - 8} instruction bytes')

    if args.interleaved_fp32:
        interleaved = (args.interleaved_fp32 / 'program.bin').read_bytes()
        expected_interleaved = {'paired': 253, 'mixed': 3, 'single': 1} if args.general_groups else {'single': 4, 'paired': 253}
        expect(fmad_groups(interleaved), expected_interleaved, 'Interleaved FMAD groups')
        ir = final_ir(args.interleaved_fp32, 'cs_fp32_throughput_common')
        writes = re.findall(r'p0: fmad [^\n]*p1: fmad [^\n]*w0 = (r\d+), w1 = (r\d+)', ir)
        expect(len(writes), 253, 'Interleaved register pairs')
        for current, following in zip(writes, writes[1:]):
            expect(bool(set(current) & set(following)), False, 'Adjacent pairs write different accumulators')
        print(f'PASS interleaved FP32: {len(list(groups(interleaved)))} groups, {len(interleaved) - 8} instruction bytes')

    if args.spaced_fp32:
        spaced = (args.spaced_fp32 / 'program.bin').read_bytes()
        expected_spaced = {'paired': 256} if args.general_groups else {'single': 2, 'paired': 255}
        expect(fmad_groups(spaced), expected_spaced, 'Eight-chain FMAD groups')
        ir = final_ir(args.spaced_fp32, 'cs_fp32_throughput_common')
        writes = re.findall(r'p0: fmad [^\n]*p1: fmad [^\n]*w0 = (r\d+), w1 = (r\d+)', ir)
        expect(len(writes), 256 if args.general_groups else 255, 'Eight-chain register pairs')
        # The prologue and epilogue can assign different registers to the partial sums.
        steady = [set(pair) for pair in writes[8:-8]]
        for distance in (1, 2, 3):
            for current, following in zip(steady, steady[distance:]):
                expect(bool(current & following), False, f'Eight-chain writes {distance} groups apart')
        print(f'PASS eight-chain FP32: {len(list(groups(spaced)))} groups, {len(spaced) - 8} instruction bytes')

    before, after = args.captures / 'isa-baseline', args.captures / 'isa-grouped'
    original = shader_array(before, 'cs_dependent_common')
    expect(fmad_groups(original), {'single': 2}, 'Dependent FMAD groups')
    dependency_ir = final_ir(before, 'cs_dependent_common')
    first, second = re.findall(r'^\s+(\d+): \{ (s0 = r.* p0: fmad .* w0 = r\d+) }$', dependency_ir, re.M)
    first_register = first[1].split('w0 = ')[1]
    expect(int(second[0]) - int(first[0]), 1, 'Dependent FMAD adjacency')
    expect(second[1].split('s2 = ')[1].split(',')[0], first_register, 'Dependent FMAD operand')
    if args.general_groups:
        dep_after = final_ir(after, 'cs_dependent_common')
        dep_groups = re.findall(r'^\s+(\d+): \{ .*p0: fmad .* \}$', dep_after, re.M)
        expect(len(dep_groups), 2, 'Dependent FMAD stays in two sequential groups')
        expect(int(dep_groups[1]) - int(dep_groups[0]), 1, 'Dependent FMAD adjacency after general grouping')
        expect(fmad_groups(shader_array(after, 'cs_dependent_common'))['paired'], 0,
               'Dependent FMAD must not pair with itself')
    else:
        expect(shader_array(after, 'cs_dependent_common'), original, 'Dependent FMAD binary')
    widths = {'sc0': 1, 'sc8': 1, 'sc16': 1, 'dynamic': 2}
    expect(width_guards(before), (widths, widths), 'Baseline bitfield widths and guards')
    expect(width_guards(after), (widths, {'sc0': 1, 'dynamic': 2}), 'Optimized bitfield widths and guards')

    before, after = args.captures / 'integer-baseline', args.captures / 'integer-grouped'
    expect((before / 'kernel.spv').read_bytes(), (after / 'kernel.spv').read_bytes(), 'Integer input')
    expect(integer_loop(before), (206, 64, 32, 32, 12, 12), 'Baseline integer loop')
    expect(integer_loop(after), (174, 64, 32, 0, 12, 12), 'Optimized integer loop')
    print('PASS PCO dual FMAD, dependent FMAD, and signed/unsigned bitfield widths')


if __name__ == '__main__':
    main()
