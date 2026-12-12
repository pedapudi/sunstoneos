"""Decode Classic HID or serial qualification without peer identifiers."""

import struct

RESULT = struct.Struct('<14I3QH10B2H')
STREAM = struct.Struct('<2I2Q')
MEASUREMENT = struct.Struct('<2I6Q20Q')
SPP_MEASUREMENT = struct.Struct('<8I6Q')
TX_DIAG = struct.Struct('<15Q36I4H8s8s8s8s8B3b9B4x')
MEASURED_SIZE = RESULT.size + STREAM.size + 2 * MEASUREMENT.size
SPP_SIZE = MEASURED_SIZE + SPP_MEASUREMENT.size
DIAG_SIZE = SPP_SIZE + TX_DIAG.size
NOCP_GAP_BINS = ('<2ms', '2-4.5ms', '4.5-7ms', '7-10.5ms', '10.5-16ms', '16-25ms', '25-40ms', '>=40ms')
SUBMIT_BINS = ('<5ms', '5-10ms', '10-20ms', '20-35ms', '35-50ms', '50-70ms', '70-100ms', '>=100ms')
SENT_BINS = ('<4ms', '4-8ms', '8-15ms', '15-25ms', '25-40ms', '40-60ms', '60-90ms', '>=90ms')
ROLES = {0: 'central', 1: 'peripheral'}
MODES = {0: 'active', 1: 'hold', 2: 'sniff'}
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


def _decode_features(raw):
    return {
        'hex': raw.hex(),
        'slot3': bool(raw[0] & 0x01),
        'slot5': bool(raw[0] & 0x02),
        'edr_2m': bool(raw[3] & 0x02),
        'edr_3m': bool(raw[3] & 0x04),
        'edr_3slot': bool(raw[4] & 0x80),
        'edr_5slot': bool(raw[5] & 0x01),
    }


def _status_label(code):
    if code == 0xff:
        return 'unsupported_or_skipped'
    if code == 0xfe:
        return 'timeout'
    return f'0x{code:02x}'


