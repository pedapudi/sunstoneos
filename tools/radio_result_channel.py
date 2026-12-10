#!/usr/bin/env python3
"""Read the radio service's result from a returned board (include/os_radio_result.h).

The descriptor at the image symbol os_radio_result_descriptor names the record. The record is read whole: the
runner's FEL read takes any size (its timeout grows with the size), so no limit truncates a long scan list."""
import struct

import ce_probe_result
import radio_result

MAGIC = b'SOSRASD1'
DESCRIPTOR_BYTES = 24


def read_record(read, descriptor, ram, *, ledger_ranges=(), radio=radio_result, entropy=ce_probe_result):
    """read(address, size, name) returns bytes. Returns the decoded record and the raw bytes."""
    if len(descriptor) != DESCRIPTOR_BYTES or descriptor[:8] != MAGIC:
        raise ValueError('radio result descriptor absent: the service published nothing')
    address, length = struct.unpack_from('<2Q', descriptor, 8)
    if address % 8 or not any(
            low <= address < address + length <= high for low, high in (ram, *ledger_ranges)):
        raise ValueError('radio result descriptor names memory outside the readable record ranges')
    if length == entropy.SIZE:
        # The entropy stage publishes its fixed 96-byte record (include/a733_ce_probe.h) through the same descriptor.
        data = read(address, length, 'ce-probe-result')
        if len(data) == length and data[:8] == struct.pack('<Q', entropy.MAGIC):
            return entropy.decode(data), data
    if not 0 < radio.HEAD_BYTES <= length:
        raise ValueError('radio result header is outside the published record')
    head = read(address, radio.HEAD_BYTES, 'radio-head')
    if radio.record_length(head) != length:
        raise ValueError('radio result length differs between its descriptor and its head')
    data = read(address, length, 'radio-result')
    if len(data) != length:
        raise ValueError('radio result read came back short')
    return radio.decode(data), data
