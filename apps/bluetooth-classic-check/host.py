"""Decode Classic HID or serial qualification without peer identifiers."""

import struct

RESULT = struct.Struct('<14I3QH10B4x')
FIELDS = ('status', 'profile', 'connected', 'encrypted', 'restored', 'bonded',
          'descriptor', 'keyboard', 'gamepad', 'serial_in', 'serial_out', 'disconnected',
          'failure_event', 'failure_detail', 'elapsed_us', 'connected_us', 'data_us',
          'pairing_steps', 'local_io', 'local_oob', 'local_auth',
          'remote_io', 'remote_oob', 'remote_auth', 'ssp_status', 'auth_status',
          'key_type', 'encryption')

PAIRING_STEPS = ('auth_requested', 'link_key_requested', 'link_key_supplied', 'link_key_missing',
                 'local_io_replied', 'remote_io_received', 'confirmation_requested',
                 'confirmation_accepted', 'confirmation_rejected', 'ssp_complete',
                 'auth_complete', 'link_key_received', 'encrypted', 'key_size_verified',
                 'pin_requested', 'local_io_rejected')


def decode(payload):
    record = dict(zip(FIELDS, RESULT.unpack(payload)))
    record['pairing_events'] = [name for bit, name in enumerate(PAIRING_STEPS)
                                if record['pairing_steps'] & (1 << bit)]
    return record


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
