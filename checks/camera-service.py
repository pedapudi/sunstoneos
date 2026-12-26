#!/usr/bin/env python3
"""Check the CSI camera service (apps/os/camera.c) with the OV5640 and OV5647 drivers against a model of the camera path."""
import argparse
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]
CHECK_INPUTS = ['apps/os/device-boot.h', 'apps/os/camera.c', 'apps/os/device-owner.h', 'checks/inline-owner.h', 'checks/register_latency.h', 'include/sunstone_csi_camera.h', 'include/sunstone_camera.h',
                'drivers/camera/ov5640.c', 'drivers/camera/ov5640_tables.h', 'include/ov5640.h',
                'drivers/camera/ov5647.c', 'include/ov5647.h', 'apps/camera-capture/main.c',
                'include/sunstone_app.h', 'include/sunstone_storage.h',
                'include/a733_camera_common.h', 'drivers/board/orangepi_zero3w.c']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    compiler = shutil.which('clang-21') or shutil.which('clang')
    exe = args.output.resolve() / 'camera-service'
    subprocess.run([compiler, '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-g',
                    '-ffunction-sections', '-Wl,--gc-sections',
                    '-Iinclude', '-Ichecks/usb-diagnostic-protocol/include', 'checks/camera-service.c',
                    'drivers/camera/ov5640.c', 'drivers/camera/ov5647.c', 'drivers/board/orangepi_zero3w.c', '-o', str(exe)],
                   cwd=ROOT, check=True)
    with (args.output / 'check.log').open('w') as log:
        for case in ([], ['reservation'], ['partial-start'], ['last-write'], ['vipp'], ['ready'], ['translation'], ['scan']):
            done = subprocess.run([str(exe), *case], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            log.write(done.stdout)
            print(done.stdout, end='')
            done.check_returncode()


if __name__ == '__main__':
    main()
