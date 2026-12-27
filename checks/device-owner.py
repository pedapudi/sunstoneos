#!/usr/bin/env python3
"""Check how a device owner (apps/os/device-owner.c) ends at a stop of the OS.

A call that is running ends with its own result, the device then closes once, and later calls return -1. A service that
no application has opened ends without touching its device. A close that fails is the owner's fault in the stop. A supply
reading that the PMIC answers late leaves no request behind. An owner with work of its own (os_owner_next_until) is woken at its time without a call, and told apart from a stop. A service is started before its owner touches the device and ready only after an open that succeeded; a device fault is recorded once and makes its service refuse opens, except in a stop, where the close's result is the record; a call is certified for the owner's bound past the work ahead of it, and an owner that does not finish by then is waited for with no certificate; an owner that cannot register its deadline serves no call, fails the queued ones and is done at a stop."""
import argparse
from pathlib import Path
import subprocess
from host_rtos import KERNEL

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]
CHECK_INPUTS = ['apps/os/device-owner.c', 'apps/os/device-owner.h', 'apps/os/quiesce.c', 'apps/os/quiesce.h',
                'apps/os/os-services.h', 'apps/os/display-power.c', 'apps/os/display-power.h',
                'include/a733_pmic.h', 'include/a733_power_domains.h', 'checks/device-owner.c', 'checks/device-owner-rail.c']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    source = (ROOT / 'apps/os/device-owner.c').read_text()
    begin, end = source.index('struct os_owner_call {'), source.index('uint32_t os_owner_rd(uintptr_t a)')
    (args.output / 'calls.inc').write_text(source[begin:end])
    exe = args.output.resolve() / 'device-owner'
    subprocess.run(['clang-21', '-std=c11', '-Wall', '-Wextra', '-Werror', '-g', '-O1',
                    f'-I{args.output.resolve()}', '-Iinclude', '-Iapps/os', '-Ichecks/usb-diagnostic-protocol/include',
                    'checks/device-owner.c', 'apps/os/quiesce.c', '-o', str(exe)], cwd=ROOT, check=True)
    rail = args.output.resolve() / 'device-owner-rail'
    subprocess.run(['clang-21', '-std=c11', '-Wall', '-Wextra', '-Werror', '-g', '-O1',
                    '-DSUNSTONE_A733_OS=1', '-DSUNSTONE_BOARD_APPLICATION=1', '-Ichecks/host/mmio', '-Ichecks/host',
                    '-I' + str(KERNEL / 'include'), '-Iinclude', '-Iapps/os', '-Iapps/os/config', '-Iplatform/a733-smp-cached',
                    '-Idrivers/usb', '-Inetwork/include', '-Iplatform/qemu-smp', '-ffunction-sections', '-fdata-sections',
                    'checks/device-owner-rail.c', 'apps/os/device-owner.c', 'apps/os/display-power.c',
                    '-Wl,--gc-sections', '-o', str(rail)], cwd=ROOT, check=True)
    subprocess.run([str(rail)], check=True)
    for case in ('open', 'unused', 'fault', 'timed', 'readiness', 'begin', 'stop-fault', 'deadline'):
        subprocess.run([str(exe), case], check=True)
    print('PASS device-owner: a stop closes an open device once, after the call that is running; a late supply reading is returned')


if __name__ == '__main__':
    main()
