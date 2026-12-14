#!/usr/bin/env python3
"""Race the DE_SYS users' gets and puts (apps/os/de-sys.c) in host threads under ThreadSanitizer."""
import argparse
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]
CHECK_INPUTS = ['apps/os/de-sys.c', 'apps/os/device-owner.h', 'checks/usb-diagnostic-protocol/include/semphr.h']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    compiler = shutil.which('clang-21') or shutil.which('clang')
    exe = args.output.resolve() / 'de-sys-users'
    subprocess.run([compiler, '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=thread', '-g', '-O1',
                    '-Iinclude', '-Ichecks/usb-diagnostic-protocol/include', 'checks/de-sys-users.c', '-o', str(exe),
                    '-lpthread'], cwd=ROOT, check=True)
    done = subprocess.run([str(exe)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                          env={'TSAN_OPTIONS': 'halt_on_error=1'})
    (args.output / 'check.log').write_text(done.stdout)
    print(done.stdout, end='')
    done.check_returncode()


if __name__ == '__main__':
    main()
