#!/usr/bin/env python3
"""Verify general multi-phase PCO co-issue invariants and static group/MAC gains."""

import argparse
from collections import Counter
from pathlib import Path
import re

GATE_WAIVED = ('inputs | needs pristine and patched Mesa compiler captures. '
               'sdk/mesa/README.md gives the host reproduction commands.')

COMMON_RE = re.compile(r'\bs[0-5] = (?:(?:cf|sh|po)\d+|[^\s,]+\[idx[01]\])')
INT32_64_OPS = frozenset(('imadd32', 'iadd32', 'imul32', 'add64_32', 'imadd64'))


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
        # INT32_64 Phase 0 ops drive FTE in hardware; IMADD32 has no logical FTE output.
        m_p0 = re.search(r'\bp0:\s*([a-z0-9_.]+)\s+([^;]+);', line)
        if m_p0 and m_p0.group(1).split('.')[0] in INT32_64_OPS and not re.search(r'\bfte\b', m_p0.group(2)):
            assert not re.search(r'\bis0\s*=', sources), f'{label}: INT32_64 Phase 0 clobbers IS0 in {line.strip()}'
            assert not re.search(r'\bis[1-5]\s*=\s*fte\b', sources), f'{label}: INT32_64 Phase 0 clobbers FTE in {line.strip()}'
            assert not re.search(r'\b(?:p2_pck|p2_tst|p2_mov):[^;]*\bfte\b', line), \
                f'{label}: INT32_64 Phase 0 clobbers Phase 2 FTE in {line.strip()}'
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


def count_overlapped_wdf_pairs(groups):
    return sum(1 for i in range(len(groups) - 1)
               if 'ctrl: wdf drc0;' in groups[i] and 'ctrl: wdf drc1;' in groups[i + 1])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--pristine-ir', type=Path, required=True)
    parser.add_argument('--grouped-ir', type=Path, required=True)
    parser.add_argument('--vk-logs', type=Path, required=True)
    parser.add_argument('--fp32-alu', type=Path)
    parser.add_argument('--dependent-load', type=Path)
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
    int_base_mbyps = sum(g.count('mbyp ') for g in int_base_loop)
    int_new_mbyps = sum(g.count('mbyp ') for g in int_new_loop)
    assert len(int_new_all) < len(int_base_all), f'integer-local total: {len(int_base_all)}->{len(int_new_all)}'
    assert len(int_new_loop) < len(int_base_loop) and len(int_new_loop) / 64.0 <= 2.50, \
        f'integer-local L1: {len(int_base_loop)}->{len(int_new_loop)}'
    assert int_new_mbyps < int_base_mbyps and int_new_mbyps <= 36, \
        f'integer-local expected loop-edge mbyp coalescing in L1, got {int_base_mbyps}->{int_new_mbyps}'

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
    fir_ovlp = count_overlapped_wdf_pairs(fir_new)
    assert fir_dual == 64, f'filter expected 64 dual FMADs, got {fir_dual}'
    assert fir_ovlp >= 2, f'filter expected >=2 overlapped vector-load DRC pairs, got {fir_ovlp}'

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

    extra = []
    if args.fp32_alu:
        alu_ir = final_ir(args.fp32_alu, 'cs_fp32_throughput_common')
        alu_all = check_group_safety(alu_ir, 'fp32-alu')
        alu_loop = loop_lines(alu_ir, 'loop L0')
        alu_duals = [g for g in alu_loop if 'p0: fmad' in g and 'p1: fmad' in g]
        alu_mbyps = sum(g.count('mbyp ') for g in alu_loop)
        tm = re.search(r'/\* temps: (\d+) \*/', alu_ir)
        alu_temps = int(tm.group(1)) if tm else 999
        col8 = sum(max(Counter(int(x) % 8 for x in re.findall(r's[0-5] = r(\d+)', g)).values()) - 1
                   for g in alu_duals)
        assert len(alu_duals) == 128, f'fp32-alu expected 128 dual FMADs, got {len(alu_duals)}'
        assert alu_temps <= 16, f'fp32-alu expected <=16 temps after loop coalescing, got {alu_temps}'
        assert alu_mbyps <= 6, f'fp32-alu expected <=6 loop mbyps after coalescing, got {alu_mbyps}'
        assert col8 == 0, f'fp32-alu expected 0 mod-8 bank collisions, got {col8}'
        assert count_overlapped_wdf_pairs(alu_all) >= 1, 'fp32-alu expected overlapped vector loads'
        extra.append(f'fp32_alu {len(alu_loop)} L0 groups ({alu_temps} temps, {alu_mbyps} mbyps, 0 bank collisions)')

    if args.dependent_load:
        dep_ir = final_ir(args.dependent_load)
        dep_all = check_group_safety(dep_ir, 'dependent-load')
        dep_ovlp = count_overlapped_wdf_pairs(dep_all)
        dep_drc1 = sum(1 for g in dep_all if 'drc1' in g)
        assert dep_ovlp == 0 and dep_drc1 == 0, \
            f'dependent-load must stay serial, got ovlp={dep_ovlp} drc1={dep_drc1}'
        extra.append('dependent-load serial (0 drc1)')

    suffix = (', ' + ', '.join(extra)) if extra else ''
    print(
        f'PASS multi-phase PCO co-issue: '
        f'fp32 {len(fp32_base)}->{len(fp32_new)} (8/8 dual FMAD), '
        f'integer-local L1 {len(int_base_loop)}->{len(int_new_loop)} ({len(int_new_loop)/64:.3f} grp/MAC, {int_base_mbyps}->{int_new_mbyps} mbyps), '
        f'linear-tiled loop {len(lin_base_loop)}->{len(lin_new_loop)} ({len(lin_new_loop)/64:.3f} grp/MAC), '
        f'filter {len(fir_new)} groups (64/64 dual FMAD, {fir_ovlp} ld pairs), '
        f'fp32_gemm loop {len(gemm_base_loop)}->{len(gemm_new_loop)} ({len(gemm_new_loop)/64:.3f} grp/MAC, 32/32 dual FMAD, {gemm_p0p1} p0+p1)'
        f'{suffix}'
    )


if __name__ == '__main__':
    main()
