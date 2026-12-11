"""Decode Classic HID or serial qualification without peer identifiers."""

import struct

RESULT = struct.Struct('<14I3Q')
FIELDS = ('status', 'profile', 'connected', 'encrypted', 'restored', 'bonded',
          'descriptor', 'keyboard', 'gamepad', 'serial_in', 'serial_out', 'disconnected',
          'failure_event', 'failure_detail', 'elapsed_us', 'connected_us', 'data_us')


def decode(payload):
    return dict(zip(FIELDS, RESULT.unpack(payload)))


def failures(result):
    if result['status']:
        return [f"Classic fixture status {result['status']}, event {result['failure_event']}, "
                f"detail {result['failure_detail']}."]
    expected = dict(connected=1, encrypted=1, bonded=1, restored=0, disconnected=1)
    if result['profile'] == 1:
        if not result['descriptor']:
            return ['Classic HID did not supply a report descriptor.']
        expected.update(keyboard=1, gamepad=1, serial_in=0, serial_out=0)
    elif result['profile'] == 2:
        expected.update(descriptor=0, keyboard=0, gamepad=0, serial_in=8, serial_out=8)
    else:
        return ['Unknown Classic profile.']
    return [f'{name} was {result[name]}, expected {value}.' for name, value in expected.items()
            if result[name] != value]
