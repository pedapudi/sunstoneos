#!/usr/bin/env python3
"""Decode reports (and fault stop words) of the microSD boot-area writer probe; no device access.

The runner delivers the two admitted storage_boot_area inputs (the version 3 bounds blob and the
write_extent_input candidate file) into the probe's input buffer (tools/board_probe.py). `decode`
prints a JSON summary of the 616-byte report (struct sbw_report in apps/sd-boot-write-probe/probe.h)
and optionally verifies status, mismatches, sector 0 and the read-back SHA-256 against an expected
candidate digest."""
import argparse
import json
from pathlib import Path
import struct

INPUT_MAGIC = 0x3157425350445353
REPORT_MAGIC = 0x3152425350445353
INPUT_VERSION = 1
REPORT_VERSION = 1
MAX_BOUNDS = 1000
EXTENT_HEADER = 512
MAX_SECTORS = 1024
MAX_EXTENT = EXTENT_HEADER + MAX_SECTORS * 512
INPUT_BYTES = 24 + MAX_BOUNDS + MAX_EXTENT
REPORT_BYTES = 616
COUNTER_HZ = 24_000_000

# Byte offsets in struct sbw_report (apps/sd-boot-write-probe/probe.h); checks/sd-boot-write-probe.py
# compares them with the compiler's offsetof().
OFFSET = dict(
    magic=0, version=8, status=16, failing_step=24, last_step=32, detail=40,
    extent_first=48, extent_sectors=56, backup_sectors_read=64, written_bytes=72,
    write_pieces=80, mismatches=88, first_mismatch=96, first_sector_rezeroed=104,
    sector0_expected=112, fat_mount_status=120, identified_us=128, elapsed_us=136,
    write_ticks=144, readback_ticks=152, cid=160, csd=192, ocr=224, rca=232,
    card_sectors=240, mode=248, card_hz=256, baseline_start=264, baseline_end=392,
    clock_off=520, pmic_parked=528, platform_fault=536, stop_word=544,
    candidate_sha256=552, readback_sha256=584,
)

STATUS_NAMES = {
    0: 'ok',
    1: 'setup',
    2: 'platform',
    3: 'identify',
    4: 'card',
    5: 'sd_status',
    6: 'input',
    7: 'bounds_parse',
    8: 'extent',
    9: 'extent_class',
    10: 'cid_mismatch',
    11: 'mbr',
    12: 'backup_read',
    13: 'backup_hash',
    14: 'bind_bounds',
    15: 'write',
    16: 'read',
    17: 'mismatch',
    18: 'sector0',
    19: 'mount',
    20: 'quiet',
    21: 'close',
}

STEP_NAMES = {
    0: 'none',
    1: 'setup',
    2: 'construct',
    3: 'identify',
    4: 'card',
    5: 'sd_status',
    6: 'input',
    7: 'bounds_parse',
    8: 'extent',
    9: 'extent_class',
    10: 'cid',
    11: 'mbr',
    12: 'backup_verify',
    13: 'bind',
    14: 'zero_first',
    15: 'write_rest',
    16: 'verify_rest',
    17: 'write_first',
    18: 'verify_all',
    19: 'rezero',
    20: 'verify_sector0',
    21: 'mount',
    22: 'close',
    23: 'done',
}


def stop_fields(w):
    """Decode the fault-record esr word published on an uncloseable hardware fault."""
    low = w & 31
    return dict(
        fault_line=w >> 22 & 1023,
        why=w >> 20 & 3,
        platform_stage=w >> 15 & 31,
        core_error=w >> 11 & 15,
        core_protocol=w >> 5 & 63,
        raw_flags=dict(
            response_timeout=low & 1,
            response_crc_error=low >> 1 & 1,
            response_error=low >> 2 & 1,
            command_done=low >> 3 & 1,
            other_error=low >> 4 & 1,
        ),
    )


