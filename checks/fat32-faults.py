#!/usr/bin/env python3
"""Check the FAT32 writer after a failed write or a power cut (checks/fat32-faults.c names the cases)."""
import argparse
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]
CHECK_INPUTS = ['drivers/storage/fat32_rw.c', 'include/fat32_rw.h', 'checks/fat32-faults.c']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    exe = args.output.resolve() / 'fat32-faults'
    subprocess.run(['clang-21', '-std=c11', '-Wall', '-Wextra', '-Werror', '-O1', '-g', '-fsanitize=address,undefined',
                    '-Iinclude', 'checks/fat32-faults.c', 'drivers/storage/fat32_rw.c', '-o', str(exe)], cwd=ROOT, check=True)
    subprocess.run([str(exe)], check=True)


if __name__ == '__main__':
    main()
