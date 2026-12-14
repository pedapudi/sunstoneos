#!/usr/bin/env python3
"""Decode the board's pairing, bond reload and HID report counts."""
import struct

HEADER = struct.Struct('<IIi5I2Q')
CENTRAL = struct.Struct('<8IQ')
RESULT_BYTES = HEADER.size + 2 * CENTRAL.size
SD = struct.Struct('<5Q')
SD_RESULT_BYTES = RESULT_BYTES + SD.size
SD_FIELDS = ('phase', 'file_bytes', 'data_written', 'metadata_written', 'interval_us')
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
    if len(payload) not in (RESULT_BYTES, SD_RESULT_BYTES):
        raise ValueError(f'Bluetooth HID result is {len(payload)} bytes, expected {RESULT_BYTES} or {SD_RESULT_BYTES}.')
    (stage, error, detail, loaded, peripheral_connected, peripheral_security, peripheral_bonds,
     protected_writes, elapsed, peripheral_us) = HEADER.unpack_from(payload)
    if stage >= len(STAGES) or error >= len(ERRORS):
        raise ValueError('Bluetooth HID result has an unknown stage or error.')
    first = dict(zip(PHASE_FIELDS, CENTRAL.unpack_from(payload, HEADER.size)))
    second = dict(zip(PHASE_FIELDS, CENTRAL.unpack_from(payload, HEADER.size + CENTRAL.size)))
    result = {
        'stage': STAGES[stage], 'error': ERRORS[error], 'detail': detail, 'bond_reloaded': loaded,
        'first_link': first, 'second_link': second, 'elapsed_us': elapsed,
        'peripheral': {
            'connected': peripheral_connected, 'security': peripheral_security, 'bonds': peripheral_bonds,
            'protected_writes': protected_writes, 'elapsed_us': peripheral_us,
        },
    }
    if len(payload) == SD_RESULT_BYTES:
        result['sd'] = dict(zip(SD_FIELDS, SD.unpack_from(payload, RESULT_BYTES)))
    return result


def expected(phase=None):
    hid = {'connected': 1, 'security': 1, 'report_maps': 1, 'keyboard': 1, 'mouse': 1, 'disconnect_reason': 0x16}
    if phase in ('pair', 'restore'):
        restore = phase == 'restore'
        inactive = dict.fromkeys(PHASE_FIELDS, 0)
        return {
            'stage': 'complete', 'error': 'none', 'detail': 0, 'bond_reloaded': int(restore),
            'first_link': inactive if restore else {**hid, 'restored': 0, 'bonds': 1},
            'second_link': {**hid, 'restored': 1, 'bonds': 0} if restore else inactive,
            'peripheral': {'connected': 0, 'security': 0, 'bonds': 0, 'protected_writes': 0, 'elapsed_us': 0},
            # The storage service owns the volume and reports no write counts: hid.c leaves both zero.
            'sd': {'phase': 2 if restore else 1, 'file_bytes': 52, 'data_written': 0, 'metadata_written': 0},
        }
    return {
        'stage': 'complete', 'error': 'none', 'detail': 0, 'bond_reloaded': 1,
        'first_link': {**hid, 'restored': 0, 'bonds': 1},
        'second_link': {**hid, 'restored': 1, 'bonds': 0},
        'peripheral': {'connected': 1, 'security': 1, 'bonds': 1, 'protected_writes': 1},
    }


def failures(result):
    phase = None
    if 'sd' in result:
        phase = {1: 'pair', 2: 'restore'}.get(result['sd']['phase'])
        if phase is None:
            return ['Unknown SD bond phase.']

    def compare(actual, wanted, prefix=''):
        errors = []
        for field, value in wanted.items():
            name = prefix + field
            got = actual.get(field)
            if isinstance(value, dict) and isinstance(got, dict):
                errors.extend(compare(got, value, name + '.'))
            elif got != value:
                errors.append(f'{name} was {got!r}, expected {value!r}.')
        return errors

    errors = compare(result, expected(phase))
    if phase and result['sd']['interval_us'] < 7500:
        errors.append('The board did not report a valid connection interval.')
    return errors
