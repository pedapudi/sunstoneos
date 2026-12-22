#!/usr/bin/env python3
"""Decode the controller status and the central or peripheral Bluetooth exercise, and write the run's case input.

The native applications report operation statuses, timings and match counts. The
peripheral result pairs with the BlueZ central record for end-to-end validation.

The board reads its inputs as files under /input (apps/bluetooth-check/main.c), passed as
`tools/board.py run IMAGE --input NAME=FILE`:
  case      the case selector: `host.py case NAME FILE` writes it (CASES);
  peer      omitted for le-restart and le-credit. Otherwise the peer fixture's record, which the fixture tool writes to its --input: tools/bluetooth_peer.py (le,
            le-measurement), tools/bluetooth_central.py (le and le-measurement as the peripheral),
            tools/bluetooth_hid_peer.py (le-hid; with --restore-input the 49-byte records of the two boots that keep the
            bond on the volume), tools/bluetooth_classic_peer.py (classic), tools/bluetooth_audio_peer.py (classic-audio),
            tools/bluetooth_hfp_peer.py (classic-hfp), apps/bluetooth-check/le_links_host.py --dut-input (le-links);
  expected  classic SPP only, optional: the byte counts the peer streams, `host.py expected RECEIVED [SENT] FILE`;
  media     classic-audio A2DP only: the SBC configuration and media payload, the file given to
            tools/bluetooth_audio_peer.py --sbc.
"""
import struct
import sys

RADIO = struct.Struct('<4I')
BLUETOOTH = struct.Struct('<4I4B6H8s64s4B4x3Q2H6I7I5I4x')
RESTART = struct.Struct('<2Q2I')
CREDIT = struct.Struct('<4Q2I')
SCAN = struct.Struct('<4I')
LINK = struct.Struct('<22I4H7Q')
PERIPHERAL = struct.Struct('<16I3Q')
MEASUREMENT = struct.Struct('<2I6Q20Q')
LATENCY = struct.Struct('<6Q')
STREAM = struct.Struct('<11H4B4H2x4I4xQ')
EXACT = struct.Struct('<2I8H5BxH')
PACING = struct.Struct('<4Q8I')
MEASUREMENT_PATHS = ('fifo', 'hci-event', 'hci-acl', 'owner-event', 'owner-acl')
CONTROLLER_BYTES = RADIO.size + BLUETOOTH.size
INPUT_BYTES = 96
STATES = ('starting', 'ready', 'failed')
# enum fault of apps/os/bluetooth.c, in order.
FAULTS = ('none', 'radio', 'parent', 'clock', 'gate', 'pins', 'reset', 'begin', 'flush', 'wake', 'hci-init',
          'irq-enable', 'gic', 'hci', 'deadline', 'release', 'close-gic', 'close-line', 'close-gate', 'close-pins',
          'close-clock', 'setup', 'link', 'declaration', 'queue')
ADDRESS_TYPES = ('public', 'random')


def status(code):
    """A GATT, HCI or ATT status as the application records it."""
    return {0: 'ok', 0x100: 'malformed', 0x200: 'not-reached'}.get(code, 'error-0x%02x' % code)


def link(values):
    (connect_status, connected, mtu, disconnect_reason, service_found, characteristics, descriptors, discover_status,
     read_status, read_length, read_match, write_status, subscribe_status, notifications, in_order, content_ok,
     hold_events, overflow, params_updated, param_requests, dropped_reported, reread_status, interval, latency,
     supervision, reserved,
     connect_us, discover_us, read_us, write_us, subscribe_us, notify_us, close_us) = values
    if reserved or connected > 1 or read_match > 1 or service_found > 1:
        raise ValueError('bluetooth-check link summary has an invalid field.')
    return {'connect': status(connect_status), 'connected': bool(connected), 'mtu': mtu,
            'disconnect_reason': disconnect_reason,
            'at_connection': {'interval_ms': interval * 1.25, 'latency': latency, 'supervision_ms': supervision * 10},
            'params_updated': params_updated, 'param_requests': param_requests,
            'service_found': bool(service_found), 'characteristics': characteristics, 'descriptors': descriptors,
            'discover': status(discover_status), 'read': status(read_status), 'read_length': read_length,
            'read_match': bool(read_match), 'write': status(write_status), 'subscribe': status(subscribe_status),
            'notifications': notifications, 'in_order': in_order, 'content_ok': content_ok,
            'hold_events': hold_events, 'overflow': overflow, 'dropped_reported': dropped_reported,
            'reread': status(reread_status),
            'us': {'connect': connect_us, 'discover': discover_us, 'read': read_us, 'write': write_us,
                   'subscribe': subscribe_us, 'notify': notify_us, 'close': close_us}}


