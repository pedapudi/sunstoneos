#!/usr/bin/env python3
"""Check the DI301 deinterlacer service (apps/os/deinterlace.c) against a model of the engine, its clocks and the IOMMU."""
import argparse
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]
CHECK_INPUTS = ['apps/os/device-boot.h', 'apps/os/deinterlace.c', 'apps/os/device-owner.h', 'apps/os/large-dma.h', 'apps/os/de-sys.c',
                'checks/usb-diagnostic-protocol/include/semphr.h', 'include/sunstone_deinterlace.h']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    compiler = shutil.which('clang-21') or shutil.which('clang')
    exe = args.output.resolve() / 'deinterlace-service'
    subprocess.run([compiler, '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-g',
                    '-Iinclude', '-Ichecks/usb-diagnostic-protocol/include', 'checks/deinterlace-service.c', '-o', str(exe)],
                   cwd=ROOT, check=True)
    done = subprocess.run([str(exe)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    (args.output / 'check.log').write_text(done.stdout)
    print(done.stdout, end='')
    done.check_returncode()


if __name__ == '__main__':
    main()
