#!/usr/bin/env python3
"""Prepare a private peer input, serve one UDP exchange and decode the board result.

The board reads the prepared file as /input/peer (tools/board.py run --input peer=FILE)."""
import argparse
import json
import math
import os
from pathlib import Path
import secrets
import socket
import struct
import time

TOKEN_BYTES = 8
INPUT_BYTES = 4 + TOKEN_BYTES
PAYLOAD_BYTES = 2048
PEER_PORT = 41731
RESULT = struct.Struct('<4I3Q')
STATUS = ('passed', 'open failed', 'send failed', 'response failed', 'acknowledgment failed', 'close failed')
EXCHANGE_US = 8_000_000
CLOSE_US = 1_000_000

# Linux UAPI, include/uapi/linux/in.h. Python does not export these on every build.
IP_MTU_DISCOVER = 10
IP_PMTUDISC_DONT = 0
IP_MTU = 14


def payload(token, phase, count):
    return bytes(token[i % TOKEN_BYTES] ^ ((i * 29 + i // TOKEN_BYTES + phase * 71) & 255)
                 for i in range(count))


def decode(data):
    if len(data) != RESULT.size:
        raise ValueError('Invalid UDP check result length.')
    status, tx, rx, reserved, open_ticks, exchange_ticks, close_ticks = RESULT.unpack(data)
    if status >= len(STATUS) or reserved or tx > PAYLOAD_BYTES or rx > PAYLOAD_BYTES:
        raise ValueError('Invalid UDP check result fields.')
    return {'status': STATUS[status], 'sent_bytes': tx, 'received_bytes': rx,
            'open_us': open_ticks / 24, 'exchange_us': exchange_ticks / 24, 'close_us': close_ticks / 24}


def failures(result):
    return [] if (result['status'] == 'passed' and
                  result['sent_bytes'] == result['received_bytes'] == PAYLOAD_BYTES and
                  result['open_us'] + result['exchange_us'] <= EXCHANGE_US and
                  result['close_us'] <= CLOSE_US) else ['The board did not complete the fragmented UDP exchange in budget.']


def serve(sock, token, wait, progress, *, require_fragmentation=True):
    progress['stage'] = 'request'
    request = payload(token, 0, PAYLOAD_BYTES)
    until = time.monotonic() + wait
    while (remaining := until - time.monotonic()) > 0:
        sock.settimeout(remaining)
        data, board = sock.recvfrom(PAYLOAD_BYTES + 1)
        received = time.monotonic_ns()
        if data[:TOKEN_BYTES] == request[:TOKEN_BYTES]:
            if data != request:
                raise ValueError('Board datagram differs from its expected payload.')
            break
    else:
        raise TimeoutError('No board datagram arrived before the peer deadline.')
    progress.update(stage='route', board_to_peer_bytes=len(data))
    sock.connect(board)
    mtu = sock.getsockopt(socket.IPPROTO_IP, IP_MTU)
    progress['peer_mtu'] = mtu
    if require_fragmentation and mtu >= PAYLOAD_BYTES + 20 + 8:
        raise ValueError('The peer route MTU does not require IPv4 fragmentation.')
    progress['stage'] = 'reply'
    sock.settimeout(EXCHANGE_US / 1_000_000)
    start = time.monotonic_ns()
    progress['peer_processing_us'] = (start - received) / 1000
    sent = sock.send(payload(token, 1, PAYLOAD_BYTES))
    if sent != PAYLOAD_BYTES:
        raise ValueError('Linux did not send the complete reply datagram.')
    progress.update(stage='acknowledgment', peer_to_board_bytes=sent)
    ack = sock.recv(TOKEN_BYTES + 1)
    ack_at = time.monotonic_ns()
    if ack != payload(token, 2, TOKEN_BYTES):
        raise ValueError('Board acknowledgment differs from its expected payload.')
    progress.update(stage='confirmation', peer_reply_to_ack_us=(ack_at - start) / 1000)
    if sock.send(payload(token, 3, TOKEN_BYTES)) != TOKEN_BYTES:
        raise ValueError('Linux did not send the complete confirmation.')
    progress.update(status='passed', stage='complete')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    actions = parser.add_subparsers(dest='action', required=True)
    prepare = actions.add_parser('prepare', help='read the LAN IPv4 address from SUNSTONE_LAN_PEER')
    prepare.add_argument('input', type=Path)
    peer = actions.add_parser('serve', help='bind to the IPv4 address in the opaque input')
    peer.add_argument('input', type=Path)
    peer.add_argument('--wait', type=float, required=True, help='seconds to wait for the queued board')
    peer.add_argument('--out', type=Path, required=True)
    args = parser.parse_args()
    if args.action == 'prepare':
        try:
            address = socket.inet_pton(socket.AF_INET, os.environ.get('SUNSTONE_LAN_PEER', ''))
        except OSError:
            parser.error('SUNSTONE_LAN_PEER must contain this Linux peer’s IPv4 address.')
        fd = os.open(args.input, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600)
        with os.fdopen(fd, 'wb') as stream:
            stream.write(address + secrets.token_bytes(TOKEN_BYTES))
        return 0
    if not math.isfinite(args.wait) or args.wait <= 0:
        parser.error('--wait must be finite and positive.')
    source = args.input.read_bytes()
    if len(source) != INPUT_BYTES:
        parser.error('Invalid peer input length.')
    result = {'status': 'failed', 'stage': 'bind'}
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
            sock.setsockopt(socket.IPPROTO_IP, IP_MTU_DISCOVER, IP_PMTUDISC_DONT)
            sock.bind((socket.inet_ntop(socket.AF_INET, source[:4]), PEER_PORT))
            serve(sock, source[4:], args.wait, result)
    except TimeoutError:
        result['error'] = 'A peer receive timed out.'
    except OSError as error:
        result.update(error='Peer socket operation failed.', errno=error.errno)
    except ValueError as error:
        result['error'] = str(error)
    args.out.write_text(json.dumps(result, indent=2) + '\n')
    return result['status'] != 'passed'


if __name__ == '__main__':
    raise SystemExit(main())
