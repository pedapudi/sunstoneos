#!/usr/bin/env python3
"""Check that the bench volume the runner builds in memory (tools/fat32_image.py) mounts with the OS's FAT32 code.

For disks of the smallest size, 64 MiB, 512 MiB and 3 GiB (which select 512-byte, 512-byte, 4 KiB and 32 KiB
clusters), with long and short names, nested directories, an empty file, a multi-cluster file and a reserved file
whose bytes are written into the disk afterwards (as the runner writes the Wi-Fi credential): fsck.fat -n reports the
partition clean; the OS's writer (drivers/storage/fat32_rw.c) probes and mounts the disk as apps/os/storage.c mounts
the card, and the read-only reader (drivers/storage/fat32_ro.c) mounts the partition; every file reads back whole; a
70,000-byte file created under /output survives an unmount and a second mount, and fsck.fat is still clean after it.
Only the bytes up to the last used cluster are written (the rest of the disk is zero here, arbitrary DRAM on the
board), which is how the runner uploads the volume.
Usage: fat32-image.py --output DIR
"""
import argparse
import hashlib
from pathlib import Path
import subprocess
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
import harness
from fat_fixture import fsck_partition
import fat32_image

ROOT = Path(__file__).resolve().parents[1]


def run(command, **kwargs):
    r = subprocess.run([str(c) for c in command], capture_output=True, text=True, **kwargs)
    if r.returncode:
        raise SystemExit('FAIL %s\n%s%s' % (' '.join(map(str, command)), r.stdout, r.stderr))
    return r.stdout


def fsck(disk, size):
    first = fat32_image.PARTITION_START
    r = fsck_partition(disk, first, size // fat32_image.SECTOR - first)
    # A clean volume prints the version and the summary line and nothing else; any finding adds lines.
    assert r.returncode == 0 and len(r.stdout.strip().splitlines()) == 2 and not r.stderr, r.stdout + r.stderr


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--output', type=Path, required=True)
    a = ap.parse_args()
    out = a.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    work = harness.ram_directory('fat32-image-')
    binary = work / 'fat32-image'
    run([harness.CLANG, '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', *harness.SANITIZE,
         '-I', ROOT / 'include', ROOT / 'checks/fat32-image.c', ROOT / 'drivers/storage/fat32_rw.c',
         ROOT / 'drivers/storage/fat32_ro.c', '-o', binary])
    secret = bytes((7 * i + 3) & 0xff for i in range(260))
    files = [('/input/hello.txt', b'SunstoneOS board control\n'),
             ('/input/MODEL.NB', bytes(range(256)) * 700),
             ('/input/a name with spaces and a long tail.tensor.bin', b'\x01' * 4097),
             ('/input/empty', b''),
             ('/input/ABCDEFGHI.BIN', b'long name'),
             ('/input/ABCDEF~1.BIN', b'real short name'),
             ('/input/abcdef~2.bin', b'lowercase short name'),
             ('/sunstone/firmware/radio-profile.bin', b'\x5a' * 1872),
             ('/sunstone/firmware/fmacfw_8800d80_u02.bin', b'\xa5' * 332536),
             ('/sunstone/wifi/bench-net', len(secret))]
    for paths in (['/a' * 257], ['/Input', '/input']):
        try:
            fat32_image.build(fat32_image.minimum_size(), [], paths)
        except ValueError as error:
            assert 'depth' in str(error) or 'case' in str(error), error
        else:
            raise AssertionError(paths)
    results = []
    for size in (fat32_image.minimum_size(), 64 << 20, 512 << 20, 3 << 30):
        # Mount the deepest recoverable tree once, including a file at its leaf.
        inputs = files + ([('/a' * 256 + '/end', b'leaf')] if not results else [])
        volume = fat32_image.build(size, inputs, ['/output'])
        g = volume.geometry
        assert g['clusters'] >= fat32_image.FLOOR and g['fat_sectors'] * 128 >= g['clusters'] + 2
        assert g['data_offset'] % g['cluster_bytes'] == 0, g
        disk = work / 'disk.img'
        image = bytearray(volume.image)
        offset, count = volume.files['/sunstone/wifi/bench-net']
        assert count == len(secret) and not any(image[offset:offset + count])
        image[offset:offset + count] = secret
        with disk.open('wb') as stream:
            stream.write(image)
            stream.truncate(volume.size)
        fsck(disk, volume.size)
        reads = work / 'reads'
        reads.mkdir(exist_ok=True)
        log = run([binary, disk, reads, *[p for p, _ in inputs]], env=harness.environment())
        assert 'read-only mount 0' in log, log
        for i, (path, content) in enumerate(inputs):
            expected = secret if type(content) is int else content
            assert (reads / f'{i}.bin').read_bytes() == expected, path
        log += run([binary, disk, reads], env=harness.environment())
        written = (reads / 'result.bin').read_bytes()
        assert len(written) == 70000 and written == bytes((i * 131 + (i >> 9)) & 0xff for i in range(70000)), log
        fsck(disk, volume.size)
        results.append({'size': size, 'geometry': g, 'upload_bytes': len(volume.image),
                        'image_sha256': hashlib.sha256(volume.image).hexdigest()})
        print('volume %d MiB: %d-byte clusters, %d clusters, FAT %d KiB, %d bytes to upload' % (
            size >> 20, g['cluster_bytes'], g['clusters'], g['fat_sectors'] // 2, len(volume.image)))
    harness.save(out / 'result.json', {'physical_access': False, 'volumes': results})
    print('PASS bench volume: fsck.fat clean, mounted by the OS FAT32 writer and reader, files read and written back')


if __name__ == '__main__':
    main()
