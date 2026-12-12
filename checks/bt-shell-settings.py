#!/usr/bin/env python3
"""Check the shell's Bluetooth parsing, saved bond and terminal output."""

import argparse
from pathlib import Path
import subprocess

import host_rtos

SOURCES = [
    'checks/bt-shell-settings.c',
    'apps/ssh-shell/bluetooth-settings.c',
    'drivers/bluetooth/sunstone_ble_bonds.c',
]
CHECK_INPUTS = SOURCES + [
    'apps/ssh-shell/bluetooth-settings.h',
    'apps/os/ssh-files.h',
    'network/ssh/ssh_file_request.h',
    'include/sunstone_ble.h',
    'include/sunstone_bonds.h',
]
GATE_RUNS = [['--output', '{output}']]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    out = parser.parse_args().output.resolve()
    root = host_rtos.ROOT
    test = host_rtos.build(out, SOURCES, 'bt-shell-settings',
                           defines=['SUNSTONE_COUNTER_MODEL'],
                           includes=[root / 'apps/ssh-shell', root / 'apps/os', root / 'network/ssh'],
                           flags=['-ffunction-sections', '-fdata-sections', '-fsanitize-address-globals-dead-stripping'],
                           shim=False, link=['-Wl,--gc-sections'])
    subprocess.run([test], check=True, env=host_rtos.environment())
    print('Bluetooth shell parsing, bond replacement, restore and private output passed.')


if __name__ == '__main__':
    main()
