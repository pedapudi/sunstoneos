#!/usr/bin/env python3
"""Host side of bluetooth-check: the 416-byte result that ss_finish returns (apps/bluetooth-check/main.c).

The result is the radio station's status, struct ss_bluetooth_status (include/sunstone_app.h), a summary of the scan
for the run's peer (tools/bluetooth_peer.py) and a summary of the LE link to it. It holds the controller's versions,
features, supported commands and buffer sizes, the host buffers declared for flow control, the session's counts of
advertising reports, L2CAP frames, ATT traffic and returned packets; for the scan, the reports taken and SCAN_DONE's
status; and for the link the connection parameters and ATT_MTU, each GATT operation's status and time, whether the
read value matched (both reads), the notifications' count, order and content, the dropped notifications counted by
the OS and reported in the events, and the second read's status. It holds no address, name or value."""
import struct

RADIO = struct.Struct('<4I')
BLUETOOTH = struct.Struct('<4I4B6H8s64s4B4x3Q6H6I7I4I4I')
SCAN = struct.Struct('<4I')
LINK = struct.Struct('<22I4H7Q')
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
    return []


def decode(payload):
    """The radio status, the Bluetooth status and the scan and link summaries; ValueError if malformed."""
    size = RADIO.size + BLUETOOTH.size + SCAN.size + LINK.size
    if len(payload) != size:
        raise ValueError(f'bluetooth-check result is {len(payload)} bytes, not {size}.')
    stage, failed, done, reserved = RADIO.unpack_from(payload)
    (state, fault, detail, unsolicited, hci_version, lmp_version, address_present, sco_mtu, hci_revision,
     lmp_subversion, manufacturer, acl_mtu, acl_packets, sco_packets, features, commands, pm2_function, pm2_pull,
     pm2_level, reserved1, firmware_us, open_us, ready_us, le_acl_length, le_acl_packets, host_length, host_share,
     host_packets, reserved2, received, filtered, repeated, dropped, unfiltered, queued, connections, frames_in,
     frames_out, frames_dropped, frames_overflow, signal_replies, smp_replies, att_served, att_unexpected,
     notifications, indications, packets_returned, returns_sent, held_max, events_max) = \
        BLUETOOTH.unpack_from(payload, RADIO.size)
    if (reserved or reserved1 or reserved2 or failed > 1 or done != 1 or state not in (1, 2) or
            fault >= len(FAULTS)):
        raise ValueError('bluetooth-check result has an invalid field.')
    offset = RADIO.size + BLUETOOTH.size
    reports, found, address_type, done_status = SCAN.unpack_from(payload, offset)
    if found > 1 or address_type > 1:
        raise ValueError('bluetooth-check scan summary has an invalid field.')
    return {'radio': {'stage': stage, 'failed': bool(failed)},
            'bluetooth': {'state': STATES[state], 'fault': FAULTS[fault], 'fault_detail': detail,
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
            # host_length to packets_held_max stay 0: the controller refuses Host Buffer Size (include/bt_le.h).
            'buffers': {'le_acl_length': le_acl_length, 'le_acl_packets': le_acl_packets},
            'reports': {'received': received, 'filtered': filtered, 'repeated': repeated, 'dropped': dropped,
                        'unfiltered': unfiltered, 'queued': queued},
            'frames': {'connections': connections, 'in': frames_in, 'out': frames_out, 'dropped': frames_dropped,
                       'overflow': frames_overflow, 'signal_replies': signal_replies, 'smp_replies': smp_replies,
                       'att_served': att_served, 'att_unexpected': att_unexpected, 'notifications': notifications,
                       'indications': indications},
            'events_max': events_max,
            'scan': {'reports': reports, 'found': bool(found), 'address_type': ADDRESS_TYPES[address_type] if found
                     else None, 'done': status(done_status)},
            'link': link(LINK.unpack_from(payload, offset + SCAN.size))}


def expected(values):
    return {'bluetooth': {'state': 'ready'}, 'scan': {'found': True, 'done': 'ok'},
            'link': {'connect': 'ok', 'connected': True, 'discover': 'ok', 'read': 'ok', 'read_match': True,
                     'write': 'ok', 'subscribe': 'ok', 'reread': 'ok'}}
