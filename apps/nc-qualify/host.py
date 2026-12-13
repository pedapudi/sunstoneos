#!/usr/bin/env python3
"""Host side of nc-qualify: decode the result of apps/nc-qualify/main.c and judge it.

The qualification passes when every non-cacheable buffer read zero when taken, held its pattern after the cache sweep, and held
it for the other core type as well: no nonzero word, no mismatch. Times are 24 MHz counter ticks. `acquire_us` includes the
conversion of a free write-back chunk (when the ledger had to convert one), zeroing and mapping; `zero_us` is the memory
service's own zeroing time. `convert_us_estimate` is acquire less zero, which also holds the hand-off to the service task and the
mapping, so it bounds the conversion from above.

    host.py decode FILE            print the result as JSON
"""
import json
import struct
import sys

HEAD = struct.Struct('<4Q')
ROUND = struct.Struct('<4Q')
BUFFER = struct.Struct('<8Q')
BUFFERS = 4
TAG = 0x4e43514c49465931


def decode(payload):
    size = HEAD.size + 2 * (ROUND.size + BUFFERS * BUFFER.size)
    if len(payload) != size:
        raise ValueError('nc-qualify result is %d bytes, not %d' % (len(payload), size))
    tag, main_core, worker_core, _ = HEAD.unpack_from(payload)
    if tag != TAG:
        raise ValueError('nc-qualify tag %#x' % tag)
    out = {'main_core': main_core, 'worker_core': worker_core, 'rounds': [], 'passed': True}
    at = HEAD.size
    for index in range(2):
        core, poison_base, poisoned_words, sweep_base = ROUND.unpack_from(payload, at)
        at += ROUND.size
        round_ = {'core': core, 'poison_base': hex(poison_base), 'poisoned_words': poisoned_words, 'sweep_base': hex(sweep_base),
                  'buffers': []}
        for _ in range(BUFFERS):
            base, acquire, release, zero, in_poison, nonzero, own, other = BUFFER.unpack_from(payload, at)
            at += BUFFER.size
            round_['buffers'].append({'base': hex(base), 'acquire_us': acquire / 24, 'release_us': release / 24, 'zero_us': zero / 24,
                                      'convert_us_estimate': (acquire - zero) / 24, 'in_poison': in_poison, 'nonzero_words': nonzero,
                                      'mismatch_same_core': own, 'mismatch_other_core': other})
            if nonzero or own or other or not base:
                out['passed'] = False
        out['rounds'].append(round_)
    if out['rounds'][0]['core'] != main_core or out['rounds'][1]['core'] != worker_core or main_core < 6 or worker_core >= 6:
        out['passed'] = False       # round 0 must run on an A76 core and round 1 on an A55 core
    return out


if __name__ == '__main__':
    if len(sys.argv) == 3 and sys.argv[1] == 'decode':
        print(json.dumps(decode(open(sys.argv[2], 'rb').read()), indent=2))
    else:
        raise SystemExit(__doc__)
