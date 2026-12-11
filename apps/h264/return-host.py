"""Decode the returning H.264 and HEVC fixture reports."""
import hashlib
import struct

HEADER = struct.Struct('<4I3i3IQ')
FRAME = struct.Struct('<3Q2I')
REPORT_BYTES = HEADER.size + 2 * FRAME.size
REFERENCE = {
    264: (2304, '49c33941c0bb4f56cbd53fbe306117f9e6a93c63f17eb784ad662afc5a0b4e31'),
    265: (460800, 'b917ff21360495c8490bdbdb80957922abaf15e0d86ee6d131d3cb03e54714cb'),
}


def decode(payload):
    magic, codec, count, size, opened, decoded, closed, fault, value, stray, requested = HEADER.unpack_from(payload)
    if magic != 0x51454456 or codec not in REFERENCE or count > 2 or len(payload) != REPORT_BYTES + count * size:
        raise ValueError('Invalid returning codec report geometry.')
    frames = []
    begin = requested
    for index in range(count):
        trigger, irq, copied, status, reserved = FRAME.unpack_from(payload, HEADER.size + index * FRAME.size)
        pixels = payload[REPORT_BYTES + index * size:REPORT_BYTES + (index + 1) * size]
        frames.append(dict(engine_us=(irq - trigger) / 24, programming_us=(trigger - begin) / 24,
                           completion_to_copy_us=(copied - irq) / 24, request_us=(copied - begin) / 24,
                           status=status, reserved=reserved, sha256=hashlib.sha256(pixels).hexdigest()))
        begin = copied
    return dict(codec=codec, pictures=count, picture_bytes=size, open=opened, decode=decoded, close=closed,
                fault=fault, fault_value=value, stray=stray, frames=frames,
                sha256=hashlib.sha256(payload[REPORT_BYTES:]).hexdigest())


def failures(value):
    size, expected = REFERENCE[value['codec']]
    reasons = []
    if (value['open'], value['decode'], value['close']) != (1, 1, 1):
        reasons.append(f"open {value['open']}, decode {value['decode']}, close {value['close']}, "
                       f"fault {value['fault']} {value['fault_value']:#x}")
    if (value['pictures'], value['picture_bytes'], value['sha256']) != (2, size, expected):
        reasons.append(f"Expected two {size}-byte reference pictures, captured {value['pictures']} with "
                       f"digest {value['sha256']}.")
    if value['stray'] or any(not row['status'] & 1 or row['status'] & 14 or row['reserved'] or
                             min(row['programming_us'], row['engine_us'], row['completion_to_copy_us']) <= 0
                             for row in value['frames']):
        reasons.append('Invalid completion status, interrupt count or frame timestamps.')
    return reasons
