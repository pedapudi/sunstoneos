#!/usr/bin/env python3
"""The storage service on a FAT32 disk image: the startup mount under the session's bounds, the Wi-Fi networks pass,
file request cancellation, serialized clients, the SSH identity on the worker, write enforcement and the retirement at
the application's finish."""
import argparse
from pathlib import Path
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
import host_rtos
from ssh import card_image

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['checks/storage-service.c', 'checks/ssh.py', 'checks/host_rtos.py', 'checks/host',
                'apps/os/storage.c', 'apps/os/storage.h', 'apps/os/board-name.c', 'include/sunstone_board_name.h',
                'network/ssh/ssh_file_request.h', 'network/ssh/ssh_files.c', 'network/ssh/ssh_files.h',
                'network/ssh/ssh_identity.c', 'network/ssh/ssh_auth.c', 'network/ssh/ssh_crypto.c',
                'network/ssh/ssh_internal.h', 'drivers/storage/fat32_rw.c', 'drivers/storage/sunstone_fs.c',
                'drivers/storage/storage_digest.c', 'apps/os/sd-file-region.h', 'apps/os/wifi-card.h',
                'include/sunstone_storage.h']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True, type=Path)
    out = parser.parse_args().output.resolve()
    crypto = host_rtos.CACHE / 'sources/monocypher-4.0.2/src'
    test = host_rtos.build(out, ['checks/storage-service.c', 'apps/os/storage.c', 'apps/os/board-name.c',
                                 'network/ssh/ssh_files.c',
                                 'network/ssh/ssh_identity.c', 'network/ssh/ssh_auth.c', 'network/ssh/ssh_crypto.c',
                                 crypto / 'monocypher.c', crypto / 'optional/monocypher-ed25519.c',
                                 'drivers/storage/fat32_rw.c', 'drivers/storage/sunstone_fs.c',
                                 'drivers/storage/storage_digest.c'], 'storage-service',
                           defines=['SUNSTONE_A733_OS_RADIO_SCAN=1'],
                           includes=[ROOT / 'network/ssh', ROOT / 'apps/os', crypto, crypto / 'optional'],
                           flags=['-include', str(ROOT / 'include/a733_smp_placement.h'), '-ffunction-sections',
                                  '-fdata-sections', '-fsanitize-address-globals-dead-stripping'],
                           link=['-Wl,--gc-sections'])
    image = out / 'card.img'
    card_image(image)
    with tempfile.TemporaryDirectory(dir=out) as directory:
        key = Path(directory) / 'host'
        subprocess.run(['ssh-keygen', '-q', '-t', 'ed25519', '-N', '', '-C', 'queue fixture', '-f', str(key)], check=True)
        for mode in ['rw', 'ro', 'unbound', 'nogrant']:
            subprocess.run([test, image, mode, key, key.with_suffix('.pub')], check=True)
        print('PASS startup mount under the session bounds, read-only without the session\'s card-write grant, file worker, application files and retirement')
        for phases in [('prepare', 'create', 'reuse', 'session'), ('damage', 'invalid')]:
            image = out / f'{phases[0]}-card.img'
            card_image(image)
            for phase in phases:
                subprocess.run([test, image, phase, key, key.with_suffix('.pub')], check=True)
        print('PASS Wi-Fi networks pass, first-boot identity, read-only reuse and malformed-key refusal')


if __name__ == '__main__':
    main()
