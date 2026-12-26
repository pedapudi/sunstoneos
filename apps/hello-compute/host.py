#!/usr/bin/env python3
"""Host side of hello-compute: its control input, expected result and decoder.

With --decode-application, tools/board.py loads this module for hello-compute.
decode() reads the 16-byte result from ss_finish in apps/hello-compute/main.c.
expected() computes the same result on the host. If the command line names
no inputs, inputs() supplies /input/data.
"""
import hashlib
import struct
import zlib

RESULT = struct.Struct('<IIQ')
INPUT_BYTES = 1048576   # the size of the input the board control runs on


def inputs():
    """{'data': one full input region of SHA-256 counter blocks}: main.c opens /input/data.

    Every byte value occurs, and the sums pass the modular reduction in every
    5552-byte block of the native loop."""
    return {'data': b''.join(hashlib.sha256(i.to_bytes(4, 'little')).digest() for i in range(INPUT_BYTES // 32))}


def decode(payload):
    """{'adler32', 'bytes'} from the result payload; ValueError if malformed."""
    if len(payload) != RESULT.size:
        raise ValueError(f'hello-compute result is {len(payload)} bytes, not {RESULT.size}.')
    adler32, reserved, size = RESULT.unpack(payload)
    if reserved:
        raise ValueError('hello-compute result has a nonzero reserved word.')
    return {'adler32': adler32, 'bytes': size}


def expected(values):
    """The result for these inputs: the Adler-32 (RFC 1950) of the one input."""
    (data,) = values
    return {'adler32': zlib.adler32(data), 'bytes': len(data)}
