"""Decode Classic audio counters without peer identifiers."""

import struct

RESULT = struct.Struct('<12I3Q')
FIELDS = ('status', 'profile', 'connected', 'encrypted', 'bonded', 'restored', 'disconnected',
          'configuration', 'media_bytes', 'media_frames', 'transmitted', 'avrcp_commands',
          'elapsed_us', 'connected_us', 'media_us')


def decode(payload):
    return dict(zip(FIELDS, RESULT.unpack(payload)))
