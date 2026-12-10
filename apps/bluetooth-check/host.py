#!/usr/bin/env python3
"""Host side of bluetooth-check: the 424-byte result that ss_finish returns (apps/bluetooth-check/main.c).

The result is the radio station's status, struct ss_bluetooth_status (include/sunstone_app.h), a summary of the passive
LE scan and a summary of the LE link to the run's peer (tools/bluetooth_peer.py). It holds the controller's versions,
features, supported commands and buffer sizes; per scan the report and responder counts, reports by event type and
address type, responders by report count and an RSSI histogram; and for the link its timings, ATT results and whether
the characteristic's value matched the input. It holds no address, name or value."""
import struct

RADIO = struct.Struct('<4I')
BLUETOOTH = struct.Struct('<4I4B6H8s64s4B7I3Q4I10H7I3Q')
SCAN = struct.Struct('<7I8H5H4H6H3H')
LINK = struct.Struct('<12I4Q')
INPUT_BYTES = 48
STATES = ('starting', 'ready', 'failed')
SCAN_STATES = ('idle', 'running', 'done', 'failed')
LINK_STATES = ('idle', 'connecting', 'connected', 'closing', 'closed', 'failed')
# enum fault and enum scan_fault of apps/os/bluetooth.c, in order.
FAULTS = ('none', 'radio', 'parent', 'clock', 'gate', 'pins', 'reset', 'begin', 'flush', 'wake', 'hci-init',
          'irq-enable', 'gic', 'hci', 'deadline', 'release', 'close-gic', 'close-line', 'close-gate', 'close-pins',
          'close-clock', 'setup', 'link')
SCAN_FAULTS = ('none', 'request', 'refused', 'malformed', 'inquiry', 'timeout', 'closed')
BINS = ('<-90', '-90..-81', '-80..-71', '-70..-61', '-60..-51', '-50..-41', '-40..-31', '>=-30')
EVENT_TYPES = ('ADV_IND', 'ADV_DIRECT_IND', 'ADV_SCAN_IND', 'ADV_NONCONN_IND', 'SCAN_RSP')
ADDRESS_TYPES = ('public', 'random', 'public-identity', 'random-identity')
REPEATS = ('1', '2', '3-4', '5-8', '9-16', '>16')


def scan(values):
    state, fault, status, reports, distinct, overflow, no_rssi, *rest = values
    histogram, events, addresses, repeats = rest[:8], rest[8:13], rest[13:17], rest[17:23]
    multi_type, target_reports, reserved = rest[23:]
    if reserved or state >= len(SCAN_STATES) or fault >= len(SCAN_FAULTS):
        raise ValueError('bluetooth-check scan summary has an invalid field.')
    return {'state': SCAN_STATES[state], 'fault': SCAN_FAULTS[fault], 'status': status, 'reports': reports,
            'distinct': distinct, 'overflow': overflow, 'no_rssi': no_rssi,
            'rssi_dbm': dict(zip(BINS, histogram)), 'event_types': dict(zip(EVENT_TYPES, events)),
            'address_types': dict(zip(ADDRESS_TYPES, addresses)), 'responders_by_reports': dict(zip(REPEATS, repeats)),
            'multi_type_responders': multi_type, 'target_reports': target_reports}


def att(code):
    return {0: 'ok', 0x100: 'unexpected-response', 0x200: 'failed'}.get(code, 'att-error-0x%02x' % code)


def link(values):
    (found, address_type, connected, state, find_error, read_error, start, end, value_handle, value_length,
     value_match, reserved, connect_us, find_us, read_us, close_us) = values
    if reserved or state >= len(LINK_STATES) or address_type > 1:
        raise ValueError('bluetooth-check link summary has an invalid field.')
    return {'found': bool(found), 'address_type': ADDRESS_TYPES[address_type] if found else None, 'connected': bool(connected),
            'state': LINK_STATES[state], 'find': att(find_error), 'read': att(read_error),
            'service_handles': [start, end], 'value_handle': value_handle, 'value_length': value_length,
            'value_match': bool(value_match), 'find_us': find_us, 'read_us': read_us, 'close_us': close_us}


