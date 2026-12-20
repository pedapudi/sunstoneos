#!/usr/bin/env python3
"""Host check of apps/sd-boot-write-probe: wire offsets match the compiler and board_probe.py,
the decision logic and header-last write sequence pass under ASan/UBSan, and input.py decodes
both passing and mismatch-rezero reports."""
import argparse
from pathlib import Path
import subprocess
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'apps/sd-boot-write-probe'))
sys.path.insert(0, str(ROOT / 'tools'))
import board_probe
import input as probe_input

CHECK_INPUTS = [
    'apps/sd-boot-write-probe/input.py',
    'apps/sd-boot-write-probe/probe.h',
    'apps/sd-boot-write-probe/write_extent.h',
    'apps/sd-boot-write-probe/write_extent.c',
    'apps/sd-boot-write-probe/main.c',
    'apps/sd-boot-write-probe/probe.cmake',
    'tools/board_probe.py',
]


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--output', type=Path, required=True)
    a = ap.parse_args()
    out = a.output.resolve()
    out.mkdir(parents=True, exist_ok=False)

    # 1. Verify struct sbw_report and struct sbw_input offsets/sizes against input.py and board_probe.py.
    names = list(probe_input.OFFSET)
    source = (
        '#include <stddef.h>\n#include <stdio.h>\n#include "probe.h"\nint main(void){\n' +
        ''.join(f'printf("{n} %zu\\n", offsetof(struct sbw_report, {n}));\n' for n in names) +
        'printf("report %zu\\ninput %zu\\n", sizeof(struct sbw_report), sizeof(struct sbw_input));\n'
        'printf("in_bounds %zu\\nin_extent %zu\\n", offsetof(struct sbw_input, bounds), offsetof(struct sbw_input, extent));\n'
        'return 0;}\n'
    )
    (out / 'offsets.c').write_text(source)
    r = subprocess.run([str(harness.CLANG), '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                        '-I', str(ROOT / 'apps/sd-boot-write-probe'),
                        str(out / 'offsets.c'), '-o', str(out / 'offsets')], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    got = dict(line.split() for line in subprocess.run([str(out / 'offsets')], capture_output=True, text=True, check=True).stdout.splitlines())
    for n in names:
        assert int(got[n]) == probe_input.OFFSET[n], (n, got[n], probe_input.OFFSET[n])
    assert int(got['report']) == probe_input.REPORT_BYTES
    assert int(got['input']) == probe_input.INPUT_BYTES
    assert int(got['in_bounds']) == board_probe.BOOT_AREA_HEADER_BYTES
    assert int(got['in_extent']) == board_probe.BOOT_AREA_HEADER_BYTES + board_probe.BOOT_AREA_BOUNDS_CAPACITY
    assert board_probe.BOOT_AREA_INPUT_MAGIC == probe_input.INPUT_MAGIC

    # 2. Build and run the C decision/write-order fixture under ASan + UBSan.
    binary = out / 'sd-boot-write-probe'
    r = subprocess.run([
        str(harness.CLANG), '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', *harness.SANITIZE,
        '-I', str(ROOT / 'include'),
        '-I', str(ROOT / 'apps/sd-boot-write-probe'),
        str(ROOT / 'checks/sd-boot-write-probe.c'),
        str(ROOT / 'apps/sd-boot-write-probe/write_extent.c'),
        str(ROOT / 'drivers/storage/a733_storage_bounds.c'),
        str(ROOT / 'drivers/storage/storage_digest.c'),
        str(ROOT / 'drivers/storage/fat32_ro.c'),
        '-o', str(binary),
    ], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr

    pass_report = out / 'pass.bin'
    fail_report = out / 'mismatch.bin'
    r = subprocess.run([str(binary), str(pass_report), str(fail_report)],
                       capture_output=True, text=True, env=harness.environment())
    assert r.returncode == 0, r.stdout + r.stderr

    # 3. Decode both emitted reports through apps/sd-boot-write-probe/input.py.
    dec_ok = probe_input.decode(pass_report.read_bytes())
    assert dec_ok['status'] == 0 and dec_ok['status_name'] == 'ok'
    assert dec_ok['extent_first'] == 16 and dec_ok['extent_sectors'] == 8
    assert dec_ok['backup_sectors_read'] == 497 and dec_ok['write_pieces'] == 3
    assert dec_ok['mismatches'] == 0 and dec_ok['first_sector_rezeroed'] == 0
    assert dec_ok['sector0_expected'] is True and dec_ok['fat_mount_status'] == 0
    assert not probe_input.failures(dec_ok, dec_ok['candidate_sha256'])
    assert probe_input.failures(dec_ok, '0' * 64)

    dec_bad = probe_input.decode(fail_report.read_bytes())
    assert dec_bad['status'] == 17 and dec_bad['status_name'] == 'mismatch'
    assert dec_bad['failing_step_name'] == 'verify_all' and dec_bad['last_step_name'] == 'rezero'
    assert dec_bad['mismatches'] == 1 and dec_bad['first_mismatch'] == 7
    assert dec_bad['first_sector_rezeroed'] == 1
    probs = probe_input.failures(dec_bad)
    assert probs and 'first_sector_rezeroed=1' in '; '.join(probs), probs

    # 4. Verify board_probe.prepare(..., boot_area=True) packs both inputs and refuses malformed counts/sizes.
    import struct
    fake_img = out / 'fake.elf'
    fake_img.write_bytes(b'\x7fELF' + bytes(60))
    fake_info = {
        'marker': {
            'input_bytes': probe_input.INPUT_BYTES,
            'input_address': 0x41030000,
            'payload_address': 0x410c0000,
            'payload_bytes': probe_input.REPORT_BYTES,
            'watchdog_mode': 0xb1,
        },
        'uploads': [],
        'watchdog': {'mode': 0xb1},
        'payload_zeroed_by_image': True,
    }
    in0 = out / 'in0.bin'; in0.write_bytes(b'SSBW0003' + bytes(104))
    in1 = out / 'in1.bin'; in1.write_bytes(struct.pack('<IIQ', 10, 0, 16).ljust(512, b'\0') + b'\xaa' * 1024)
    plan = board_probe.prepare(fake_img, fake_info, [in0, in1], out / 'prep-ok', boot_area=True)
    packed = (out / 'prep-ok' / 'input.bin').read_bytes()
    assert len(packed) == probe_input.INPUT_BYTES
    assert struct.unpack_from('<Q4I', packed, 0) == (probe_input.INPUT_MAGIC, 1, 0, len(in0.read_bytes()), len(in1.read_bytes()))
    assert packed[24:24 + len(in0.read_bytes())] == in0.read_bytes()
    assert packed[1024:1024 + len(in1.read_bytes())] == in1.read_bytes()
    assert plan['format'] == 'native-probe'
    big0 = out / 'big0.bin'; big0.write_bytes(bytes(board_probe.BOOT_AREA_BOUNDS_CAPACITY + 1))
    big1 = out / 'big1.bin'; big1.write_bytes(bytes(probe_input.MAX_EXTENT + 1))
    for label, pair, msg in (
        ('one-input', [in0], 'Boot-area probe requires'),
        ('big-bounds', [big0, in1], 'Bounds blob exceeds'),
        ('big-extent', [in0, big1], 'Extent input exceeds'),
    ):
        harness.refused(lambda p=pair, l=label: board_probe.prepare(fake_img, fake_info, p, out / ('prep-' + l), boot_area=True), msg)

    print(r.stdout.strip())
    print(f'sd-boot-write-probe: {len(names)} report offsets match compiler and board_probe.py; pass and mismatch-rezero reports decoded; boot_area prepare verified')


if __name__ == '__main__':
    main()
