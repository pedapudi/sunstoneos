"""Decode the returning H.264 and HEVC fixture reports."""
import hashlib
import struct

HEADER = struct.Struct('<4I3i3IQ')
FRAME = struct.Struct('<3Q2I')
REPORT_BYTES = HEADER.size + 4 * FRAME.size
HEVC_IDR = '25ba851ba856789cbcd71da51f6c0bc6f533989f4b41803fef712d9ef36656ae'
REFERENCE = {
    264: (2304, '49c33941c0bb4f56cbd53fbe306117f9e6a93c63f17eb784ad662afc5a0b4e31'),
    'vga': (460800, 'b774a2c199cb0dc8d3a5bc530f95e46e364e0346c6ebbf40296b99122e0a1853'),
    '1080p': (3110400, 'f0f0a11cde7286d0757432a78d6a6a78a6e8d20ea81ad2f95fcac206981f6863'),
    '720p': (1382400, '7f6c84792b5df8650819cb3047de1b2890279c2ad7912337a64163ba33e6f3cf'),
    'wide': (3317760, 'bb3ec82f2bc298249a1f683ab19dd8b4ccae1d88481d0159f4c3a18651234379'),
    265: (460800, 'b917ff21360495c8490bdbdb80957922abaf15e0d86ee6d131d3cb03e54714cb'),
}


def reference(codec, size):
    if codec == 264:
        return {460800: 'vga', 1382400: '720p', 3110400: '1080p'}.get(size, codec)
    return 'wide' if codec == 265 and size == 3317760 else codec


def decode(payload):
    magic, codec, sequences, size, opened, decoded, closed, fault, value, stray, requested = HEADER.unpack_from(payload)
    if magic != 0x52454456 or codec not in (264, 265):
        raise ValueError('Invalid returning codec identity.')
    if not sequences and len(payload) == REPORT_BYTES:
        return dict(codec=codec, sequences=0, pictures=0, picture_bytes=size,
                    open=opened, decode=decoded, close=closed, fault=fault, fault_value=value,
                    stray=stray, frames=[], sequence_sha256=[])
    fixture = reference(codec, size)
    group = 3 if codec == 264 and fixture != 264 else 2
    if fixture == 265 and len(payload) == REPORT_BYTES + sequences * size:
        group = 1
    count = group * sequences
    if (not count or count > 4
            or size != REFERENCE[fixture][0] or len(payload) != REPORT_BYTES + count * size):
        raise ValueError('Invalid returning codec report geometry.')
    frames = []
    # The interval starts at the first request or the preceding copy, including any gap between calls.
    begin = requested
    for index in range(count):
        trigger, irq, copied, status, reserved = FRAME.unpack_from(payload, HEADER.size + index * FRAME.size)
        pixels = payload[REPORT_BYTES + index * size:REPORT_BYTES + (index + 1) * size]
        frames.append(dict(engine_us=(irq - trigger) / 24, start_to_trigger_us=(trigger - begin) / 24,
                           completion_to_copy_us=(copied - irq) / 24, start_to_copy_us=(copied - begin) / 24,
                           status=status, reserved=reserved, sha256=hashlib.sha256(pixels).hexdigest()))
        begin = copied
    step = group * size
    digests = [hashlib.sha256(payload[i:i+step]).hexdigest() for i in range(REPORT_BYTES, len(payload), step)]
    return dict(codec=codec, sequences=sequences, pictures=count, picture_bytes=size,
                open=opened, decode=decoded, close=closed,
                fault=fault, fault_value=value, stray=stray, frames=frames,
                sequence_sha256=digests)


def failures(value):
    fixture = reference(value['codec'], value['picture_bytes'])
    _, expected = REFERENCE[fixture]
    if fixture == 265 and value['pictures'] == value['sequences']:
        expected = HEVC_IDR
    reasons = []
    if (value['open'], value['decode'], value['close']) != (1, 1, 1):
        reasons.append(f"open {value['open']}, decode {value['decode']}, close {value['close']}, "
                       f"fault {value['fault']} {value['fault_value']:#x}")
    if value['sequence_sha256'] != [expected] * (1 if value['codec'] == 264 and fixture != 264 else 2):
        reasons.append('Each sequence must match its reference pictures.')
    if value['stray'] or any(not row['status'] & 1 or row['status'] & 14 or row['reserved'] or
                             min(row['start_to_trigger_us'], row['engine_us'], row['completion_to_copy_us']) <= 0
                             for row in value['frames']):
        reasons.append('Invalid completion status, interrupt count or frame timestamps.')
    return reasons
