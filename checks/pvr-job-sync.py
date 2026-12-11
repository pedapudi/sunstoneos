#!/usr/bin/env python3
"""Check Mesa binary and timeline synchronization through the native memory ledger and MIPS heap."""
import argparse
from pathlib import Path
import subprocess

GATE_RUNS = [['--output', '{output}']]
ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    binary = args.output.resolve() / 'pvr-job-sync'
    sources = ['checks/pvr-job-sync.c', 'drivers/gpu/pvr_job_sync.c', 'drivers/gpu/pvr_vk_sync.c', 'drivers/gpu/pvr_fw_heap.c',
               'kernel/umem/umem.c']
    subprocess.run(['clang-21', '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-Iinclude', *sources, '-o', str(binary)], cwd=ROOT, check=True)
    subprocess.run([str(binary)], check=True)


if __name__ == '__main__':
    main()
