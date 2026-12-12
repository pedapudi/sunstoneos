#!/usr/bin/env python3
"""Verify the GPU operand layout SDK and all 12 unchanged compute shaders against CPU references."""
import argparse
import json
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = [
    'include/sunstone_gpu_layout.h',
    'sdk/gpu-layout/sunstone_gpu_layout.c',
    'shaders/gpu_layout_gemm_f32.cl',
    'shaders/gpu_layout_gemm_i32_exact.cl',
    'shaders/gpu_layout_gemm_i8_f32_exact.cl',
    'shaders/gpu_layout_gemm_f16.cl',
    'shaders/gpu_layout_gemm_f32_local.cl',
    'shaders/gpu_layout_conv2d_f32.cl',
    'shaders/gpu_layout_conv2d_i32_exact.cl',
    'shaders/gpu_layout_conv2d_f16.cl',
    'shaders/gpu_layout_elemwise_fma_f32.cl',
    'shaders/gpu_layout_reduce_sum_f32.cl',
    'shaders/gpu_layout_bw_probe.cl',
    'shaders/gpu_layout_bw_probe_ld16.cl',
    'checks/gpu-compute-layout/pco/usclib/libcl.h',
    'checks/gpu-compute-layout/runner.c',
]
GATE_RUNS = [['--output', '{output}']]

SHADERS = (
    'gpu_layout_gemm_f32',
    'gpu_layout_gemm_i32_exact',
    'gpu_layout_gemm_i8_f32_exact',
    'gpu_layout_gemm_f16',
    'gpu_layout_gemm_f32_local',
    'gpu_layout_conv2d_f32',
    'gpu_layout_conv2d_i32_exact',
    'gpu_layout_conv2d_f16',
    'gpu_layout_elemwise_fma_f32',
    'gpu_layout_reduce_sum_f32',
    'gpu_layout_bw_probe',
    'gpu_layout_bw_probe_ld16',
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--cc', default='clang')
    args = parser.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)

    # 1. Pure freestanding AArch64 compile check of the SDK library
    aarch64_obj = out / 'sunstone_gpu_layout_aarch64.o'
    subprocess.run([
        args.cc, '--target=aarch64-none-elf', '-march=armv8-a', '-ffreestanding',
        '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror', '-Wpedantic',
        '-I' + str(ROOT / 'include'),
        '-c', str(ROOT / 'sdk/gpu-layout/sunstone_gpu_layout.c'),
        '-o', str(aarch64_obj),
    ], check=True)

    # 2. Host sanitized build of the SDK library + every unchanged shader TU + runner
    san_flags = ['-std=c11', '-O2', '-g', '-fsanitize=address,undefined', '-fno-omit-frame-pointer']
    objs = []

    sdk_obj = out / 'sunstone_gpu_layout_host.o'
    subprocess.run([
        args.cc, *san_flags, '-Wall', '-Wextra', '-Werror', '-Wpedantic',
        '-I' + str(ROOT / 'include'),
        '-c', str(ROOT / 'sdk/gpu-layout/sunstone_gpu_layout.c'),
        '-o', str(sdk_obj),
    ], check=True)
    objs.append(sdk_obj)

    for name in SHADERS:
        obj = out / f'tu_{name}.o'
        subprocess.run([
            args.cc, '-x', 'cl', '-cl-std=CL2.0', '-O2', '-g',
            '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
            '-Wall', '-Wextra', '-Werror', '-Wno-unknown-pragmas', '-Wno-psabi',
            '-I' + str(ROOT / 'checks/gpu-compute-layout'),
            '-c', str(ROOT / 'shaders' / f'{name}.cl'), '-o', str(obj),
        ], check=True)
        objs.append(obj)

    runner_obj = out / 'runner.o'
    subprocess.run([
        args.cc, *san_flags, '-Wall', '-Wextra', '-Werror', '-Wpedantic', '-Wno-psabi',
        '-I' + str(ROOT / 'include'),
        '-c', str(ROOT / 'checks/gpu-compute-layout/runner.c'),
        '-o', str(runner_obj),
    ], check=True)
    objs.append(runner_obj)

    exe = out / 'gpu-compute-layout-host'
    subprocess.run([args.cc, *san_flags, *map(str, objs), '-pthread', '-lm', '-o', str(exe)], check=True)

    run = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
    (out / 'run.log').write_text(run.stdout + run.stderr)

    result = {
        'schema': 'sunstone-gpu-compute-layout-host-v1',
        'physical_access': False,
        'shaders_verified': list(SHADERS),
        'aarch64_freestanding_compile': True,
        'sanitizers': ['address', 'undefined'],
        'passed': True,
    }
    (out / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    print(run.stdout.strip())
    return 0


if __name__ == '__main__':
    sys.exit(main())
