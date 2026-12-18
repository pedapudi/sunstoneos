#!/usr/bin/env python3
"""Check the Crypto Engine owner (apps/os/ce.c) and descriptor builders (drivers/crypto/a733_ce.c)."""
import argparse
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]
CHECK_INPUTS = [
    'apps/os/ce.c', 'apps/os/device-owner.h',
    'drivers/crypto/a733_ce.c', 'include/a733_ce.h',
    'include/sunstone_ce.h', 'checks/ce-app-service.c',
]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    compiler = shutil.which('clang-21') or shutil.which('clang')
    exe = args.output.resolve() / 'ce-app-service'
    subprocess.run([
        compiler, '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-g',
        '-Iinclude', '-Iapps/os', '-Ichecks/usb-diagnostic-protocol/include',
        'checks/ce-app-service.c', 'drivers/crypto/a733_ce.c', '-o', str(exe),
    ], cwd=ROOT, check=True)
    done = subprocess.run([str(exe)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    (args.output / 'check.log').write_text(done.stdout)
    print(done.stdout, end='')
    done.check_returncode()


if __name__ == '__main__':
    main()
