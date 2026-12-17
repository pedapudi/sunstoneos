#!/usr/bin/env python3
"""Exercise target creation, free-list growth, firmware cleanup and MMU retirement."""
import argparse
from pathlib import Path
import subprocess

CHECK_INPUTS = ['checks/gpu-vulkan-target']
GATE_RUNS = [['--output', '{output}']]
ROOT = Path(__file__).resolve().parents[1]

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--captured-frame', type=Path)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    binary = args.output / 'gpu-vulkan-target'
    sources = ['checks/gpu-vulkan-target.c', 'platform/a733/gpu_vulkan_target.c',
               'drivers/gpu/pvr_replay.c', 'drivers/gpu/pvr_render_context.c',
               'drivers/gpu/pvr_render_target.c', 'drivers/gpu/pvr_fw_heap.c',
               'drivers/gpu/pvr_cccb.c', 'drivers/gpu/pvr_ccb.c',
               'drivers/gpu/pvr_job_stream.c', 'kernel/umem/umem.c']
    subprocess.run(['clang-21', '-std=c11', '-g', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I' + str(ROOT/'checks/gpu-vulkan-target'), '-I' + str(ROOT/'include'),
                    *(str(ROOT/name) for name in sources), '-Wl,--wrap=pvr_ccb_submit',
                    '-Wl,--wrap=pvr_ccb_collect', '-Wl,--wrap=pvr_ccb_submit_noreply',
                    '-o', str(binary)], check=True)
    subprocess.run([binary.resolve()], check=True)
    if args.captured_frame:
        subprocess.run([binary.resolve(), args.captured_frame], check=True)

if __name__ == '__main__':
    main()
