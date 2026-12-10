#!/usr/bin/env python3
"""Exercise the Wi-Fi UDP peer's wire exchange and result decoder on Linux loopback."""
import importlib.util
from pathlib import Path
import socket
from unittest import mock
from concurrent.futures import ThreadPoolExecutor

GATE_RUNS = [[]]
CHECK_INPUTS = ('apps/wifi-udp-check',)
ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location('wifi_udp_peer', ROOT / 'apps/wifi-udp-check/host.py')
PEER = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(PEER)


def main():
    token = bytes.fromhex('5680955e4de3cfaf')
    request = PEER.payload(token, 0, 2048)
    assert request[:8].hex() == '569daf0939726164'
    with (socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as server,
          socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as board,
          ThreadPoolExecutor() as pool):
        server.bind(('localhost', 0))
        board.settimeout(2)
        board.connect(server.getsockname())
        result = {}
        running = pool.submit(PEER.serve, server, token, 2, result, require_fragmentation=False)
        board.send(bytes(2048))
        board.send(request)
        assert board.recv(2049) == PEER.payload(token, 1, 2048)
        board.send(PEER.payload(token, 2, 8))
        assert board.recv(9) == PEER.payload(token, 3, 8)
        running.result(2)
        assert result['status'] == 'passed'
        assert result['stage'] == 'complete'
        assert result['board_to_peer_bytes'] == result['peer_to_board_bytes'] == 2048
        assert result['peer_reply_to_ack_us'] > 0
    # Linux queued the reply but the board did not acknowledge it. Preserve
    # the completed stages and route MTU for diagnosis.
    sock = mock.Mock()
    sock.recvfrom.return_value = (request, object())
    sock.getsockopt.return_value = 1500
    sock.send.return_value = 2048
    sock.recv.side_effect = TimeoutError
    progress = {}
    try:
        PEER.serve(sock, token, 2, progress)
    except TimeoutError:
        assert progress['stage'] == 'acknowledgment'
        assert progress['board_to_peer_bytes'] == progress['peer_to_board_bytes'] == 2048
        assert progress['peer_mtu'] == 1500
    else:
        raise AssertionError('The missing acknowledgment should time out.')

    valid = PEER.RESULT.pack(0, 2048, 2048, 0, 240, 2400, 240)
    assert PEER.decode(valid)['exchange_us'] == 100
    assert not PEER.failures(PEER.decode(valid))
    assert PEER.failures(PEER.decode(PEER.RESULT.pack(3, 2048, 0, 0, 240, 0, 240)))
    print('Wi-Fi UDP peer paired by nonce, validated complete datagrams in both directions and confirmed the ACK.')


if __name__ == '__main__':
    main()
