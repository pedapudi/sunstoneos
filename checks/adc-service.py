#!/usr/bin/env python3
"""Check the GPADC service (apps/os/adc.c) and its shared GPADC0_24M clock with thermal."""
import argparse
from pathlib import Path
import shutil
import subprocess

import host_rtos
from harness import environment

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]
CHECK_INPUTS = [
    'apps/os/adc.c', 'apps/os/thermal.c', 'apps/os/device-owner.h', 'checks/inline-owner.h',
    'drivers/thermal/a733_thermal.c', 'drivers/clock/a733_clock_leases.c',
    'include/a733_clock_reference.h', 'include/a733_thermal.h', 'include/sunstone_adc.h',
    'checks/adc-service.c', 'checks/thermal-adc-clock.c',
]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    compiler = shutil.which('clang-21') or shutil.which('clang')
    exe = args.output.resolve() / 'adc-service'
    subprocess.run([compiler, '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-g',
                    '-Iinclude', '-Ichecks/usb-diagnostic-protocol/include', 'checks/adc-service.c', '-o', str(exe)],
                   cwd=ROOT, check=True)
    done = subprocess.run([str(exe)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    (args.output / 'check.log').write_text(done.stdout)
    print(done.stdout, end='')
    done.check_returncode()

    # Integrated thermal + ADC clock-sharing test on the real FreeRTOS kernel and clock lease registry.
    adc_unit = args.output.resolve() / 'adc_unit.c'
    adc_unit.write_text(
        f'#include "{(ROOT / "apps/os/adc.c").resolve()}"\n'
        'int test_adc_call(unsigned op, void *arg) { return dispatch(op, arg); }\n'
    )
    defines = ['SUNSTONE_A733_FAULT_PAGE=1', 'SUNSTONE_A733_OS=1', 'SUNSTONE_BOARD_APPLICATION=1',
               'SUNSTONE_BOARD_USB2_DUAL=1']
    includes = [ROOT / 'apps/os', ROOT / 'apps/os/config', ROOT / 'platform/a733-smp-cached',
                ROOT / 'drivers/usb', ROOT / 'network/include']
    shared_exe = host_rtos.build(
        args.output / 'thermal-adc-clock',
        ['checks/thermal-adc-clock.c', str(adc_unit), 'drivers/thermal/a733_thermal.c',
         'drivers/clock/a733_clock_leases.c', 'apps/os/quiesce.c'],
        'thermal-adc-clock', defines=defines, includes=includes,
        flags=['-Wno-error', '-w', '-ffunction-sections', '-fdata-sections'],
        link=['-Wl,--gc-sections'],
    )
    shared = subprocess.run([str(shared_exe)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True, env=environment(), timeout=20)
    (args.output / 'thermal-adc-clock.log').write_text(shared.stdout)
    print(shared.stdout, end='')
    shared.check_returncode()


if __name__ == '__main__':
    main()
