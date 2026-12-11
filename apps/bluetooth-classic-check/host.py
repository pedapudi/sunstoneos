"""Decode Classic HID or serial qualification without peer identifiers."""

import struct

RESULT = struct.Struct('<14I3QH10B2H')
STREAM = struct.Struct('<2I2Q')
MEASUREMENT = struct.Struct('<2I6Q20Q')
PATHS = ('fifo', 'hci_event', 'hci_acl', 'owner_event', 'owner_acl')
FIELDS = ('status', 'profile', 'connected', 'encrypted', 'restored', 'bonded',
          'descriptor', 'keyboard', 'gamepad', 'serial_in', 'serial_out', 'disconnected',
          'failure_event', 'failure_detail', 'elapsed_us', 'connected_us', 'data_us',
          'pairing_steps', 'local_io', 'local_oob', 'local_auth',
          'remote_io', 'remote_oob', 'remote_auth', 'ssp_status', 'auth_status',
          'key_type', 'encryption', 'inquiry_extended_reports', 'inquiry_reports_with_128bit_services')

PAIRING_STEPS = ('auth_requested', 'link_key_requested', 'link_key_supplied', 'link_key_missing',
                 'local_io_replied', 'remote_io_received', 'confirmation_requested',
                 'confirmation_accepted', 'confirmation_rejected', 'ssp_complete',
                 'auth_complete', 'link_key_received', 'encrypted', 'key_size_verified',
                 'pin_requested', 'local_io_rejected')


def decode(payload):
    if len(payload) not in (RESULT.size, RESULT.size + STREAM.size + 2 * MEASUREMENT.size):
        raise ValueError('Unexpected Classic fixture result size.')
    record = dict(zip(FIELDS, RESULT.unpack_from(payload)))
    record['pairing_events'] = [name for bit, name in enumerate(PAIRING_STEPS)
                                if record['pairing_steps'] & (1 << bit)]
    if len(payload) != RESULT.size:
        count, first_bytes, request_us, first_us = STREAM.unpack_from(payload, RESULT.size)
        before = MEASUREMENT.unpack_from(payload, RESULT.size + STREAM.size)
        after = MEASUREMENT.unpack_from(payload, RESULT.size + STREAM.size + MEASUREMENT.size)
        active_us = record['data_us'] - first_us
        paths = {}
        for index, name in enumerate(PATHS):
            base = 8 + 4 * index
            count_delta, interrupted, cpu_ticks = (after[n] - before[n] for n in range(base, base + 3))
            clean = count_delta - interrupted
            paths[name] = {'count': count_delta, 'interrupted': interrupted,
                           'mean_us': cpu_ticks / (24 * clean) if clean > 0 else None}
        record['stream'] = {
            'expected_bytes': count, 'first_bytes': first_bytes,
            'request_to_last_us': record['data_us'] - request_us, 'first_to_last_us': active_us,
            'payload_bytes_per_s': (record['serial_in'] - first_bytes) * 1000000 / active_us if active_us > 0 else None,
            'core': after[0], 'baud': after[1], 'uart_interrupts': after[2] - before[2],
            'path': paths,
        }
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
        count = result.get('stream', {}).get('expected_bytes', 8)
        expected.update(descriptor=0, keyboard=0, gamepad=0, serial_in=count, serial_out=8)
    else:
        return ['Unknown Classic profile.']
    errors = [f'{name} was {result[name]}, expected {value}.' for name, value in expected.items()
              if result[name] != value]
    if 'stream' in result:
        stream = result['stream']
        if (stream['core'] != 0 or not stream['baud'] or stream['first_to_last_us'] <= 0 or
                any(span['mean_us'] is None for span in stream['path'].values())):
            errors.append('The Classic stream did not provide a timed, clean sample on every core 0 path.')
    return errors
