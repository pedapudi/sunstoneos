"""Decode Classic HID or serial qualification without peer identifiers."""

import struct

RESULT = struct.Struct('<14I3QH10B2H')
STREAM = struct.Struct('<2I2Q')
MEASUREMENT = struct.Struct('<2I6Q20Q')
SPP_MEASUREMENT = struct.Struct('<8I6Q')
MEASURED_SIZE = RESULT.size + STREAM.size + 2 * MEASUREMENT.size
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
    if len(payload) not in (RESULT.size, MEASURED_SIZE, MEASURED_SIZE + SPP_MEASUREMENT.size):
        raise ValueError('Unexpected Classic fixture result size.')
    record = dict(zip(FIELDS, RESULT.unpack_from(payload)))
    record['pairing_events'] = [name for bit, name in enumerate(PAIRING_STEPS)
                                if record['pairing_steps'] & (1 << bit)]
    if len(payload) != RESULT.size:
        count, first_bytes, request_us, first_us = STREAM.unpack_from(payload, RESULT.size)
        before = MEASUREMENT.unpack_from(payload, RESULT.size + STREAM.size)
        after = MEASUREMENT.unpack_from(payload, RESULT.size + STREAM.size + MEASUREMENT.size)
        active_us = record['data_us'] - first_us
        request_to_last_us = record['data_us'] - request_us
        uart_rx, uart_tx, hci_events, acl_packets, acl_bytes = (after[n] - before[n] for n in range(3, 8))
        baud = after[1]
        paths = {}
        for index, name in enumerate(PATHS):
            base = 8 + 4 * index
            count_delta, interrupted, cpu_ticks = (after[n] - before[n] for n in range(base, base + 3))
            clean = count_delta - interrupted
            paths[name] = {'count': count_delta, 'interrupted': interrupted,
                           'mean_us': cpu_ticks / (24 * clean) if clean > 0 else None}
        tx_stream = count > 8 and record['serial_out'] == count and record['serial_in'] == 8
        transferred = record['serial_out'] if tx_stream else record['serial_in']
        record['stream'] = {
            'direction': 'tx' if tx_stream else 'rx',
            'expected_bytes': count, 'first_bytes': first_bytes,
            'request_to_last_us': request_to_last_us, 'first_to_last_us': active_us,
            'payload_bytes_per_s': (transferred - first_bytes) * 1000000 / active_us if active_us > 0 else None,
            'core': after[0], 'baud': baud, 'uart_interrupts': after[2] - before[2],
            'uart_rx_bytes': uart_rx, 'uart_tx_bytes': uart_tx,
            'uart_rx_busy_us': uart_rx * 10000000 / baud if baud else None,
            'uart_tx_busy_us': uart_tx * 10000000 / baud if baud else None,
            'hci_events': hci_events, 'hci_acl_rx_packets': acl_packets, 'hci_acl_rx_payload_bytes': acl_bytes,
            'path': paths,
        }
    if len(payload) > MEASURED_SIZE:
        (local, remote, mtu, window, controller_mtu, controller_credits, acl_peak, tx_window,
         frames, grant_frames, grants, empty_windows, empty_us, empty_max_us) = SPP_MEASUREMENT.unpack_from(
            payload, MEASURED_SIZE)
        record['stream']['flow'] = {
            'l2cap_rx_mtu': local, 'l2cap_tx_mtu': remote, 'rfcomm_mtu': mtu,
            'rfcomm_receive_slots': window, 'rfcomm_transmit_slots': tx_window,
            'rfcomm_rx_frames': frames,
            'rfcomm_credit_grant_frames': grant_frames, 'rfcomm_credits_granted': grants,
            'rfcomm_empty_credit_windows': empty_windows, 'rfcomm_empty_credit_us': empty_us,
            'rfcomm_empty_credit_max_us': empty_max_us,
            'hci_acl_tx_mtu': controller_mtu, 'hci_acl_tx_slots': controller_credits,
            'hci_acl_sampled_tx_peak': acl_peak,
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
        stream = result.get('stream', {})
        count = stream.get('expected_bytes', 8)
        if stream.get('direction') == 'tx':
            expected.update(descriptor=0, keyboard=0, gamepad=0, serial_in=8, serial_out=count)
        else:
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
        if flow := stream.get('flow'):
            if (not 23 <= flow['rfcomm_mtu'] or
                    flow['rfcomm_mtu'] >= min(flow['l2cap_rx_mtu'], flow['l2cap_tx_mtu']) or
                    flow['hci_acl_sampled_tx_peak'] > flow['hci_acl_tx_slots'] or
                    (flow['rfcomm_transmit_slots'] and
                     flow['rfcomm_transmit_slots'] > flow['hci_acl_tx_slots']) or
                    flow['rfcomm_empty_credit_max_us'] > flow['rfcomm_empty_credit_us'] or
                    not stream['first_bytes'] <= flow['rfcomm_mtu'] or
                    (stream.get('direction') != 'tx' and
                     result['serial_in'] > flow['rfcomm_mtu'] * flow['rfcomm_rx_frames'])):
                errors.append('The Classic stream has inconsistent RFCOMM or HCI flow accounting.')
    return errors
