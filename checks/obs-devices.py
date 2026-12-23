#!/usr/bin/env python3
"""Read owner samples and attachment generations through the system registry."""
import argparse
from pathlib import Path
import host_rtos

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    # The host flags silence missing-field-initializers; the OS image build reports it, so the registry's field tables are held to it here.
    binary = host_rtos.build(
        args.output, ['checks/obs-devices.c', 'apps/os/obs-devices.c', 'runtime/obs.c',
                      'drivers/thermal/a733_thermal.c', 'apps/os/obs-view.c', 'drivers/usb/host/serial.c'], 'obs-devices',
        defines=['SUNSTONE_COUNTER_MODEL=1', 'SUNSTONE_SYSINFO=1', 'SUNSTONE_A733_OS_VIDEO_DECODE=1', 'SUNSTONE_OMIT_GPU=1'],
        includes=[ROOT/'apps/os', ROOT/'apps/os/config',
        ROOT/'platform/a733-smp-cached', ROOT/'drivers/usb', ROOT/'network/include'], flags=['-pthread', '-Wmissing-field-initializers'], shim=False)
    host_rtos.run(binary).check_returncode()


if __name__ == '__main__':
    main()
