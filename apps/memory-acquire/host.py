#!/usr/bin/env python3
"""Host side of memory-acquire: decode the 288-byte result of apps/memory-acquire/main.c.

Acquire time includes zeroing, cleaning and mapping. The EL1 memory service records separate zero and clean times.
Times are 24 MHz counter ticks.

    host.py decode FILE            print the result as JSON
"""
import json
import struct
import sys

HEAD = struct.Struct('<4Q')
TAKE = struct.Struct('<8Q')
TAG = 0x4d454d4143515232
NAMES = ('a76-256m', 'a76-1g', 'a55-256m', 'a55-1g')


def decode(payload):
    if len(payload) != HEAD.size + 4 * TAKE.size:
        raise ValueError('memory-acquire result is %d bytes' % (HEAD.size + 4 * TAKE.size))
    tag, main_core, worker_core, _ = HEAD.unpack_from(payload)
    if tag != TAG:
        raise ValueError('memory-acquire tag %#x' % tag)
    out = {'main_core': main_core, 'worker_core': worker_core}
    for i, name in enumerate(NAMES):
        base, size, acquire, release, nonzero, mismatch, zero, clean = TAKE.unpack_from(payload, HEAD.size + i * TAKE.size)
        out[name] = {'base': hex(base), 'bytes': size, 'acquire_us': acquire / 24, 'release_us': release / 24,
                     'acquire_gb_per_s': size / (acquire / 24e6) / 1e9 if acquire else None,
                     'zero_us': zero / 24, 'clean_us': clean / 24,
                     'nonzero_words': nonzero, 'fold_mismatch': hex(mismatch)}
    return out


if __name__ == '__main__':
    if len(sys.argv) == 3 and sys.argv[1] == 'decode':
        print(json.dumps(decode(open(sys.argv[2], 'rb').read()), indent=2))
    else:
        raise SystemExit(__doc__)
