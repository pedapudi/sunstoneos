"""Decode Classic HID or serial qualification without peer identifiers."""

import struct

RESULT = struct.Struct('<12I3Q')
FIELDS = ('status', 'profile', 'connected', 'encrypted', 'restored', 'bonded',
          'descriptor', 'keyboard', 'gamepad', 'serial_in', 'serial_out', 'disconnected',
          'elapsed_us', 'connected_us', 'data_us')


def decode(payload):
    return dict(zip(FIELDS, RESULT.unpack(payload)))