def inputs():
    return {}


# enum bluetooth_check_case of main.c.
CASES = {'le': 1, 'le-hid': 2, 'le-links': 3, 'classic': 4, 'classic-audio': 5, 'classic-hfp': 6, 'le-measurement': 7,
         'le-restart': 8, 'le-credit': 9}


def case_input(case):
    """/input/case: 'B', 'T', 1 and the case number."""
    return b'BT\x01' + bytes([CASES[case]])


def expected_input(received, sent=None):
    """/input/expected for the classic SPP case: the bytes the peer sends, or the received and sent counts, one zero."""
    return struct.pack('<I', received) if sent is None else struct.pack('<II', received, sent)


def controller(payload, *, restart=False):
    stage, failed, done, reserved = RADIO.unpack_from(payload)
    (state, fault, detail, unsolicited, hci_version, lmp_version, address_present, sco_mtu, hci_revision,
     lmp_subversion, manufacturer, acl_mtu, acl_packets, sco_packets, features, commands, pm2_function, pm2_pull,
     pm2_level, restarts, firmware_us, open_us, ready_us, le_acl_length, le_acl_packets,
     received, filtered, repeated, dropped, unfiltered, queued, connections, frames_in,
     frames_out, frames_dropped, frames_overflow, signal_replies, smp_replies, att_served, att_unexpected,
     notifications, indications, events_max) = \
        BLUETOOTH.unpack_from(payload, RADIO.size)
    if (reserved or (restarts and not restart) or failed > 1 or done != 1 or state not in (1, 2) or
            fault >= len(FAULTS)):
        raise ValueError('bluetooth-check result has an invalid field.')
    return {'radio': {'stage': stage, 'failed': bool(failed)},
            'bluetooth': {'state': STATES[state], 'restarts': restarts, 'fault': FAULTS[fault], 'fault_detail': detail,
                          **({'refused': {'opcode': '0x%04x' % (detail >> 16), 'event': '0x%02x' % (detail >> 8 & 0xff),
                                          'status': '0x%02x' % (detail & 0xff)}} if FAULTS[fault] == 'link' and
                             detail >> 16 else {}),
                          'unsolicited': unsolicited, 'hci_version': hci_version, 'hci_revision': hci_revision,
                          'lmp_version': lmp_version, 'lmp_subversion': lmp_subversion,
                          'manufacturer': manufacturer, 'address_present': bool(address_present),
                          'acl_mtu': acl_mtu, 'acl_packets': acl_packets, 'sco_mtu': sco_mtu,
                          'sco_packets': sco_packets, 'features': features.hex(), 'commands': commands.hex(),
                          'le_supported': bool(features[4] & 0x40),
                          'pm2': {'function': pm2_function, 'pull': pm2_pull, 'level': pm2_level},
                          'firmware_us': firmware_us, 'open_us': open_us, 'ready_us': ready_us},
            'buffers': {'le_acl_length': le_acl_length, 'le_acl_packets': le_acl_packets},
            'reports': {'received': received, 'filtered': filtered, 'repeated': repeated, 'dropped': dropped,
                        'unfiltered': unfiltered, 'queued': queued},
            'frames': {'connections': connections, 'in': frames_in, 'out': frames_out, 'dropped': frames_dropped,
                       'overflow': frames_overflow, 'signal_replies': signal_replies, 'smp_replies': smp_replies,
                       'att_served': att_served, 'att_unexpected': att_unexpected, 'notifications': notifications,
                       'indications': indications},
            'events_max': events_max}


def peripheral(values):
    (adv_start, adv_done, connected, mtu, writes, write_matches, deferred_reads, deferred_writes,
     deferred_matches, notify_ccc, indicate_ccc, notify_status, indicate_status, disconnect,
     error, params_updated, advertise_us, connect_us, exchange_us) = values
    errors = ('none', 'timeout', 'gatt-set', 'advertise', 'connect', 'param-reply', 'gatt-reply', 'update')
    if connected > 1 or error >= len(errors) or write_matches > writes or deferred_matches > deferred_writes:
        raise ValueError('bluetooth-check peripheral summary has an invalid field.')
    return {'advertise_start': status(adv_start), 'advertise_done': status(adv_done),
            'connected': bool(connected), 'initial_mtu': mtu, 'writes': writes, 'write_matches': write_matches,
            'deferred_reads': deferred_reads, 'deferred_writes': deferred_writes,
            'deferred_write_matches': deferred_matches, 'notify_ccc': notify_ccc, 'indicate_ccc': indicate_ccc,
            'notify': status(notify_status), 'indicate': status(indicate_status), 'disconnect_reason': disconnect,
            'error': errors[error], 'params_updated': params_updated,
            'us': {'advertise': advertise_us, 'connect': connect_us, 'exchange': exchange_us}}


