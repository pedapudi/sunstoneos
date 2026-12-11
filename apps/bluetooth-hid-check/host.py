#!/usr/bin/env python3
"""Decode the board's pairing, bond reload and HID report counts."""
import struct

HEADER = struct.Struct('<IIi5I2Q')
CENTRAL = struct.Struct('<8IQ')
RESULT_BYTES = HEADER.size + 2 * CENTRAL.size
STAGES = (
    'starting', 'first-scan', 'first-connect', 'first-rendezvous', 'first-pair', 'first-hid', 'first-close',
    'bond-reload', 'second-scan', 'second-connect', 'second-rendezvous', 'second-encrypt', 'second-hid',
    'second-close', 'peripheral-advertise', 'peripheral-exchange', 'peripheral-close', 'complete',
)
ERRORS = ('none', 'timeout', 'controller', 'request', 'protocol', 'disconnect', 'storage')
PHASE_FIELDS = ('connected', 'security', 'restored', 'bonds', 'report_maps', 'keyboard', 'mouse',
                'disconnect_reason', 'elapsed_us')


def inputs():
    return []


def decode(payload):
    if len(payload) != RESULT_BYTES:
        raise ValueError(f'Bluetooth HID result is {len(payload)} bytes, expected {RESULT_BYTES}.')
    (stage, error, detail, loaded, peripheral_connected, peripheral_security, peripheral_bonds,
     protected_writes, elapsed, peripheral_us) = HEADER.unpack_from(payload)
    if stage >= len(STAGES) or error >= len(ERRORS):
        raise ValueError('Bluetooth HID result has an unknown stage or error.')
    first = dict(zip(PHASE_FIELDS, CENTRAL.unpack_from(payload, HEADER.size)))
    second = dict(zip(PHASE_FIELDS, CENTRAL.unpack_from(payload, HEADER.size + CENTRAL.size)))
    return {
        'stage': STAGES[stage], 'error': ERRORS[error], 'detail': detail, 'bond_reloaded': loaded,
        'first_link': first, 'second_link': second, 'elapsed_us': elapsed,
        'peripheral': {
            'connected': peripheral_connected, 'security': peripheral_security, 'bonds': peripheral_bonds,
            'protected_writes': protected_writes, 'elapsed_us': peripheral_us,
        },
    }


def expected(_):
    hid = {'connected': 1, 'security': 1, 'report_maps': 1, 'keyboard': 1, 'mouse': 1, 'disconnect_reason': 0x16}
    return {
        'stage': 'complete', 'error': 'none', 'detail': 0, 'bond_reloaded': 1,
        'first_link': {**hid, 'restored': 0, 'bonds': 1},
        'second_link': {**hid, 'restored': 1, 'bonds': 0},
        'peripheral': {'connected': 1, 'security': 1, 'bonds': 1, 'protected_writes': 1},
    }
