#!/usr/bin/env python3
"""Host side of bluetooth-check: the 152-byte result that ss_finish returns (apps/bluetooth-check/main.c).

The result is the radio station's status followed by struct ss_bluetooth_status (include/sunstone_app.h). It holds the
controller's versions, features, supported commands and buffer sizes; the controller's address is reported only as
present or absent."""
import struct

RADIO = struct.Struct('<4I')
BLUETOOTH = struct.Struct('<4I4B6H8s64s4BI3Q')
INPUT_BYTES = 0
STATES = ('starting', 'ready', 'failed')
# enum fault of apps/os/bluetooth.c, in order.
FAULTS = ('none', 'radio', 'parent', 'clock', 'gate', 'pins', 'reset', 'begin', 'flush', 'wake', 'hci-init',
          'irq-enable', 'gic', 'hci', 'deadline', 'release', 'close-gic', 'close-line', 'close-gate', 'close-pins',
          'close-clock')


def inputs():
    return []


def decode(payload):
    """The radio status and the Bluetooth status as a dictionary; ValueError if malformed."""
    if len(payload) != RADIO.size + BLUETOOTH.size:
        raise ValueError(f'bluetooth-check result is {len(payload)} bytes, not {RADIO.size + BLUETOOTH.size}.')
    stage, failed, done, reserved = RADIO.unpack_from(payload)
    (state, fault, detail, unsolicited, hci_version, lmp_version, address_present, sco_mtu, hci_revision,
     lmp_subversion, manufacturer, acl_mtu, acl_packets, sco_packets, features, commands, pm2_function, pm2_pull,
     pm2_level, reserved1, reserved2, firmware_us, open_us, ready_us) = BLUETOOTH.unpack_from(payload, RADIO.size)
    if reserved or reserved1 or reserved2 or failed > 1 or done != 1 or state not in (1, 2) or fault >= len(FAULTS):
        raise ValueError('bluetooth-check result has an invalid field.')
    return {'radio': {'stage': stage, 'failed': bool(failed)},
            'bluetooth': {'state': STATES[state], 'fault': FAULTS[fault], 'fault_detail': detail,
                          'unsolicited': unsolicited, 'hci_version': hci_version, 'hci_revision': hci_revision,
                          'lmp_version': lmp_version, 'lmp_subversion': lmp_subversion,
                          'manufacturer': manufacturer, 'address_present': bool(address_present),
                          'acl_mtu': acl_mtu, 'acl_packets': acl_packets, 'sco_mtu': sco_mtu,
                          'sco_packets': sco_packets, 'features': features.hex(), 'commands': commands.hex(),
                          'le_supported': bool(features[4] & 0x40),
                          'pm2': {'function': pm2_function, 'pull': pm2_pull, 'level': pm2_level},
                          'firmware_us': firmware_us, 'open_us': open_us, 'ready_us': ready_us}}


def expected(values):
    return {'bluetooth': {'state': 'ready'}}
