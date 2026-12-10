#!/usr/bin/env python3
"""Read the radio service's result from a returned board (include/os_radio_result.h).

The descriptor at the image symbol os_radio_result_descriptor names the record. The record is read whole: the
runner's FEL read takes any size (its timeout grows with the size), so no limit truncates a long scan list."""
import struct

import ce_probe_result
import radio_result

MAGIC = b'SOSRASD1'
DESCRIPTOR_BYTES = 24


def read_record(read, descriptor, ram, *, ledger_ranges=()):
    """read(address, size, name) returns bytes. Returns the decoded record and the raw bytes."""
    if len(descriptor) != DESCRIPTOR_BYTES or descriptor[:8] != MAGIC:
        raise ValueError('radio result descriptor absent: the service published nothing')
    address, length = struct.unpack_from('<2Q', descriptor, 8)
    in_ram = address % 8 == 0 and any(low <= address < address + length <= high
                                      for low, high in (ram, *ledger_ranges))
    if length == ce_probe_result.SIZE and in_ram:
        # The entropy stage publishes its fixed 96-byte record (include/a733_ce_probe.h) through the same descriptor.
        data = read(address, length, 'ce-probe-result')
        if len(data) == length and data[:8] == struct.pack('<Q', ce_probe_result.MAGIC):
            return ce_probe_result.decode(data), data
    if length < radio_result.HEAD_BYTES or not in_ram:
        raise ValueError('radio result descriptor names memory outside the readable record ranges')
    head = read(address, radio_result.HEAD_BYTES, 'radio-head')
    if radio_result.record_length(head) != length:
        raise ValueError('radio result length differs between its descriptor and its head')
    data = read(address, length, 'radio-result')
    if len(data) != length:
        raise ValueError('radio result read came back short')
    return radio_result.decode(data), data
