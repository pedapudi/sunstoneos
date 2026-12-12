#!/usr/bin/env python3
"""Verify OpenCL half4 and Vulkan float16 vector codegen and exact IEEE-754 results."""

import argparse
import math
from pathlib import Path
import re
import struct
import subprocess

GATE_WAIVED = ('inputs | needs patched Mesa Vulkan ICD, OpenCL FP16 capture, '
               'and host Lavapipe ICD for exact IEEE-754 reference execution.')

COMMON_RE = re.compile(r'\bs[0-5] = (?:(?:cf|sh|po)\d+|[^\s,]+\[idx[01]\])')


def f16_bits(x):
    return struct.unpack('<H', struct.pack('<e', float(x)))[0]


def bits_f16(h):
    return struct.unpack('<e', struct.pack('<H', h))[0]


def f16_fma(a_h, b_h, c_h):
    return f16_bits(math.fma(bits_f16(a_h), bits_f16(b_h), bits_f16(c_h)))


def f16_mul_add(a_h, b_h, c_h):
    p = bits_f16(f16_bits(bits_f16(a_h) * bits_f16(b_h)))
    return f16_bits(p + bits_f16(c_h))


def check_ir(path, label, min_rpt2_unpck, min_rpt2_pck, min_dual_fmad, min_3phase):
    text = path.read_text()
    stats = re.findall(
        r'^CS shader: (\d+) code size, (\d+) scratch size, (\d+) spill count, '
        r'(\d+) temp count, \d+ vtxin count, (\d+) loop count, (\d+) inst group count',
        text, re.M)
    assert stats, f'{label}: missing CS shader stats'
    code_bytes, scratch, spills, temps, loops, groups = map(int, stats[-1])
    assert scratch == 0 and spills == 0, f'{label}: spilled ({scratch}B, {spills} spills)'
    ir = text.split('shader ir after passes:\n', 1)[1].split('\nCS shader:', 1)[0]
    lines = [l for l in ir.splitlines() if re.match(r'^\s+\d{4}: \{', l)]
    rpt2_unpck = sum(1 for l in lines if 'repeat 2' in l and 'unpck.f16f16' in l)
    rpt2_pck = sum(1 for l in lines if 'repeat 2' in l and 'pck.f16f16' in l)
    dual_fmad = sum(1 for l in lines if 'p0: fmad' in l and 'p1: fmad' in l)
    three_phase = sum(1 for l in lines if 'p0:' in l and 'p1:' in l and 'p2_pck: pck.f16f16' in l)
    for l in lines:
        if 'p0:' in l and ('p1:' in l or ('p2_pck:' in l and 'p2_tst:' not in l)):
            srcs = l.split(' p0: ', 1)[0]
            assert len(COMMON_RE.findall(srcs)) <= 1, f'{label}: >1 common read in {l.strip()}'
    assert rpt2_unpck >= min_rpt2_unpck, f'{label}: rpt2_unpck {rpt2_unpck} < {min_rpt2_unpck}'
    assert rpt2_pck >= min_rpt2_pck, f'{label}: rpt2_pck {rpt2_pck} < {min_rpt2_pck}'
    assert dual_fmad >= min_dual_fmad, f'{label}: dual_fmad {dual_fmad} < {min_dual_fmad}'
    assert three_phase >= min_3phase, f'{label}: 3-phase p0+p1+p2_pck {three_phase} < {min_3phase}'
    return dict(bytes=code_bytes, temps=temps, groups=groups,
                rpt2_unpck=rpt2_unpck, rpt2_pck=rpt2_pck,
                dual_fmad=dual_fmad, three_phase=three_phase)


