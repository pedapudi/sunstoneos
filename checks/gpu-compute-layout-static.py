#!/usr/bin/env python3
"""Verify static USC instruction-group counts, dual-issue FMAD pairing, and
resource bounds for the 12 GPU compute and diagnostic probe shaders across
pristine Mesa and the SDK PCO overlay."""
import argparse
import collections
import json
import pathlib
import re
import sys

GATE_WAIVED = ('inputs | needs compiled PCO captures of shaders/gpu_layout_*.cl from pristine '
               'Mesa and the SDK PCO overlay; docs/designs/gpu-compute-layout.md gives the '
               'reproduction commands.')

SHADERS = (
    # (name, profile, expected_macs_per_iter, overlay_min_paired_fmads, max_overlay_grp_per_64)
    ('gpu_layout_gemm_f32',          4, 256,  96, 102.0),
    ('gpu_layout_gemm_i32_exact',    4, 128,   0, 145.0),
    ('gpu_layout_gemm_i8_f32_exact', 3, 256, 112,  78.0),
    ('gpu_layout_gemm_f16',          3, 256, 112,  70.0),
    ('gpu_layout_gemm_f32_local',    4, 128,  48, 122.0),
    ('gpu_layout_conv2d_f32',        4, 128,  48, 120.0),
    ('gpu_layout_conv2d_i32_exact',  4, 128,   0, 142.0),
    ('gpu_layout_conv2d_f16',        4, 128,  40, 112.0),
    ('gpu_layout_elemwise_fma_f32',  3,   8,   4, 400.0),
    ('gpu_layout_reduce_sum_f32',    4,   4,   0, 420.0),
)

PROBES = (
    # (name, profile, expected_hot_loads)
    ('gpu_layout_bw_probe',      3, 2),
    ('gpu_layout_bw_probe_ld16', 3, 2),
)


def decode_groups(blob):
    code = blob[8:]
    if len(code) != int.from_bytes(blob[5:7], 'little') * 4:
        raise ValueError('USC binary length differs from precompiled resource header')
    offset = 0
    while offset < len(code):
        words = code[offset] & 15 or 16
        end = offset + words * 2
        if end > len(code):
            raise ValueError('USC instruction group extends past end of binary')
        yield code[offset:end]
        offset = end


def binary_fmad_counts(blob):
    """Count single and dual-issue (phase 0 + phase 1) FMAD groups from raw USC bytes."""
    counts = collections.Counter()
    for group in decode_groups(blob):
        extended = group[1] & 0x80
        if extended and group[2] & 0x60:
            continue
        organization = (group[1] >> 4) & 7
        if organization not in (0, 3):
            continue
        phase = group[0] >> 4
        first = group[phase]
        if first >> 5 != 6:
            continue
        if organization == 0:
            counts['single'] += 1
        else:
            second = group[phase + (2 if first & 16 else 1)]
            if second >> 5 != 6 or (group[1] & 6) != 6:
                raise ValueError('Paired FMAD has invalid phase or destination encoding')
            counts['paired'] += 1
    return counts


