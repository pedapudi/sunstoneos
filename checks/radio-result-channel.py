#!/usr/bin/env python3
"""Check the host reader of the radio result: descriptor, length from the head, long records, refusals."""
import pathlib
import struct
import sys

root = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(root/'tools'))
import radio_result
import radio_result_channel as channel
import ce_probe_result

RAM = (0x40000000, 0x80000000)


def record(aps):
    head = bytearray(radio_result.HEAD_BYTES)
    head[:8] = radio_result.MAGIC
    total = radio_result.HEAD_BYTES + radio_result.AP_BYTES * aps
    struct.pack_into('<4I', head, 8, 2, total, radio_result.HEAD_BYTES, radio_result.AP_BYTES)
    struct.pack_into('<4I', head, 24, 7, 0, 0, 0)          # scanned
    struct.pack_into('<I', head, 216, aps)
    struct.pack_into('<2I', head, 220, aps, 0)
    body = b''
    for i in range(aps):
        entry = bytearray(radio_result.AP_BYTES)
        entry[0:6] = bytes([2, 0, 0, 0, i >> 8, i & 255])
        entry[7] = (-40 - i % 50) & 255
        struct.pack_into('<H2B', entry, 8, 2412 + 5 * (i % 11), 1 + i % 11, 0)
        body += bytes(entry)
    return bytes(head) + body


def memory_for(data, address=0x41234560):
    reads = []

    def read(a, size, name):
        reads.append((a, size, name))
        assert address <= a and a + size <= address + len(data)
        return data[a - address:a - address + size]
    return read, reads


for aps in (0, 3, 2000):
    data = record(aps)
    descriptor = channel.MAGIC + struct.pack('<2Q', 0x41234560, len(data))
    read, reads = memory_for(data)
    decoded, raw = channel.read_record(read, descriptor, RAM)
    assert raw == data and decoded['scan']['listed'] == aps and decoded['stage'] == 'scanned'
    # The head first, then the whole record in one read: nothing is truncated.
    assert reads == [(0x41234560, radio_result.HEAD_BYTES, 'radio-head'), (0x41234560, len(data), 'radio-result')]

data = record(3)
ledger_address = 0x48001000
read, _ = memory_for(data, ledger_address)
descriptor = channel.MAGIC + struct.pack('<2Q', ledger_address, len(data))
assert channel.read_record(read, descriptor, (0x41400000, 0x42000000),
                           ledger_ranges=((0x48000000, 0x79000000),))[1] == data
good = channel.MAGIC + struct.pack('<2Q', 0x41234560, len(data))
read, _ = memory_for(data)
for name, descriptor in [
        ('no descriptor', bytes(24)),
        ('short', good[:20]),
        ('outside RAM', channel.MAGIC + struct.pack('<2Q', 0x10000, len(data))),
        ('misaligned', channel.MAGIC + struct.pack('<2Q', 0x41234561, len(data))),
        ('length disagrees with the head', channel.MAGIC + struct.pack('<2Q', 0x41234560, len(data) + 44)),
        ('shorter than a head', channel.MAGIC + struct.pack('<2Q', 0x41234560, 16))]:
    try:
        channel.read_record(read, descriptor, RAM)
    except ValueError:
        continue
    raise SystemExit('accepted: ' + name)
# The CE entropy stage publishes its fixed 96-byte record through the same descriptor.
ce = struct.pack('<QII4I3I3I3I3IQQ', ce_probe_result.MAGIC, 1, ce_probe_result.SIZE, 6, 0, 0, 0b11101,
                 0x81000000, 0x30003, 0x40306, 0x81000000, 0x30003, 0x40306, 0x10, 0, 2, 32, 1500, 2000000,
                 0x41000000, 0x41000100)
read, reads = memory_for(ce)
decoded, raw = channel.read_record(read, channel.MAGIC + struct.pack('<2Q', 0x41234560, len(ce)), RAM)
assert raw == ce and decoded['stage'] == 'done' and decoded['bytes_returned'] == 32 and decoded['task_us'] == 1500
bad = bytearray(ce); bad[0] ^= 1
read, _ = memory_for(bytes(bad))
try:
    channel.read_record(read, channel.MAGIC + struct.pack('<2Q', 0x41234560, len(bad)), RAM)
except ValueError:
    pass
else:
    raise SystemExit('accepted a 96-byte record with the wrong magic')
# An access point entry with an SSID length or any SSID byte is refused before any field reaches a result.
for offset, value in ((6, 2), (12, ord('n')), (radio_result.AP_BYTES - 1, 1)):
    bad = bytearray(record(3))
    bad[radio_result.HEAD_BYTES + radio_result.AP_BYTES + offset] = value
    try:
        radio_result.decode(bytes(bad))
    except ValueError as e:
        assert 'SSID' in str(e), e
    else:
        raise SystemExit(f'accepted an access point entry with byte {offset} set')
print('PASS radio result channel: descriptor, length from the head, records of 0, 3 and 2000 access points read whole, six refusals, three SSID refusals, and the 96-byte CE entropy record')
