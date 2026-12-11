"""Decode Classic audio counters without peer identifiers."""

import struct

RESULT = struct.Struct('<12I3Q4sI')
FIELDS = ('status', 'profile', 'connected', 'encrypted', 'bonded', 'restored', 'disconnected',
          'configuration', 'media_bytes', 'media_frames', 'transmitted', 'avrcp_commands',
          'elapsed_us', 'connected_us', 'media_us', 'sbc_configuration', 'configuration_payload')


def decode(payload):
    result = dict(zip(FIELDS, RESULT.unpack(payload)))
    result['sbc_configuration'] = result['sbc_configuration'].hex()
    return result


def failures(result):
    if result['status']:
        return [f"Classic audio fixture status {result['status']}."]
    want = dict(connected=1, encrypted=1, bonded=1, restored=0, disconnected=1)
    if result['profile'] == 4:
        want.update(configuration=1, transmitted=1)
    elif result['profile'] == 8:
        want.update(configuration=1, transmitted=0)
        if not result['media_frames']:
            return ['The Classic audio sink received no SBC frames.']
    elif result['profile'] == 16:
        want.update(configuration=0, transmitted=2)
    else:
        return ['Unknown Classic audio profile.']
    if result['profile'] in (4, 8) and not result['media_bytes']:
        return ['The Classic audio fixture transferred no SBC bytes.']
    return [f'{key} was {result[key]}, expected {value}.' for key, value in want.items() if result[key] != value]
