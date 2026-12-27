#!/usr/bin/env python3
"""Host side of card-install: the decoder of its result (struct result in apps/card-install/main.c). The input comes from
`apps/os/card.py install`. The result holds sizes and SHA-256 values only."""
import struct

TAG = 0x4c4c54534e494453
HEAD = struct.Struct('<8Q')
RECORD = struct.Struct('<4I2Q32s')
MAX_RECORDS = 17        # the input's 16 and the run's Wi-Fi network
BYTES = HEAD.size + MAX_RECORDS * RECORD.size
STATUS = {0: 'ok', 1: 'input', 2: 'memory', 3: 'card did not open', 4: 'card read', 5: 'card changed since the plan',
          6: 'mount', 7: 'file', 8: 'boot window refused', 9: 'card write', 10: 'read-back differs', 11: 'unmount',
          12: 'card read-only'}
KIND = {1: 'boot', 2: 'file', 3: 'wifi network', 4: 'trial', 5: 'provision'}
TARGET = {0: 'slot A', 1: 'slot B', 2: 'monitor'}
DONE = {0: 'not done', 1: 'already on the card', 2: 'written'}


def decode(data):
    require = len(data) >= BYTES
    if not require:
        raise ValueError('card-install result is %d bytes, not %d' % (len(data), BYTES))
    tag, status, detail, record, records, card, written, read = HEAD.unpack_from(data)
    if tag != TAG:
        raise ValueError('card-install result tag %#x' % tag)
    each = []
    for i in range(min(records, MAX_RECORDS)):
        kind, target, done, recoveries, size, first, digest = RECORD.unpack_from(data, HEAD.size + i * RECORD.size)
        boot = kind in (1, 4, 5)
        each.append({'kind': KIND.get(kind, kind), 'target': TARGET.get(target) if boot else None,
                     'done': DONE.get(done, done), 'recoveries': recoveries, 'bytes': size,
                     'first_sector': first if boot else None, 'sha256': digest.hex() if done and kind != 3 else None})
    return {'status': STATUS.get(status, status), 'status_code': status, 'detail': detail, 'record': record,
            'card': card - (1 << 64) if card >> 63 else card, 'written_sectors': written, 'read_sectors': read,
            'records': each}


if __name__ == '__main__':
    import json
    import sys
    print(json.dumps(decode(open(sys.argv[1], 'rb').read()), indent=2))
