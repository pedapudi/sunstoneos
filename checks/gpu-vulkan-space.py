#!/usr/bin/env python3
"""Run the native Vulkan BO mapping and table-publication checks on a host ledger."""
import argparse
from pathlib import Path
import subprocess

GATE_RUNS = [['--output', '{output}']]
ROOT = Path(__file__).resolve().parents[1]

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    binary = args.output / 'gpu-vulkan-space'
    sources = ['checks/gpu-vulkan-space.c', 'platform/a733/gpu_vulkan_space.c',
               'platform/a733/gpu_space.c', 'drivers/gpu/pvr_gpu_vm_space.c', 'kernel/umem/umem.c']
    subprocess.run(['clang-21', '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I' + str(ROOT / 'include'), *(str(ROOT / name) for name in sources), '-o', str(binary)],
                   check=True)
    subprocess.run([str(binary)], check=True)

if __name__ == '__main__':
    main()
