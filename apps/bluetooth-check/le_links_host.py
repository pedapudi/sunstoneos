#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Prepare the two board inputs and decode their Bluetooth link witnesses."""

import argparse
from pathlib import Path
import secrets
import struct
import uuid


DUT = struct.Struct('<9I28I4xQ')
PERIPHERAL = struct.Struct('<16I3Q')
RADIO_STATUS = struct.Struct('<4I')
BLUETOOTH_STATUS_BYTES = 216
PERIPHERAL_OFFSET = RADIO_STATUS.size + BLUETOOTH_STATUS_BYTES
PEERS = ('board', 'bluez')
TIMING_FIELDS = ('initial_interval', 'delivered_interval', 'latest_interval', 'request_min', 'request_max')
DUT_FIELDS = ('error', 'peer', 'detail', 'peak', 'overlapping_rounds', 'frames_dropped', 'frames_overflow',
              'le_acl_bytes', 'le_acl_packets')
LINK_FIELDS = ('scan', 'connect', 'discover', 'read', 'write', 'disconnected',
               'initial_interval', 'delivered_interval', 'latest_interval', 'updates',
               'request_min', 'request_max', 'requests', 'matching_bytes')
PERIPHERAL_FIELDS = ('advertise_start', 'advertise_done', 'connected', 'initial_mtu', 'writes', 'write_matches',
                     'deferred_reads', 'deferred_writes', 'deferred_write_matches', 'notify_ccc', 'indicate_ccc',
                     'notify', 'indicate', 'disconnected', 'error', 'updates',
                     'advertise_us', 'connect_us', 'exchange_us')


def decode(payload):
    if len(payload) == PERIPHERAL_OFFSET + PERIPHERAL.size:
        state, fault = struct.unpack_from('<II', payload, RADIO_STATUS.size)
        values = PERIPHERAL.unpack_from(payload, PERIPHERAL_OFFSET)
        return {'peripheral': {'controller_state': state, 'controller_fault': fault,
                               **dict(zip(PERIPHERAL_FIELDS, values, strict=True))}}
    values = DUT.unpack(payload)
    summary = dict(zip(DUT_FIELDS, values[:len(DUT_FIELDS)], strict=True))
    summary['overlap_us'] = values[-1]
    summary['requested_initial_interval_ms'] = 7.5
    summary['links'] = {}
    for index, peer in enumerate(PEERS):
        first = len(DUT_FIELDS) + index * len(LINK_FIELDS)
        link = dict(zip(LINK_FIELDS, values[first:first + len(LINK_FIELDS)], strict=True))
        for field in TIMING_FIELDS:
            interval = link.pop(field)
            link[field + '_ms'] = interval * 1.25 if interval else None
        summary['links'][peer] = link
    return summary


def failures(result):
    peripheral = result.get('peripheral')
    if peripheral is not None:
        expected = dict(controller_state=1, controller_fault=0, advertise_start=0, advertise_done=0,
                        connected=1, writes=1, write_matches=1, disconnected=0x13, error=0)
        return [f'Peripheral {name} was {peripheral[name]}, expected {want}.'
                for name, want in expected.items() if peripheral[name] != want]

    bad = []
    if result['error']:
        bad.append(f"Stage {result['error']} failed for peer {result['peer']}, detail {result['detail']}.")
    if result['peak'] != len(PEERS) or not result['overlap_us'] or result['overlapping_rounds'] != 3:
        bad.append('Both links must stay open through discovery, read and write.')
    if result['frames_dropped'] or result['frames_overflow']:
        bad.append('The controller service dropped Bluetooth frames.')
    if result['le_acl_bytes'] < 27 or not result['le_acl_packets']:
        bad.append('The controller did not report usable LE ACL buffers.')
    for peer, link in result['links'].items():
        for stage in ('scan', 'connect', 'discover', 'read', 'write'):
            if link[stage]:
                bad.append(f'{peer} {stage} ended with status {link[stage]}.')
        if link['matching_bytes'] != 300 or link['disconnected'] not in (0x13, 0x16):
            bad.append(f'{peer} did not return the complete value and disconnect.')
        for field in ('initial_interval_ms', 'delivered_interval_ms', 'latest_interval_ms'):
            if not link[field] or not 7.5 <= link[field] <= 4000:
                bad.append(f'{peer} did not report a valid {field}.')
    return bad


def board_uuid(suffix):
    return uuid.UUID(f'a7b8f017-9229-4da4-a703-469d2617f0{suffix:02x}').bytes[::-1]


def publish(path, payload):
    with path.open('xb') as handle:
        handle.write(payload)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bluez-input', type=Path, required=True)
    parser.add_argument('--board-input', type=Path, required=True)
    parser.add_argument('--dut-input', type=Path, required=True)
    args = parser.parse_args()
    bluez = args.bluez_input.read_bytes()
    if len(bluez) != 96:
        parser.error('the input must come from tools/bluetooth_peer.py')
    nonce, seed = secrets.token_bytes(12), secrets.token_bytes(16)
    board = b''.join(board_uuid(suffix) for suffix in (1, 2, 3)) + seed
    service, readable, bluez_seed, writable = (bluez[i:i + 16] for i in range(0, 64, 16))
    publish(args.board_input, nonce + seed)
    publish(args.dut_input, nonce + board + service + readable + writable + bluez_seed)


if __name__ == '__main__':
    main()
