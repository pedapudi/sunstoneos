#!/usr/bin/env python3
"""Check serial receive-ring counter wrap, the capacities an open accepts."""
import argparse
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    compiler = shutil.which('clang-21') or shutil.which('clang')
    exe = args.output / 'serial-ring-wrap'
    subprocess.run([compiler, '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-g',
                    '-ffunction-sections', '-Wl,--gc-sections', '-Iinclude', 'checks/serial-ring-wrap.c',
                    '-o', str(exe)], cwd=ROOT, check=True)
    done = subprocess.run([str(exe)], check=True, text=True, capture_output=True)
    (args.output / 'check.log').write_text(done.stdout)
    print((args.output / 'check.log').read_text(), end='')


if __name__ == '__main__':
    main()
