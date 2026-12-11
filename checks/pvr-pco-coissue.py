#!/usr/bin/env python3
"""Verify general multi-phase PCO co-issue invariants and static group/MAC gains."""

import argparse
from pathlib import Path
import re

GATE_WAIVED = ('inputs | needs pristine and patched Mesa compiler captures. '
               'sdk/mesa/README.md gives the host reproduction commands.')

COMMON_RE = re.compile(r'\bs[0-5] = (?:(?:cf|sh|po)\d+|[^\s,]+\[idx[01]\])')


def final_ir(path, shader_name=None):
    text = path.read_text()
    if shader_name:
        marker = f'shader ir after passes:\nname: "{shader_name}"\n'
        ir = text.split(marker, 1)[1].split('\nname:', 1)[0]
    else:
        ir = text.split('shader ir after passes:\n', 1)[1].split('\nCS shader:', 1)[0]
    return ir


def group_lines(ir):
    return [line for line in ir.splitlines() if re.match(r'^\s+\d{4}: \{', line)]


def loop_lines(ir, loop_label='loop L0'):
    if loop_label not in ir:
        return []
    body = ir.split(loop_label + ' {', 1)[1]
    depth = 1
    out = []
    for line in body.splitlines():
        depth += line.count('{') - line.count('}')
        if depth <= 0:
            break
        if re.match(r'^\s+\d{4}: \{', line):
            out.append(line)
    return out


