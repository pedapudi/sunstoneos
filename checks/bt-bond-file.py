#!/usr/bin/env python3
"""Check both bond types on the SDK's FAT32 API across process restart."""

import argparse
from pathlib import Path
import subprocess

import harness

ROOT = Path(__file__).resolve().parents[1]
SOURCES = ['checks/bt-bond-file.c', 'drivers/bluetooth/sunstone_ble_bonds.c',
           'drivers/bluetooth/bt_le_security.c',
           'drivers/storage/fat32_rw.c', 'drivers/storage/sunstone_fs.c']
CHECK_INPUTS = SOURCES + ['include/sunstone_ble.h', 'include/sunstone_bonds.h',
                         'drivers/bluetooth/bt_bond_record.h', 'include/bt_le_security.h',
                         'include/bt_le.h', 'include/bt_smp.h', 'include/sunstone_fs.h',
                         'include/fat32_rw.h', 'include/fat32_dir.h']
GATE_RUNS = [['--output', '{output}']]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    out = parser.parse_args().output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    binary = out / 'bt-bond-file'
    subprocess.run([str(harness.CLANG), '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                    *harness.SANITIZE, '-ffunction-sections', '-fdata-sections',
                    '-I', str(ROOT / 'include'), *(str(ROOT / name) for name in SOURCES),
                    '-Wl,--gc-sections', '-o', str(binary)], check=True)
    disk = out / 'volume.img'
    subprocess.run(['/usr/sbin/mkfs.fat', '-F', '32', '-s', '1', '-C', str(disk), '65536'],
                   check=True, capture_output=True)
    for phase in ('save', 'restore'):
        subprocess.run([str(binary), phase, str(disk)], check=True, env=harness.environment())
    subprocess.run(['/usr/sbin/fsck.fat', '-n', str(disk)], check=True, capture_output=True)


if __name__ == '__main__':
    main()