def decode(payload):
    if len(payload) not in (RESULT.size, MEASURED_SIZE, SPP_SIZE, DIAG_SIZE):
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
    if len(payload) >= DIAG_SIZE:
        fields = TX_DIAG.unpack_from(payload, SPP_SIZE)
        (gap_min, gap_max, gap_sum, sub_min, sub_max, sub_sum, snt_min, snt_max, snt_sum,
         tx_frames, grants_in, credits_in, tx_stalls, tx_empty_us, tx_empty_max_us) = fields[0:15]
        (nocp_events, nocp_packets, nocp_max_batch, nocp_gap_count, tx_samples,
         tx_cred_init, tx_cred_min, tx_cred_last,
         max_slots_events, pkt_type_events, role_change_events, mode_change_events) = fields[15:27]
        nocp_gap_hist = fields[27:35]
        submit_hist = fields[35:43]
        sent_hist = fields[43:51]
        req_pkt_types, pkt_type_last, failed_contact, mode_interval = fields[51:55]
        local_feat, remote_feat, remote_ext0, remote_ext1 = fields[55:59]
        (max_slots_min, max_slots_last, pkt_type_status, role, role_last, mode_last,
         link_quality, remote_ext_max_page) = fields[59:67]
        rssi, tx_pwr_cur, tx_pwr_max = fields[67:70]
        (st_lq, st_fcc, st_rssi, st_tp_cur, st_tp_max, st_role,
         st_rfeat, st_rext0, st_rext1) = fields[70:79]
        record['stream']['tx_diag'] = {
            'nocp': {
                'events': nocp_events, 'packets': nocp_packets, 'max_batch': nocp_max_batch,
                'gap_count': nocp_gap_count,
                'gap_min_us': gap_min if nocp_gap_count else None,
                'gap_max_us': gap_max if nocp_gap_count else None,
                'gap_mean_us': gap_sum / nocp_gap_count if nocp_gap_count else None,
                'gap_hist': dict(zip(NOCP_GAP_BINS, nocp_gap_hist)),
            },
            'acl_latency': {
                'samples': tx_samples,
                'submit_to_nocp': {
                    'min_us': sub_min if tx_samples else None,
                    'max_us': sub_max if tx_samples else None,
                    'mean_us': sub_sum / tx_samples if tx_samples else None,
                    'hist': dict(zip(SUBMIT_BINS, submit_hist)),
                },
                'sent_to_nocp': {
                    'min_us': snt_min if tx_samples else None,
                    'max_us': snt_max if tx_samples else None,
                    'mean_us': snt_sum / tx_samples if tx_samples else None,
                    'hist': dict(zip(SENT_BINS, sent_hist)),
                },
            },
            'rfcomm_tx': {
                'frames': tx_frames, 'credit_grants_in': grants_in, 'credits_in': credits_in,
                'credit_stalls': tx_stalls, 'credit_empty_us': tx_empty_us,
                'credit_empty_max_us': tx_empty_max_us,
                'credits_init': tx_cred_init, 'credits_min': tx_cred_min, 'credits_last': tx_cred_last,
            },
            'link': {
                'requested_packet_types': f'0x{req_pkt_types:04x}',
                'pkt_type_events': pkt_type_events,
                'pkt_type_status': pkt_type_status if pkt_type_events else None,
                'pkt_type_last': f'0x{pkt_type_last:04x}' if pkt_type_events else None,
                'max_slots_events': max_slots_events,
                'max_slots_min': max_slots_min if max_slots_events else None,
                'max_slots_last': max_slots_last if max_slots_events else None,
                'role_status': _status_label(st_role),
                'role': ROLES.get(role, role) if st_role == 0 else None,
                'role_change_events': role_change_events,
                'role_last': ROLES.get(role_last, role_last) if role_change_events else None,
                'mode_change_events': mode_change_events,
                'mode_last': MODES.get(mode_last, mode_last) if mode_change_events else None,
                'mode_interval': mode_interval if mode_change_events else None,
                'link_quality_status': _status_label(st_lq),
                'link_quality': link_quality if st_lq == 0 else None,
                'failed_contact_status': _status_label(st_fcc),
                'failed_contact_counter': failed_contact if st_fcc == 0 else None,
                'rssi_status': _status_label(st_rssi),
                'rssi': rssi if st_rssi == 0 else None,
                'tx_power_cur_status': _status_label(st_tp_cur),
                'tx_power_current_dbm': tx_pwr_cur if st_tp_cur == 0 else None,
                'tx_power_max_status': _status_label(st_tp_max),
                'tx_power_max_dbm': tx_pwr_max if st_tp_max == 0 else None,
                'local_features': _decode_features(local_feat),
                'remote_features_status': _status_label(st_rfeat),
                'remote_features': _decode_features(remote_feat) if st_rfeat == 0 else None,
                'remote_ext0_status': _status_label(st_rext0),
                'remote_ext_max_page': remote_ext_max_page if st_rext0 == 0 else None,
                'remote_ext_features0': _decode_features(remote_ext0) if st_rext0 == 0 else None,
                'remote_ext1_status': _status_label(st_rext1),
                'remote_ext_features1_hex': remote_ext1.hex() if st_rext1 == 0 else None,
            },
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
        if diag := stream.get('tx_diag'):
            nocp = diag['nocp']
            lat = diag['acl_latency']
            rtx = diag['rfcomm_tx']
            if (sum(nocp['gap_hist'].values()) != nocp['gap_count'] or
                    sum(lat['submit_to_nocp']['hist'].values()) != lat['samples'] or
                    sum(lat['sent_to_nocp']['hist'].values()) != lat['samples'] or
                    rtx['credit_empty_max_us'] > rtx['credit_empty_us'] or
                    (stream.get('direction') == 'tx' and lat['samples'] == 0)):
                errors.append('The Classic stream has inconsistent TX diagnostic accounting.')
    return errors