def decode(raw):
    if len(raw) < REPORT_BYTES:
        raise SystemExit(f'report too short: got {len(raw)} bytes, need {REPORT_BYTES}')
    q = lambda name, n=1: struct.unpack_from(f'<{n}Q', raw, OFFSET[name])
    if q('magic')[0] != REPORT_MAGIC:
        raise SystemExit('not a microSD boot-area writer probe report')
    version = q('version')[0]
    if version != REPORT_VERSION:
        raise SystemExit(f'unsupported report version {version}')
    status = q('status')[0]
    failing = q('failing_step')[0]
    last = q('last_step')[0]
    pf = q('platform_fault')[0]
    sw = q('stop_word')[0]
    cand = raw[OFFSET['candidate_sha256']:OFFSET['candidate_sha256'] + 32].hex()
    readback = raw[OFFSET['readback_sha256']:OFFSET['readback_sha256'] + 32].hex()
    w_ticks, r_ticks = q('write_ticks')[0], q('readback_ticks')[0]
    return dict(
        version=version,
        status=status,
        status_name=STATUS_NAMES.get(status, f'unknown({status})'),
        failing_step=failing,
        failing_step_name=STEP_NAMES.get(failing, f'unknown({failing})'),
        last_step=last,
        last_step_name=STEP_NAMES.get(last, f'unknown({last})'),
        detail=q('detail')[0],
        extent_first=q('extent_first')[0],
        extent_sectors=q('extent_sectors')[0],
        backup_sectors_read=q('backup_sectors_read')[0],
        written_bytes=q('written_bytes')[0],
        write_pieces=q('write_pieces')[0],
        mismatches=q('mismatches')[0],
        first_mismatch=q('first_mismatch')[0],
        first_sector_rezeroed=q('first_sector_rezeroed')[0],
        sector0_expected=q('sector0_expected')[0] == 1,
        fat_mount_status=q('fat_mount_status')[0] if q('extent_first')[0] else None,
        identified_us=q('identified_us')[0],
        elapsed_us=q('elapsed_us')[0],
        write_seconds=round(w_ticks / COUNTER_HZ, 6),
        readback_seconds=round(r_ticks / COUNTER_HZ, 6),
        cid=''.join(f'{w:08x}' for w in q('cid', 4)),
        csd=''.join(f'{w:08x}' for w in q('csd', 4)),
        ocr=q('ocr')[0],
        rca=q('rca')[0],
        card_sectors=q('card_sectors')[0],
        mode=q('mode')[0],
        card_hz=q('card_hz')[0],
        baseline_changed=[i for i, (a, b) in enumerate(zip(q('baseline_start', 16), q('baseline_end', 16))) if a != b],
        clock_off=q('clock_off')[0],
        pmic_parked=q('pmic_parked')[0],
        platform_fault=dict(
            line=pf & 0xffff,
            why=(pf >> 16) & 0xff,
            stage=(pf >> 24) & 0xff,
            fault=(pf >> 32) & 0xff,
        ),
        stop_word=hex(sw),
        stop_word_fields=stop_fields(sw),
        candidate_sha256=cand,
        readback_sha256=readback,
    )


def failures(decoded, expected_sha256=None):
    """Return a list of failure descriptions; empty means a clean, verified write."""
    wanted = expected_sha256 or decoded['candidate_sha256']
    problems = []
    if decoded['status'] != 0:
        problems.append(f"status {decoded['status']} ({decoded['status_name']}) at step {decoded['failing_step']} ({decoded['failing_step_name']}) detail {decoded['detail']}")
    if decoded['mismatches'] != 0:
        problems.append(f"mismatches {decoded['mismatches']} at byte {decoded['first_mismatch']} (first_sector_rezeroed={decoded['first_sector_rezeroed']})")
    if not decoded['sector0_expected']:
        problems.append('sector 0 did not read as expected')
    if decoded['fat_mount_status'] not in (None, 0):
        problems.append(f"FAT32 read-only mount status {decoded['fat_mount_status']}")
    if decoded['readback_sha256'] != decoded['candidate_sha256'] or decoded['readback_sha256'] != wanted:
        problems.append(f"read-back sha256 {decoded['readback_sha256']} != expected {wanted}")
    if decoded['baseline_changed']:
        problems.append(f"baseline words changed: {decoded['baseline_changed']}")
    return problems


def main():
    p = argparse.ArgumentParser(description=__doc__)
    sub = p.add_subparsers(dest='cmd', required=True)
    d = sub.add_parser('decode', help='decode a 616-byte report (run/output.bin)')
    d.add_argument('--report', type=Path, required=True)
    d.add_argument('--expected-sha256', help='require a passing write whose read-back SHA-256 matches this digest')
    k = sub.add_parser('stop', help='decode the fault record of a lifetime that panicked')
    k.add_argument('--site', type=lambda x: int(x, 0), required=True)
    k.add_argument('--esr', type=lambda x: int(x, 0), required=True)
    a = p.parse_args()
    if a.cmd == 'stop':
        print(json.dumps(dict(status=a.site, status_name=STATUS_NAMES.get(a.site, f'unknown({a.site})'),
                              **stop_fields(a.esr)), indent=1))
        return
    out = decode(a.report.read_bytes())
    print(json.dumps(out, indent=1))
    if a.expected_sha256:
        probs = failures(out, a.expected_sha256.lower())
        if probs:
            raise SystemExit('FAILED: ' + '; '.join(probs))


if __name__ == '__main__':
    main()
