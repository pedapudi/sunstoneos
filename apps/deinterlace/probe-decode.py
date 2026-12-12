#!/usr/bin/env python3
"""Decode the finite DI301 probe and check the generated WEAVE fixture."""
import argparse
import hashlib
import json
from pathlib import Path
import struct

FRAME_BYTES = 640 * 480 * 3 // 2
HEADER = struct.Struct('<16Q')
MAGIC = int.from_bytes(b'DI301PR1', 'little')
PATTERN_SHA256 = '070c186132c360bf929be9f7d899b3747d1c8fe6d936e6048985fe9c7cb2e9ae'
TICKS_PER_US = 24


def decode(payload):
    if len(payload) not in (HEADER.size, HEADER.size + FRAME_BYTES):
        raise ValueError('DI301 payload has the wrong extent')
    (magic, version, extent, begin, program, arm, irq, copied, retired, clock_hz,
     status, count, differences, guards, restored, refusal) = HEADER.unpack_from(payload)
    if (magic, version, extent) != (MAGIC, 1, HEADER.size + FRAME_BYTES):
        raise ValueError('DI301 payload identity differs')
    if refusal:
        if len(payload) != HEADER.size:
            raise ValueError('DI301 refusal contains an output frame')
        return {'passed': False, 'refusal': refusal}
    if len(payload) != extent or not 0 < begin <= program <= arm <= irq <= copied <= retired:
        raise ValueError('DI301 timing order or copied extent differs')
    frame_sha256 = hashlib.sha256(payload[HEADER.size:]).hexdigest()
    return {
        'passed': (clock_hz == 300_000_000 and count == 1 and status & 0x101 == 1 and
                   differences == 0 and guards == restored == 1 and frame_sha256 == PATTERN_SHA256),
        'width': 640, 'height': 480, 'format': 'NV12', 'output_bytes': FRAME_BYTES,
        'output_sha256': frame_sha256, 'clock_hz': clock_hz, 'finish_status': status,
        'irqs': count, 'differing_bytes': differences, 'guards_ok': guards == 1,
        'restored': restored == 1, 'prepare_us': (program - begin) / TICKS_PER_US,
        'program_us': (arm - program) / TICKS_PER_US,
        'program_to_copy_us': (copied - program) / TICKS_PER_US,
        'trigger_to_irq_us': (irq - arm) / TICKS_PER_US,
        'irq_to_copy_us': (copied - irq) / TICKS_PER_US,
        'copy_to_retired_us': (retired - copied) / TICKS_PER_US,
        'owner_us': (retired - begin) / TICKS_PER_US,
    }


def failures(result):
    return [] if result['passed'] else ['DI301 finish, exact output, or retirement check failed']


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('payload', type=Path)
    args = parser.parse_args()
    result = decode(args.payload.read_bytes())
    print(json.dumps(result, indent=2))
    raise SystemExit(0 if result['passed'] else 1)