def receive_latency(values):
    count, total, maximum, first, last, payload_bytes = values
    if maximum > total or first > last or (not count and any(values)):
        raise ValueError('Invalid Bluetooth receive samples.')
    return {'events': count, 'sum_ticks': total, 'max_ticks': maximum, 'first_ticks': first,
            'last_ticks': last, 'payload_bytes': payload_bytes}


def measurement(payload, offset):
    core, baud, interrupts, rx, tx, events, acl, acl_bytes, *paths = MEASUREMENT.unpack_from(payload, offset)
    if core != 0:
        raise ValueError('Bluetooth measurement did not run on core 0.')
    samples = {}
    for i, name in enumerate(MEASUREMENT_PATHS):
        count, interrupted, ticks, maximum = paths[4*i:4*i+4]
        if interrupted > count or maximum > ticks:
            raise ValueError('Invalid Bluetooth processing samples.')
        samples[name] = {'samples': count, 'interrupted': interrupted, 'sum_cpu_ticks': ticks,
                         'max_cpu_ticks': maximum}
    latency_offset = offset + MEASUREMENT.size
    return {'core': core, 'baud': baud, 'counter_hz': 24_000_000,
            'uart_interrupts': interrupts, 'rx_bytes': rx, 'tx_bytes': tx,
            'hci_events': events, 'acl_packets': acl, 'acl_payload_bytes': acl_bytes,
            'processing': samples,
            'scan_report_latency': receive_latency(LATENCY.unpack_from(payload, latency_offset)),
            'notification_latency': receive_latency(LATENCY.unpack_from(payload, latency_offset + LATENCY.size))}


def stream(values):
    (tx_octets, tx_us, rx_octets, rx_us, max_tx_octets, max_tx_us, max_rx_octets, max_rx_us,
     peer_status, length_status, phy_status, tx_phy, rx_phy, local_features, peer_features,
     initial_interval, latest_interval, request_min, request_max,
     requested_bytes, command_bytes, commands, command_status, command_us) = values
    negotiation = {0: 'ok', 0x100: 'unavailable', 0x101: 'pending', 0x102: 'timeout'}

    def outcome(code):
        return negotiation.get(code, status(code))

    return {'bytes': requested_bytes, 'commands': commands, 'command_bytes': command_bytes,
            'command_status': status(command_status), 'command_us': command_us,
            'initial_interval_ms': initial_interval * 1.25, 'latest_interval_ms': latest_interval * 1.25,
            'peer_request_interval_ms': [request_min * 1.25, request_max * 1.25] if request_min else None,
            'transport': {'current': {'tx_octets': tx_octets, 'tx_us': tx_us,
                                      'rx_octets': rx_octets, 'rx_us': rx_us},
                          'maximum': {'tx_octets': max_tx_octets, 'tx_us': max_tx_us,
                                      'rx_octets': max_rx_octets, 'rx_us': max_rx_us},
                          'tx_phy': tx_phy, 'rx_phy': rx_phy,
                          'local_features': local_features, 'peer_features': peer_features,
                          'peer_status': outcome(peer_status), 'length_status': outcome(length_status),
                          'phy_status': outcome(phy_status)}}


def exact_interval(values):
    (start_generation, end_generation, rejected, start, end, applied, completion, start_latency, end_latency, update_latency,
     requested, started, closed, reply_failed, command, target) = values
    if any(value > 1 for value in (requested, started, closed, reply_failed)):
        raise ValueError('Invalid exact interval witness.')
    return {'requested_interval_ms': (target or 6) * 1.25,
            'start_interval_ms': start * 1.25, 'end_interval_ms': end * 1.25,
            'start_latency': start_latency, 'end_latency': end_latency,
            'start_generation': start_generation, 'end_generation': end_generation,
            'peer_requests_rejected': rejected, 'peer_reply_failed': bool(reply_failed),
            'update_requested': bool(requested), 'update_interval_ms': applied * 1.25,
            'update_latency': update_latency,
            'update_command': status(command) if command != 0xff else 'not-observed',
            'update_result': 'timeout' if completion == 0x100 else status(completion),
            'started': bool(started), 'closed': bool(closed)}