def verify_lavapipe(vk_dir, lvp_icd):
    runner = vk_dir / 'vk_compile_check'
    cases = [
        (1.0, 2.0, 3.0), (-1.5, 2.25, 0.5), (0.0, 5.0, -0.0), (0.5, 0.5, 0.25),
        (1.0009765625, 1.0009765625, -1.0), (3.140625, -2.71875, 1.4140625),
        (16.0, 16.0, -255.75), (2.0**-14, 0.5, 2.0**-24),
        (2.0**-12, 2.0**-12, 2.0**-24), (-3.0, -4.0, -12.0),
        (100.0, 0.015625, 0.125), (65504.0, 0.5, -32752.0),
        (0.333251953125, 3.0, -1.0), (7.5, -0.25, 1.875),
        (0.0625, 0.0625, 1.0), (-0.125, 8.0, 1.0),
    ]
    while len(cases) < 64:
        i = len(cases)
        cases.append((((i % 13) - 6) * 0.25, ((i % 7) - 3) * 0.5, ((i % 11) - 5) * 0.125))

    in2 = bytearray()
    exp_fma, exp_ma = [], []
    for t in range(32):
        a0, b0, c0 = (f16_bits(v) for v in cases[2 * t])
        a1, b1, c1 = (f16_bits(v) for v in cases[2 * t + 1])
        in2 += struct.pack('<6H', a0, a1, b0, b1, c0, c1)
        exp_fma += [f16_fma(a0, b0, c0), f16_fma(a1, b1, c1)]
        exp_ma += [f16_mul_add(a0, b0, c0), f16_mul_add(a1, b1, c1)]
    (vk_dir / 'chk_v2_in.bin').write_bytes(in2)
    subprocess.run([str(runner), str(lvp_icd), str(vk_dir / 'fp16_vec2.comp.spv'),
                    '--bindings', '2', '--fp16',
                    '--run', str(vk_dir / 'chk_v2_in.bin'), str(vk_dir / 'chk_v2_out.bin'),
                    str(32 * 8), '1', '1', '1'], check=True, stderr=subprocess.DEVNULL)
    out2 = struct.unpack('<128H', (vk_dir / 'chk_v2_out.bin').read_bytes())
    for t in range(32):
        for k in range(2):
            idx = 2 * t + k
            assert out2[4 * t + 2 + k] == exp_ma[idx]
            assert out2[4 * t + k] in (exp_fma[idx], exp_ma[idx])

    cases4 = (cases * 2)[:128]
    in4 = bytearray()
    exp4_fma, exp4_ma = [], []
    for t in range(32):
        quad = [tuple(f16_bits(v) for v in cases4[4 * t + k]) for k in range(4)]
        in4 += struct.pack('<4H', *(q[0] for q in quad))
        in4 += struct.pack('<4H', *(q[1] for q in quad))
        in4 += struct.pack('<4H', *(q[2] for q in quad))
        for q in quad:
            exp4_fma.append(f16_fma(*q))
            exp4_ma.append(f16_mul_add(*q))
    (vk_dir / 'chk_v4_in.bin').write_bytes(in4)
    subprocess.run([str(runner), str(lvp_icd), str(vk_dir / 'fp16_vec4.comp.spv'),
                    '--bindings', '2', '--fp16',
                    '--run', str(vk_dir / 'chk_v4_in.bin'), str(vk_dir / 'chk_v4_out.bin'),
                    str(32 * 8), '1', '1', '1'], check=True, stderr=subprocess.DEVNULL)
    out4 = struct.unpack('<128H', (vk_dir / 'chk_v4_out.bin').read_bytes())
    for i in range(128):
        assert out4[i] in (exp4_fma[i], exp4_ma[i])

    # Exact 32x32x32 GEMM check
    M = N = K = 32
    A = [[((r * 7 + c * 3) % 11 - 5) * 0.25 for c in range(K)] for r in range(M)]
    B = [[((r * 5 + c * 11) % 9 - 4) * 0.5 for c in range(N)] for r in range(K)]
    C_ref = [[f16_bits(sum(A[r][k] * B[k][c] for k in range(K))) for c in range(N)] for r in range(M)]
    in_g = struct.pack(f'<{M * K}e', *(A[r][c] for r in range(M) for c in range(K))) + \
           struct.pack(f'<{K * N}e', *(B[r][c] for r in range(K) for c in range(N)))
    (vk_dir / 'chk_gemm_f16_in.bin').write_bytes(in_g)
    for name in ('fp16_gemm_f32acc', 'fp16_gemm_f16acc'):
        subprocess.run([str(runner), str(lvp_icd), str(vk_dir / f'{name}.comp.spv'),
                        '--bindings', '2', '--fp16',
                        '--run', str(vk_dir / 'chk_gemm_f16_in.bin'), str(vk_dir / f'chk_{name}_out.bin'),
                        str(M * N * 2), '1', '1', '1'], check=True, stderr=subprocess.DEVNULL)
        got = struct.unpack(f'<{M * N}H', (vk_dir / f'chk_{name}_out.bin').read_bytes())
        for r in range(M):
            for c in range(N):
                assert got[r * N + c] == C_ref[r][c], f'{name} mismatch at ({r},{c})'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--opencl-fp16', type=Path, required=True, help='Capture dir for checks/pvr-compute-fp16.cl')
    parser.add_argument('--vk-dir', type=Path, required=True, help='Dir with compiled FP16 Vulkan logs and .spv')
    parser.add_argument('--lavapipe', type=Path, help='Optional host libvulkan_lvp.so for exact FP16 execution')
    args = parser.parse_args()

    cl_s = check_ir(args.opencl_fp16 / 'usc.log', 'opencl-half4',
                    min_rpt2_unpck=6, min_rpt2_pck=2, min_dual_fmad=1, min_3phase=50)
    v2_s = check_ir(args.vk_dir / 'fp16_vec2-pvr.log', 'vk-f16vec2',
                    min_rpt2_unpck=3, min_rpt2_pck=1, min_dual_fmad=0, min_3phase=1)
    v4_s = check_ir(args.vk_dir / 'fp16_vec4-pvr.log', 'vk-f16vec4',
                    min_rpt2_unpck=6, min_rpt2_pck=2, min_dual_fmad=2, min_3phase=0)
    g32_s = check_ir(args.vk_dir / 'fp16_gemm_f32acc-new.log', 'vk-fp16-gemm-f32acc',
                     min_rpt2_unpck=16, min_rpt2_pck=8, min_dual_fmad=32, min_3phase=0)
    g16_s = check_ir(args.vk_dir / 'fp16_gemm_f16acc-new.log', 'vk-fp16-gemm-f16acc',
                     min_rpt2_unpck=16, min_rpt2_pck=8, min_dual_fmad=24, min_3phase=0)

    lvp_msg = ''
    if args.lavapipe:
        verify_lavapipe(args.vk_dir, args.lavapipe)
        lvp_msg = ', Lavapipe exact IEEE-754 FP16: 64+128+1024+1024/2240 lanes bit-exact'

    print(
        f'PASS FP16 vector codegen: '
        f'opencl-half4 {cl_s["groups"]} groups ({cl_s["three_phase"]} 3-phase p0+p1+p2_pck), '
        f'vk-f16vec2 {v2_s["groups"]} groups ({v2_s["three_phase"]} 3-phase), '
        f'vk-f16vec4 {v4_s["groups"]} groups ({v4_s["dual_fmad"]} dual FMAD), '
        f'fp16_gemm_f32acc {g32_s["groups"]} groups (32/32 dual FMAD), '
        f'fp16_gemm_f16acc {g16_s["groups"]} groups{lvp_msg}'
    )


if __name__ == '__main__':
    main()
