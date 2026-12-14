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
    binary = host_rtos.build(
        args.output, ['checks/obs-devices.c', 'apps/os/obs-devices.c', 'runtime/obs.c',
                      'drivers/usb/host/serial.c'], 'obs-devices',
        defines=['SUNSTONE_COUNTER_MODEL=1', 'SUNSTONE_SYSINFO=1'], includes=[ROOT/'apps/os', ROOT/'apps/os/config',
        ROOT/'platform/a733-smp-cached', ROOT/'drivers/usb', ROOT/'network/include'], flags=['-pthread'], shim=False)
    host_rtos.run(binary).check_returncode()


if __name__ == '__main__':
    main()