def pacing(values):
    (in_sum, in_max, gap_sum, gap_max, rx_events, in_count, gap_count, burst_max,
     nocp_events, nocp_packets, credit_stalls, slot_stalls) = values
    return {
        'rx_events': rx_events, 'rx_burst_max': burst_max,
        'rx_in_event_count': in_count,
        'rx_in_event_mean_us': (in_sum / (24 * in_count)) if in_count else None,
        'rx_in_event_max_us': (in_max / 24) if in_count else None,
        'rx_gap_count': gap_count,
        'rx_gap_mean_us': (gap_sum / (24 * gap_count)) if gap_count else None,
        'rx_gap_max_us': (gap_max / 24) if gap_count else None,
        'tx_nocp_events': nocp_events, 'tx_nocp_packets': nocp_packets,
        'tx_packets_per_nocp': (nocp_packets / nocp_events) if nocp_events else None,
        'tx_credit_stalls': credit_stalls, 'tx_slot_stalls': slot_stalls,
    }


def decode(payload):
    """Decode the result based on the native mode's structure size."""
    if len(payload) == CONTROLLER_BYTES + CREDIT.size:
        elapsed, rescan, first_tx, second_tx, first, second = CREDIT.unpack_from(payload, CONTROLLER_BYTES)
        return {**controller(payload), 'credit': {'first_status': first, 'second_status': second,
                                                  'first_tx_bytes': first_tx, 'second_tx_bytes': second_tx,
                                                  'setup_us': elapsed, 'rescan_us': rescan}}
    if len(payload) == CONTROLLER_BYTES + RESTART.size:
        result = controller(payload, restart=True)
        start, rescan, first, second = RESTART.unpack_from(payload, CONTROLLER_BYTES)
        result['restart'] = {'first_status': first, 'second_status': second,
                             'scan_to_reopen_us': result['bluetooth']['open_us'] - start, 'rescan_us': rescan}
        return result
    if len(payload) == CONTROLLER_BYTES + PERIPHERAL.size:
        return {**controller(payload), 'peripheral': peripheral(PERIPHERAL.unpack_from(payload, CONTROLLER_BYTES))}
    size = CONTROLLER_BYTES + SCAN.size + LINK.size
    measured_size = size + MEASUREMENT.size + 2 * LATENCY.size
    stream_size = measured_size + STREAM.size
    exact_size = stream_size + EXACT.size
    pacing_size = exact_size + PACING.size
    if len(payload) not in (size, measured_size, stream_size, exact_size, pacing_size):
        raise ValueError(f'bluetooth-check result is {len(payload)} bytes. Expected {CONTROLLER_BYTES + RESTART.size}, '
                         f'{CONTROLLER_BYTES + CREDIT.size}, {size}, '
                         f'{measured_size}, {stream_size}, {exact_size}, {pacing_size} or '
                         f'{CONTROLLER_BYTES + PERIPHERAL.size}.')
    reports, found, address_type, done_status = SCAN.unpack_from(payload, CONTROLLER_BYTES)
    if found > 1 or address_type > 1:
        raise ValueError('bluetooth-check scan summary has an invalid field.')
    result = {**controller(payload),
              'scan': {'reports': reports, 'found': bool(found), 'address_type': ADDRESS_TYPES[address_type] if found
                       else None, 'done': status(done_status)},
              'link': link(LINK.unpack_from(payload, CONTROLLER_BYTES + SCAN.size))}
    if len(payload) >= measured_size:
        result['measurement'] = measurement(payload, size)
    if len(payload) >= stream_size:
        result['stream'] = stream(STREAM.unpack_from(payload, measured_size))
    if len(payload) >= exact_size:
        result['exact_interval'] = exact_interval(EXACT.unpack_from(payload, stream_size))
    if len(payload) == pacing_size:
        result['pacing'] = pacing(PACING.unpack_from(payload, exact_size))
    return result


