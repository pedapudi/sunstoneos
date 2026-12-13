#!/usr/bin/env python3
"""Host side of npu-soak: decode the 64-byte result of apps/npu-soak/main.c. Times are 24 MHz counter ticks.

    host.py decode FILE            print the result as JSON
"""
import json
import struct
import sys

RESULT = struct.Struct('<8Q')
TAG = 0x4e50555341534f31


def decode(payload):
    if len(payload) != RESULT.size:
        raise ValueError('npu-soak result is %d bytes' % len(payload))
    tag, jobs, mismatches, size, begin, end, longest, _ = RESULT.unpack_from(payload)
    if tag != TAG:
        raise ValueError('npu-soak tag %#x' % tag)
    seconds = (end - begin) / 24e6
    return {'jobs': jobs, 'mismatches': mismatches, 'output_bytes': size, 'seconds': seconds,
            'jobs_per_second': jobs / seconds if seconds else None, 'longest_job_ms': longest / 24e3,
            'passed': bool(jobs and not mismatches)}


if __name__ == '__main__':
    if len(sys.argv) == 3 and sys.argv[1] == 'decode':
        print(json.dumps(decode(open(sys.argv[2], 'rb').read()), indent=2))
    else:
        raise SystemExit(__doc__)
