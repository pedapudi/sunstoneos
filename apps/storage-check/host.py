#!/usr/bin/env python3
"""Host side of storage-check: the 16-byte result that ss_finish returns, or its first word alone after the reset
that ends a bounded card boot (apps/storage-check/main.c)."""
import struct
import sys

RESULT = struct.Struct('<IiiI')
TAG = 0xc5
STEPS = ('ok', 'mount', 'declare', 'stat', 'read', 'create', 'write', 'close', 'rename', 'verify')


def word(value):
    """The verdict in the first word: the mount, the count read and the failed step; ValueError if it is not one."""
    if value & 0xff != TAG:
        raise ValueError(f'0x{value:08x} is not a storage-check result word')
    mount, before, step = value >> 8 & 0xff, value >> 16 & 0xff, value >> 24
    if step >= len(STEPS):
        raise ValueError(f'0x{value:08x} names no step')
    return {'mount': 'writable' if mount == 2 else 'read-only' if mount == 1 else f'failed at step {mount & 0x7f}',
            'count_read': before, 'failed_step': STEPS[step], 'passed': step == 0 and mount == 2}


def decode(payload):
    if len(payload) != RESULT.size:
        raise ValueError(f'storage-check result is {len(payload)} bytes, not {RESULT.size}')
    first, mounted, failure, written = RESULT.unpack(payload)
    out = word(first)
    out.update(mounted=mounted, failure=failure, written=written)
    if out['passed'] and written != (out['count_read'] + 1) & 0xff:
        raise ValueError('storage-check wrote a count other than the one after what it read')
    return out


if __name__ == '__main__':
    print(word(int(sys.argv[1], 0)))
