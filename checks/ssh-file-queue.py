#!/usr/bin/env python3
"""Exercise file request cancellation, serialized clients and grant enforcement on a FAT32 disk image."""
import argparse
from pathlib import Path
import subprocess
import sys

sys.dont_write_bytecode = True
import host_rtos
from ssh import card_image

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['checks/ssh-file-queue.c', 'checks/ssh.py', 'checks/host_rtos.py', 'checks/host',
                'apps/os/ssh-files.c', 'apps/os/ssh-files.h', 'network/ssh/ssh_file_request.h',
                'network/ssh/ssh_files.c', 'network/ssh/ssh_files.h', 'drivers/storage/fat32_rw.c',
                'drivers/storage/sunstone_fs.c', 'apps/os/sd-file-region.h', 'include/sunstone_storage.h']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True, type=Path)
    out = parser.parse_args().output.resolve()
    test = host_rtos.build(out, ['checks/ssh-file-queue.c', 'apps/os/ssh-files.c', 'network/ssh/ssh_files.c',
                                 'drivers/storage/fat32_rw.c', 'drivers/storage/sunstone_fs.c'], 'file-queue',
                           includes=[ROOT / 'network/ssh', ROOT / 'apps/os'],
                           flags=['-include', str(ROOT / 'include/a733_smp_placement.h')])
    image = out / 'card.img'
    card_image(image)
    for mode in ['rw', 'ro']:
        subprocess.run([test, image, mode], check=True)
        print(f'PASS {mode} file worker and descriptor retirement')


if __name__ == '__main__':
    main()