def inputs():
    return []


def decode(payload):
    """The radio status, the Bluetooth status and the scan and link summaries; ValueError if malformed."""
    size = RADIO.size + BLUETOOTH.size + SCAN.size + LINK.size
    if len(payload) != size:
        raise ValueError(f'bluetooth-check result is {len(payload)} bytes, not {size}.')
    stage, failed, done, reserved = RADIO.unpack_from(payload)
    (state, fault, detail, unsolicited, hci_version, lmp_version, address_present, sco_mtu, hci_revision,
     lmp_subversion, manufacturer, acl_mtu, acl_packets, sco_packets, features, commands, pm2_function, pm2_pull,
     pm2_level, reserved1, scan_state, scan_kind, scan_fault, scan_status, scan_reports, scan_repeats,
     scan_unfiltered, firmware_us, open_us,
     ready_us, link_state, link_status, link_reason, link_fault, le_acl_length, le_acl_packets, interval, latency,
     supervision, updates, connected_interval, connected_latency, connected_supervision, reserved2, frames_in, frames_out, frames_dropped, signal_replies, smp_replies, att_served,
     att_unsolicited, connect_us, connected_us, closed_us) = BLUETOOTH.unpack_from(payload, RADIO.size)
    if (reserved or reserved1 or reserved2 or failed > 1 or done != 1 or state not in (1, 2) or
            fault >= len(FAULTS) or link_state >= len(LINK_STATES)):
        raise ValueError('bluetooth-check result has an invalid field.')
    offset = RADIO.size + BLUETOOTH.size
    passive = scan(SCAN.unpack_from(payload, offset))
    passive.update({'repeats_dropped': scan_repeats, 'unfiltered': scan_unfiltered})
    summary = link(LINK.unpack_from(payload, offset + SCAN.size))
    summary['connect_us'] = connected_us - connect_us if connected_us else 0
    summary.update({'hci_status': link_status, 'disconnect_reason': link_reason, 'fault': link_fault,
                    'interval_ms': interval * 1.25, 'latency': latency, 'supervision_ms': supervision * 10,
                    'at_connection': {'interval_ms': connected_interval * 1.25, 'latency': connected_latency,
                                      'supervision_ms': connected_supervision * 10},
                    'updates': updates,
                    'frames_in': frames_in, 'frames_out': frames_out, 'frames_dropped': frames_dropped,
                    'signal_replies': signal_replies, 'smp_replies': smp_replies, 'att_served': att_served,
                    'att_unsolicited': att_unsolicited})
    return {'radio': {'stage': stage, 'failed': bool(failed)},
            'bluetooth': {'state': STATES[state], 'fault': FAULTS[fault], 'fault_detail': detail,
                          'unsolicited': unsolicited, 'hci_version': hci_version, 'hci_revision': hci_revision,
                          'lmp_version': lmp_version, 'lmp_subversion': lmp_subversion,
                          'manufacturer': manufacturer, 'address_present': bool(address_present),
                          'acl_mtu': acl_mtu, 'acl_packets': acl_packets, 'sco_mtu': sco_mtu,
                          'sco_packets': sco_packets, 'le_acl_length': le_acl_length,
                          'le_acl_packets': le_acl_packets, 'features': features.hex(), 'commands': commands.hex(),
                          'le_supported': bool(features[4] & 0x40),
                          'pm2': {'function': pm2_function, 'pull': pm2_pull, 'level': pm2_level},
                          'firmware_us': firmware_us, 'open_us': open_us, 'ready_us': ready_us},
            'le_passive': passive, 'link': summary}


def expected(values):
    return {'bluetooth': {'state': 'ready'}, 'le_passive': {'state': 'done'},
            'link': {'connected': True, 'find': 'ok', 'read': 'ok', 'value_match': True, 'state': 'closed'}}