def check_group_safety(ir, label):
    groups = group_lines(ir)
    assert groups, f'{label}: no instruction groups found'
    for line in groups:
        if 'p0:' not in line:
            continue
        sources = line.split(' p0: ', 1)[0]
        # Only inspect multi-phase groups we formed (p0+p1 or p0+p2_pck without p2_tst/mov).
        is_multi = ('p1:' in line) or ('p2_pck:' in line and 'p2_tst:' not in line and 'p2_mov:' not in line)
        if not is_multi:
            continue
        common_hits = COMMON_RE.findall(sources)
        assert len(common_hits) <= 1, f'{label}: >1 common-store/indexed read in {line.strip()}'
        if 'p1:' in line and 'p2_tst:' not in line and 'p2_mov:' not in line:
            regs = dict(re.findall(r'\b(s[0-5]) = (r\d+)\b', sources))
            wm = re.search(r'w0 = (r\d+), w1 = (r\d+)', line)
            if wm:
                w0, w1 = wm.groups()
                assert w0 != w1, f'{label}: duplicate writeback dest in {line.strip()}'
                if 'p2_pck:' not in line:
                    assert w0 not in {regs.get(s) for s in ('s0', 's1', 's2')}, \
                        f'{label}: w0 aliases P0 src in {line.strip()}'
                    assert w1 not in {regs.get(s) for s in ('s3', 's4', 's5')}, \
                        f'{label}: w1 aliases P1 src in {line.strip()}'
    return groups


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--pristine-ir', type=Path, required=True)
    parser.add_argument('--grouped-ir', type=Path, required=True)
    parser.add_argument('--vk-logs', type=Path, required=True)
    args = parser.parse_args()

    # 1. Looped FP32 throughput (checks/pvr-compute-fp32.cl: 16 MACs/iter)
    fp32_base = check_group_safety(final_ir(args.pristine_ir / 'fp32-baseline/usc.log', 'cs_fp32_throughput_common'), 'fp32-base')
    fp32_new = check_group_safety(final_ir(args.grouped_ir / 'fp32-grouped/usc.log', 'cs_fp32_throughput_common'), 'fp32-new')
    fp32_dual = sum(1 for g in fp32_new if 'p0: fmad' in g and 'p1: fmad' in g)
    assert len(fp32_new) < len(fp32_base) and fp32_dual == 8, f'fp32: {len(fp32_base)}->{len(fp32_new)}, dual={fp32_dual}'

    # 2. Integer local-memory GEMM (checks/pvr-compute-integer-local.cl: 64 MACs/iter in L1)
    int_base_ir = final_ir(args.pristine_ir / 'integer-local-baseline/usc.log', 'cs_integer_local_common')
    int_new_ir = final_ir(args.grouped_ir / 'integer-local/usc.log', 'cs_integer_local_common')
    int_base_all = check_group_safety(int_base_ir, 'integer-local-base')
    int_new_all = check_group_safety(int_new_ir, 'integer-local-new')
    int_base_loop = loop_lines(int_base_ir, 'loop L1')
    int_new_loop = loop_lines(int_new_ir, 'loop L1')
    int_main_p0p1 = sum(1 for g in int_new_loop if 'p1:' in g and 'bbyp0' not in g and 'p2_tst:' not in g)
    assert len(int_new_all) < len(int_base_all), f'integer-local total: {len(int_base_all)}->{len(int_new_all)}'
    assert len(int_new_loop) < len(int_base_loop) and len(int_new_loop) / 64.0 <= 2.70, \
        f'integer-local L1: {len(int_base_loop)}->{len(int_new_loop)}'
    assert int_main_p0p1 >= 16, f'integer-local expected >=16 main p0+p1 pairs in L1, got {int_main_p0p1}'

    # 3. Tiled linear GEMM (checks/pvr-compute-linear-tiled.cl: 64 MACs/iter in L1)
    lin_base_ir = final_ir(args.pristine_ir / 'linear-tiled-baseline/usc.log', 'cs_linear_tiled_common')
    lin_new_ir = final_ir(args.grouped_ir / 'linear-tiled/usc.log', 'cs_linear_tiled_common')
    check_group_safety(lin_base_ir, 'linear-tiled-base')
    check_group_safety(lin_new_ir, 'linear-tiled-new')
    lin_base_loop = loop_lines(lin_base_ir, 'loop L1')
    lin_new_loop = loop_lines(lin_new_ir, 'loop L1')
    assert len(lin_new_loop) < len(lin_base_loop) and len(lin_new_loop) / 64.0 <= 3.35, \
        f'linear-tiled L1: {len(lin_base_loop)}->{len(lin_new_loop)}'

    # 4. Exact Vulkan filter (apps/vulkan-compute-transfer/filter.comp: 128 MACs)
    fir_new_ir = final_ir(args.vk_logs / 'filter-candidate.log')
    fir_new = check_group_safety(fir_new_ir, 'filter-candidate')
    fir_dual = sum(1 for g in fir_new if 'p0: fmad' in g and 'p1: fmad' in g)
    assert fir_dual == 64, f'filter expected 64 dual FMADs, got {fir_dual}'

    # 5. Vulkan FP32 4x4 tiled GEMM (64 MACs/iter)
    gemm_base_ir = final_ir(args.vk_logs / 'fp32_gemm-pristine.log')
    gemm_new_ir = final_ir(args.vk_logs / 'fp32_gemm-new.log')
    gemm_base_all = check_group_safety(gemm_base_ir, 'fp32-gemm-base')
    gemm_new_all = check_group_safety(gemm_new_ir, 'fp32-gemm-new')
    gemm_base_loop = loop_lines(gemm_base_ir, 'loop L0')
    gemm_new_loop = loop_lines(gemm_new_ir, 'loop L0')
    gemm_dual = sum(1 for g in gemm_new_loop if 'p0: fmad' in g and 'p1: fmad' in g)
    gemm_p0p1 = sum(1 for g in gemm_new_loop if 'p1:' in g)
    assert gemm_dual == 32 and len(gemm_new_loop) < len(gemm_base_loop) and gemm_p0p1 > 50, \
        f'fp32_gemm: {len(gemm_base_loop)}->{len(gemm_new_loop)}, dual={gemm_dual}, p0+p1={gemm_p0p1}'

    print(
        f'PASS multi-phase PCO co-issue: '
        f'fp32 {len(fp32_base)}->{len(fp32_new)} (8/8 dual FMAD), '
        f'integer-local L1 {len(int_base_loop)}->{len(int_new_loop)} ({len(int_new_loop)/64:.3f} grp/MAC, {int_main_p0p1} main p0+p1), '
        f'linear-tiled loop {len(lin_base_loop)}->{len(lin_new_loop)} ({len(lin_new_loop)/64:.3f} grp/MAC), '
        f'filter {len(fir_new)} groups (64/64 dual FMAD), '
        f'fp32_gemm loop {len(gemm_base_loop)}->{len(gemm_new_loop)} ({len(gemm_new_loop)/64:.3f} grp/MAC, 32/32 dual FMAD, {gemm_p0p1} p0+p1)'
    )


if __name__ == '__main__':
    main()
