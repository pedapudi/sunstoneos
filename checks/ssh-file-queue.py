#!/usr/bin/env python3
"""Exercise file request cancellation, serialized clients and grant enforcement on a FAT32 disk image."""
import argparse
from pathlib import Path
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
import host_rtos
from ssh import card_image

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['checks/ssh-file-queue.c', 'checks/ssh.py', 'checks/host_rtos.py', 'checks/host',
                'apps/os/ssh-files.c', 'apps/os/board-name.c', 'include/sunstone_board_name.h', 'apps/os/ssh-files.h', 'network/ssh/ssh_file_request.h',
                'network/ssh/ssh_files.c', 'network/ssh/ssh_files.h', 'network/ssh/ssh_identity.c',
                'network/ssh/ssh_auth.c', 'network/ssh/ssh_crypto.c', 'network/ssh/ssh_internal.h', 'drivers/storage/fat32_rw.c',
                'drivers/storage/sunstone_fs.c', 'apps/os/sd-file-region.h', 'include/sunstone_storage.h']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True, type=Path)
    out = parser.parse_args().output.resolve()
    crypto = host_rtos.CACHE / 'sources/monocypher-4.0.2/src'
    test = host_rtos.build(out, ['checks/ssh-file-queue.c', 'apps/os/ssh-files.c', 'apps/os/board-name.c',
                                 'network/ssh/ssh_files.c',
                                 'network/ssh/ssh_identity.c', 'network/ssh/ssh_auth.c', 'network/ssh/ssh_crypto.c',
                                 crypto / 'monocypher.c', crypto / 'optional/monocypher-ed25519.c',
                                 'drivers/storage/fat32_rw.c', 'drivers/storage/sunstone_fs.c'], 'file-queue',
                           includes=[ROOT / 'network/ssh', ROOT / 'apps/os', crypto, crypto / 'optional'],
                           flags=['-include', str(ROOT / 'include/a733_smp_placement.h'), '-ffunction-sections',
                                  '-fdata-sections', '-fsanitize-address-globals-dead-stripping'],
                           link=['-Wl,--gc-sections'])
    image = out / 'card.img'
    card_image(image)
    with tempfile.TemporaryDirectory(dir=out) as directory:
        key = Path(directory) / 'host'
        subprocess.run(['ssh-keygen', '-q', '-t', 'ed25519', '-N', '', '-C', 'queue fixture', '-f', str(key)], check=True)
        for mode in ['rw', 'ro']:
            subprocess.run([test, image, mode, key, key.with_suffix('.pub')], check=True)
            print(f'PASS {mode} file worker, card identity and descriptor retirement')
        for phases in [('prepare', 'create', 'reuse', 'session'), ('damage', 'invalid')]:
            image = out / f'{phases[0]}-card.img'
            card_image(image)
            for phase in phases:
                subprocess.run([test, image, phase, key, key.with_suffix('.pub')], check=True)
        print('PASS first-boot identity, read-only reuse and malformed-key refusal')


if __name__ == '__main__':
    main()
