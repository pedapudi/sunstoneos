#!/usr/bin/env python3
"""Check header I/O admission and capture limits with the real service."""
import argparse
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]
CHECK_INPUTS = ['apps/os/hio.c', 'apps/os/application.h', 'include/sunstone_gpio.h',
                'apps/os/device-owner.h', 'checks/inline-owner.h', 'include/os_space.h',
                'sdk/mpu6050/mpu6050.h']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    compiler = shutil.which('clang-21') or shutil.which('clang')
    exe = args.output.resolve() / 'hio-service'
    subprocess.run([compiler, '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-g',
                    '-ffunction-sections', '-Wl,--gc-sections', '-Iinclude', '-Ichecks/usb-diagnostic-protocol/include',
                    'checks/hio-service.c',
                    'drivers/pinctrl/a733_pin_tables.c', '-o', str(exe)], cwd=ROOT, check=True)
    done = subprocess.run([str(exe)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    (args.output / 'check.log').write_text(done.stdout)
    print(done.stdout, end='')
    done.check_returncode()


if __name__ == '__main__':
    main()