def analyze_capture(directory, profile):
    manifest = json.loads((directory / 'manifest.json').read_text())
    meta = manifest['metadata']
    if meta[5] != 0 or meta[6] != 0:
        raise ValueError(f'{directory.name}: nonzero scratch ({meta[5]}) or spills ({meta[6]})')
    if meta[10] * meta[11] * meta[12] != 32:
        raise ValueError(f'{directory.name}: workgroup size {meta[10:13]} != 32')

    blob = (directory / 'program.bin').read_bytes()
    groups_bin = list(decode_groups(blob))
    total_groups = len(groups_bin)
    bin_fmad = binary_fmad_counts(blob)

    log = (directory / 'usc.log').read_text()
    marker = 'local-memory compiler evidence' if profile == 4 else 'shader ir after passes:'
    ir = log.split(marker, 1)[1]
    for line in ir.splitlines():
        if 'p0:' not in line:
            continue
        m_p0 = re.search(r'\bp0:\s*([a-z0-9_.]+)\s+([^;]+);', line)
        if m_p0 and m_p0.group(1).split('.')[0] in ('imadd32', 'iadd32', 'imul32', 'add64_32', 'imadd64'):
            if not re.search(r'\bfte\b', m_p0.group(2)):
                prefix = line.split(' p0:', 1)[0]
                if (re.search(r'\bis0\s*=', prefix) or re.search(r'\bis[1-5]\s*=\s*fte\b', prefix)
                        or re.search(r'\b(?:p2_pck|p2_tst|p2_mov):[^;]*\bfte\b', line)):
                    raise ValueError(f'{directory.name}: INT32_64 Phase 0 clobbers IS0/FTE in {line.strip()}')
    blocks = re.split(r'(?=\s*block B\d+:)', ir)
    hot = max(blocks, key=lambda b: b.count('fmad ') + b.count('imadd32.s ') + b.count('fadd ') + b.count('backend: ld '))
    hot_indices = [int(i) for i in re.findall(r'^\s+(\d+):', hot, re.M)]
    hot_groups = len(hot_indices)
    hot_bytes = sum(len(groups_bin[i]) for i in hot_indices) if hot_indices and max(hot_indices) < total_groups else 0
    p0_fmad = hot.count('p0: fmad ')
    p1_fmad = hot.count('p1: fmad ')
    p0_fadd = hot.count('p0: fadd ')
    p1_fadd = hot.count('p1: fadd ')
    imad = hot.count('imadd32.s ')
    unpck = hot.count('unpck')
    ld = hot.count('backend: ld ')
    wdf = hot.count('ctrl: wdf ')
    ops = (p0_fmad + p1_fmad + imad) or (p0_fadd + p1_fadd)

    temps = meta[0]
    local_words = meta[13]
    # BXM-4-64 unified store (896 words/cluster) holds both round_up_4(temps)
    # and the 8 CDM vertex-in registers configured by pvr_compute_job.c.
    temp_tasks = 896 // (((temps + 3) // 4) * 4 + 8)
    cs_tasks = 4096 // (((meta[2] + 15) // 16) * 16) if local_words else 64
    resident_tasks = min(temp_tasks, cs_tasks, 64)
    grp_per_64 = round(hot_groups * 64.0 / ops, 2) if ops else 0.0
    ideal_gmac = round(16.128 * ops / hot_groups, 2) if ops else 0.0

    return {
        'temps': temps,
        'local_words': local_words,
        'code_bytes': len(blob) - 8,
        'hot_bytes': hot_bytes,
        'total_groups': total_groups,
        'resident_tasks': resident_tasks,
        'hot_groups': hot_groups,
        'hot_ops': ops,
        'p0_fmad': p0_fmad,
        'p1_fmad': p1_fmad,
        'imadd32_s': imad,
        'unpck': unpck,
        'ld': ld,
        'wdf': wdf,
        'binary_fmad_single': bin_fmad['single'],
        'binary_fmad_paired': bin_fmad['paired'],
        'groups_per_64_ops': grp_per_64,
        'ideal_issue_gmac_per_s': ideal_gmac,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('captures', type=pathlib.Path,
                        help='Directory holding pristine-<shader> and overlay-<shader> captures')
    parser.add_argument('--output', type=pathlib.Path, help='Optional output directory for report JSON')
    args = parser.parse_args()

    report = {'schema': 'sunstone-gpu-compute-layout-static-v1', 'shaders': {}}
    for name, profile, expected_ops, min_paired, max_g64 in SHADERS:
        pristine = analyze_capture(args.captures / f'pristine-{name}', profile)
        overlay = analyze_capture(args.captures / f'overlay-{name}', profile)
        if pristine['hot_ops'] != expected_ops or overlay['hot_ops'] != expected_ops:
            raise ValueError(f'{name}: expected {expected_ops} hot ops, got {pristine["hot_ops"]}/{overlay["hot_ops"]}')
        if pristine['binary_fmad_paired'] != 0:
            raise ValueError(f'{name}: pristine Mesa unexpectedly emitted paired FMADs')
        if overlay['binary_fmad_paired'] < min_paired:
            raise ValueError(f'{name}: overlay paired FMADs {overlay["binary_fmad_paired"]} < {min_paired}')
        if overlay['groups_per_64_ops'] > max_g64:
            raise ValueError(f'{name}: overlay groups/64 ops {overlay["groups_per_64_ops"]} > {max_g64}')
        if overlay['hot_bytes'] > 8192:
            raise ValueError(f'{name}: overlay hot loop {overlay["hot_bytes"]} B exceeds 8 KiB L0 USC I-cache')
        report['shaders'][name] = {'profile': profile, 'pristine': pristine, 'overlay': overlay}

    report['probes'] = {}
    for name, profile, expected_ld in PROBES:
        pristine = analyze_capture(args.captures / f'pristine-{name}', profile)
        overlay = analyze_capture(args.captures / f'overlay-{name}', profile)
        if pristine['ld'] != expected_ld or overlay['ld'] != expected_ld:
            raise ValueError(f'{name}: expected {expected_ld} hot loads, got {pristine["ld"]}/{overlay["ld"]}')
        report['probes'][name] = {'profile': profile, 'pristine': pristine, 'overlay': overlay}

    if args.output:
        args.output.mkdir(parents=True, exist_ok=True)
        (args.output / 'static-summary.json').write_text(json.dumps(report, indent=2) + '\n')
    print(f'PASS gpu-compute-layout-static: {len(SHADERS)} compute shaders + {len(PROBES)} probes verified across pristine and overlay PCO')
    return 0


if __name__ == '__main__':
    sys.exit(main())