def expected(values):
    if 'credit' in values:
        return {'radio': {'stage': 5, 'failed': False},
                'bluetooth': {'state': 'ready', 'restarts': 0, 'fault': 'none'},
                'reports': {'received': 0},
                'credit': {'first_status': 0x1f, 'second_status': 0, 'first_tx_bytes': 11, 'second_tx_bytes': 23}}
    if 'restart' in values:
        return {'radio': {'stage': 5, 'failed': False},
                'bluetooth': {'state': 'ready', 'restarts': 1, 'fault': 'link', 'fault_detail': 0x200c},
                'restart': {'first_status': 0x1f, 'second_status': 0}}
    if 'peripheral' in values:
        return {'bluetooth': {'state': 'ready'},
                'peripheral': {'advertise_start': 'ok', 'advertise_done': 'ok', 'connected': True,
                               'writes': 1, 'write_matches': 1, 'deferred_reads': 1, 'deferred_writes': 1,
                               'deferred_write_matches': 1, 'notify_ccc': 1, 'indicate_ccc': 2,
                               'notify': 'ok', 'indicate': 'ok', 'disconnect_reason': 0x13, 'error': 'none'}}
    checks = {'bluetooth': {'state': 'ready'}, 'scan': {'found': True, 'done': 'ok'},
              'link': {'connect': 'ok', 'connected': True, 'discover': 'ok', 'read': 'ok', 'read_match': True,
                       'write': 'ok', 'subscribe': 'ok', 'reread': 'ok'}}
    if 'stream' in values:
        stream_bytes = 65536
        commands = (stream_bytes + 243) // 244
        checks['link'].update(notifications=commands, in_order=commands, content_ok=commands, overflow=0)
        checks['stream'] = {'bytes': stream_bytes, 'commands': commands,
                            'command_bytes': stream_bytes, 'command_status': 'ok'}
        checks['measurement'] = {'notification_latency': {'payload_bytes': stream_bytes}}
    return checks


def failures(values):
    stream = values.get('stream')
    if not stream and 'restart' not in values and 'credit' not in values:
        return []
    result = []
    checks = expected(values)
    for group in ('bluetooth', 'scan', 'link', 'stream') if stream else checks:
        for name, want in checks[group].items():
            got = values[group][name]
            if got != want:
                result.append(f'{group}.{name} was {got}, expected {want}.')
    if 'credit' in values:
        scan = values['credit']
        if not 2000000 <= scan['setup_us'] < 5000000 or not 100000 <= scan['rescan_us'] < 7000000:
            result.append('Scan setup or passive rescan fell outside the case deadline bounds.')
        return result
    if 'restart' in values:
        bt, scan = values['bluetooth'], values['restart']
        if not bt['firmware_us'] or not bt['firmware_us'] <= bt['open_us'] < bt['ready_us']:
            result.append('Missing controller setup after restart.')
        if scan['scan_to_reopen_us'] < 1100000 or scan['rescan_us'] < 100000:
            result.append('The 100 ms scans or the one-second restart delay ended early.')
        return result
    if values['measurement']['notification_latency']['payload_bytes'] != stream['bytes']:
        result.append('Notification payload byte count differs from the stream size.')
    if not stream['initial_interval_ms'] or not stream['latest_interval_ms']:
        result.append('Missing initial or current connection interval.')
    if stream['transport']['tx_phy'] not in (1, 2, 3) or stream['transport']['rx_phy'] not in (1, 2, 3):
        result.append('Missing or invalid controller PHY.')
    exact = values.get('exact_interval')
    if exact:
        target = exact['requested_interval_ms']
        if exact['update_requested'] and (exact['update_command'] != 'ok' or exact['update_result'] != 'ok' or
                                          exact['update_interval_ms'] != target or exact['update_latency']):
            result.append(f'The local update did not complete at {target:g} ms with zero peripheral latency.')
        if not exact['started'] or not exact['closed'] or exact['peer_reply_failed']:
            result.append('The stream missed an exact interval setup or disconnection witness.')
        if exact['start_interval_ms'] != target or exact['end_interval_ms'] != target:
            result.append(f'The measured connection interval differed from {target:g} ms.')
        if exact['start_latency'] or exact['end_latency']:
            result.append('The measured connection used nonzero peripheral latency.')
        if exact['start_generation'] != exact['end_generation']:
            result.append('The interval, latency, PHY or data length changed during the stream.')
        transport = stream['transport']
        if (transport['tx_phy'] != 2 or transport['rx_phy'] != 2 or
                transport['current']['tx_octets'] != 251 or transport['current']['rx_octets'] != 251):
            result.append('Both directions require 2M PHY and 251 link-layer octets.')
    return result


def main(argv):
    if len(argv) == 3 and argv[0] == 'case' and argv[1] in CASES:
        payload = case_input(argv[1])
    elif argv[:1] == ['expected'] and len(argv) in (3, 4):
        payload = expected_input(*map(int, argv[1:-1]))
    else:
        raise SystemExit('usage: host.py case {%s} FILE | host.py expected RECEIVED [SENT] FILE' % ','.join(CASES))
    with open(argv[-1], 'wb') as out:
        out.write(payload)


if __name__ == '__main__':
    main(sys.argv[1:])
