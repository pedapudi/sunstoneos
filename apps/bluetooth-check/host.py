#!/usr/bin/env python3
"""Host side of bluetooth-check: the 264-byte result that ss_finish returns (apps/bluetooth-check/main.c).

The result is the radio station's status, struct ss_bluetooth_status (include/sunstone_app.h), and one summary for the
inquiry and one for the passive LE scan. It holds the controller's versions, features, supported commands and buffer
sizes, and per scan the report and responder counts and an RSSI histogram; it holds no address or name."""
import struct

RADIO = struct.Struct('<4I')
BLUETOOTH = struct.Struct('<4I4B6H8s64s4B5I3Q')
SCAN = struct.Struct('<7I8HI')
INPUT_BYTES = 0
STATES = ('starting', 'ready', 'failed')
SCAN_STATES = ('idle', 'running', 'done', 'failed')
# enum fault and enum scan_fault of apps/os/bluetooth.c, in order.
FAULTS = ('none', 'radio', 'parent', 'clock', 'gate', 'pins', 'reset', 'begin', 'flush', 'wake', 'hci-init',
          'irq-enable', 'gic', 'hci', 'deadline', 'release', 'close-gic', 'close-line', 'close-gate', 'close-pins',
          'close-clock')
SCAN_FAULTS = ('none', 'request', 'refused', 'malformed', 'inquiry', 'timeout', 'closed')
BINS = ('<-90', '-90..-81', '-80..-71', '-70..-61', '-60..-51', '-50..-41', '-40..-31', '>=-30')


def scan(values):
    state, fault, status, reports, distinct, overflow, no_rssi, *rest = values
    histogram, reserved = rest[:8], rest[8]
    if reserved or state >= len(SCAN_STATES) or fault >= len(SCAN_FAULTS):
        raise ValueError('bluetooth-check scan summary has an invalid field.')
    return {'state': SCAN_STATES[state], 'fault': SCAN_FAULTS[fault], 'status': status, 'reports': reports,
            'distinct': distinct, 'overflow': overflow, 'no_rssi': no_rssi,
            'rssi_dbm': dict(zip(BINS, histogram))}


def inputs():
    return []


def decode(payload):
    """The radio status, the Bluetooth status and the two scan summaries; ValueError if malformed."""
    size = RADIO.size + BLUETOOTH.size + 2 * SCAN.size
    if len(payload) != size:
        raise ValueError(f'bluetooth-check result is {len(payload)} bytes, not {size}.')
    stage, failed, done, reserved = RADIO.unpack_from(payload)
    (state, fault, detail, unsolicited, hci_version, lmp_version, address_present, sco_mtu, hci_revision,
     lmp_subversion, manufacturer, acl_mtu, acl_packets, sco_packets, features, commands, pm2_function, pm2_pull,
     pm2_level, reserved1, scan_state, scan_kind, scan_fault, scan_status, scan_reports, firmware_us, open_us,
     ready_us) = BLUETOOTH.unpack_from(payload, RADIO.size)
    if reserved or reserved1 or failed > 1 or done != 1 or state not in (1, 2) or fault >= len(FAULTS):
        raise ValueError('bluetooth-check result has an invalid field.')
    offset = RADIO.size + BLUETOOTH.size
    scans = [scan(SCAN.unpack_from(payload, offset + i * SCAN.size)) for i in range(2)]
    return {'radio': {'stage': stage, 'failed': bool(failed)},
            'bluetooth': {'state': STATES[state], 'fault': FAULTS[fault], 'fault_detail': detail,
                          'unsolicited': unsolicited, 'hci_version': hci_version, 'hci_revision': hci_revision,
                          'lmp_version': lmp_version, 'lmp_subversion': lmp_subversion,
                          'manufacturer': manufacturer, 'address_present': bool(address_present),
                          'acl_mtu': acl_mtu, 'acl_packets': acl_packets, 'sco_mtu': sco_mtu,
                          'sco_packets': sco_packets, 'features': features.hex(), 'commands': commands.hex(),
                          'le_supported': bool(features[4] & 0x40),
                          'pm2': {'function': pm2_function, 'pull': pm2_pull, 'level': pm2_level},
                          'firmware_us': firmware_us, 'open_us': open_us, 'ready_us': ready_us},
            'inquiry': scans[0], 'le_passive': scans[1]}


def expected(values):
    return {'bluetooth': {'state': 'ready'}, 'inquiry': {'state': 'done'}, 'le_passive': {'state': 'done'}}
