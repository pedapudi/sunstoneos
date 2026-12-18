#!/usr/bin/env python3
"""Check both bond types on the SDK's FAT32 API across process restart, and bluetooth-check's bond store (bond_store.c)
over the storage service's file calls as checks/storage-file-calls.h models them."""

import argparse
from pathlib import Path
import struct
import subprocess

import harness

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = [
    'checks/bt-bond-file.c',
    'drivers/bluetooth/sunstone_ble_bonds.c',
    'drivers/bluetooth/bt_le_security.c',
    'drivers/storage/fat32_rw.c',
    'drivers/storage/sunstone_fs.c',
    'apps/bluetooth-check/bond_store.c',
    'checks/storage-file-calls.h',
    'include/sunstone_ble.h',
    'include/sunstone_bonds.h',
    'drivers/bluetooth/bt_bond_record.h',
    'include/bt_le_security.h',
    'include/bt_le.h',
    'include/bt_smp.h',
    'drivers/bluetooth/bt_smp_crypto.h',
    'include/sunstone_fs.h',
    'include/fat32_rw.h',
    'include/fat32_dir.h',
    'include/sunstone_storage.h',
    'include/sunstone_app.h',
    'apps/bluetooth-check/bond_store.h',
]
SOURCES = [name for name in CHECK_INPUTS if name.endswith('.c')]
GATE_RUNS = [['--output', '{output}']]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    out = parser.parse_args().output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    binary = out / 'bt-bond-file'
    subprocess.run([str(harness.CLANG), '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                    *harness.SANITIZE, '-ffunction-sections', '-fdata-sections',
                    '-I', str(ROOT / 'include'), '-I', str(ROOT / 'apps/bluetooth-check'),
                    *(str(ROOT / name) for name in SOURCES), '-Wl,--gc-sections', '-o', str(binary)], check=True)

    first, sectors = 2048, 73728
    disk = out / 'card.img'
    mbr = bytearray(512)
    mbr[446 + 4] = 0x0c
    struct.pack_into('<II', mbr, 446 + 8, first, sectors)
    mbr[510:512] = b'\x55\xaa'
    with disk.open('xb') as card:
        card.write(mbr)
        card.seek((first + sectors) * 512 - 1)
        card.write(b'\0')
    subprocess.run(['/usr/sbin/mkfs.fat', '-F', '32', '-s', '1', '--offset', str(first),
                    str(disk), str(sectors // 2)], check=True, capture_output=True)
    for phase in ('save', 'restore'):
        subprocess.run([str(binary), phase, str(disk)], check=True, env=harness.environment())
    partition = out / 'partition.img'
    subprocess.run(['dd', f'if={disk}', f'of={partition}', 'bs=512', f'skip={first}',
                    f'count={sectors}', 'conv=sparse', 'status=none'], check=True)
    subprocess.run(['/usr/sbin/fsck.fat', '-n', str(partition)], check=True, capture_output=True)


if __name__ == '__main__':
    main()
