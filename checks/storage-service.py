#!/usr/bin/env python3
"""The storage service on a FAT32 disk image: the startup mount of the boot's volume (the card, writable when its SD0
owner bound the card's fence and read-only otherwise, or the bench volume in memory), the Wi-Fi networks pass, file
request cancellation, serialized clients, SSH identity, write enforcement and shutdown after a failed flush."""
import argparse
from pathlib import Path
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
import host_rtos
from ssh import CARD_BASE, card_image

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['checks/storage-service.c', 'checks/ssh.py', 'checks/host_rtos.py', 'checks/host',
                'apps/os/quiesce.c', 'apps/os/quiesce.h', 'apps/os/storage.c', 'apps/os/storage.h', 'apps/os/device-boot.h', 'apps/os/owner-memory.h', 'apps/os/board-name.c', 'include/sunstone_board_name.h',
                'include/sunstone_file_request.h', 'apps/os/volume.c', 'apps/os/volume.h', 'network/ssh/ssh_identity.h',
                'network/ssh/ssh_identity.c', 'network/ssh/ssh_auth.c', 'network/ssh/ssh_crypto.c',
                'network/ssh/ssh.h', 'network/ssh/ssh_internal.h', 'drivers/storage/fat32_rw.c', 'drivers/storage/sunstone_fs.c',
                'apps/os/sd-file-region.h', 'apps/os/wifi-card.h', 'apps/os/os-boot.h',
                'include/sunstone_storage.h']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True, type=Path)
    out = parser.parse_args().output.resolve()
    crypto = host_rtos.CACHE / 'sources/monocypher-4.0.2/src'
    test = host_rtos.build(out, ['checks/storage-service.c', 'apps/os/storage.c', 'apps/os/quiesce.c', 'apps/os/board-name.c',
                                 'apps/os/volume.c',
                                 'network/ssh/ssh_identity.c', 'network/ssh/ssh_auth.c', 'network/ssh/ssh_crypto.c',
                                 crypto / 'monocypher.c', crypto / 'optional/monocypher-ed25519.c',
                                 'drivers/storage/fat32_rw.c', 'drivers/storage/sunstone_fs.c'], 'storage-service',
                           includes=[ROOT / 'network/ssh', ROOT / 'apps/os', ROOT / 'platform/a733-smp-cached', crypto, crypto / 'optional'],
                           flags=['-include', str(ROOT / 'include/a733_smp_placement.h'), '-ffunction-sections',
                                  '-fdata-sections', '-fsanitize-address-globals-dead-stripping'],
                           link=['-Wl,--gc-sections'])
    image = out / 'card.img'
    card_image(image)
    with tempfile.TemporaryDirectory(dir=out) as directory:
        key = Path(directory) / 'host'
        subprocess.run(['ssh-keygen', '-q', '-t', 'ed25519', '-N', '', '-C', 'queue fixture', '-f', str(key)], check=True)
        for mode in ['rw', 'ro', 'reported', 'forced', 'queued', 'unmount']:
            subprocess.run([test, image, mode, key, key.with_suffix('.pub')], check=True)
        # The bench volume starts from a fresh image; the run writes only its copy in memory.
        bench = out / 'bench-card.img'
        card_image(bench)
        # Give the RAM volume an unknown FSInfo free count.
        with bench.open('r+b') as disk:
            disk.seek((CARD_BASE + 1) * 512 + 488)
            disk.write(b'\xff' * 4)
        before = bench.read_bytes()
        subprocess.run([test, bench, 'bench', key, key.with_suffix('.pub')], check=True)
        assert bench.read_bytes() == before
        print('PASS startup mount of the card with and without its fence and of the bench volume in memory, file worker, '
              'application files and retirement')
        for phases in [('prepare', 'create', 'reuse', 'next-boot'), ('damage', 'invalid')]:
            image = out / f'{phases[0]}-card.img'
            card_image(image)
            for phase in phases:
                subprocess.run([test, image, phase, key, key.with_suffix('.pub')], check=True)
        print('PASS Wi-Fi networks pass, first-boot identity, read-only reuse and malformed-key refusal')


if __name__ == '__main__':
    main()
