#!/usr/bin/env python3
"""Check that the measurement peer answers only its own board run.

The launch epoch in run/bundle/prepared.json distinguishes concurrent runs.
Over loopback, exercise early asks, wrong epochs and the old request without
an epoch. Only the matching ask gets a reply and its board can connect.
Check the entry directory and the result path printed by board.py submit."""
import argparse
import importlib.util
import json
import socket
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

GATE_RUNS = [['--evidence', '{output}']]
ROOT = Path(__file__).resolve().parents[1]


def load_peer():
    spec = importlib.util.spec_from_file_location('lan_peer', ROOT / 'tools/lan_peer.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--evidence', required=True)
    a = p.parse_args()
    out = Path(a.evidence)
    out.mkdir(parents=True, exist_ok=True)
    peer = load_peer()
    entry = out / 'entries' / '1796874369874075216-d9158359'
    (entry / 'run' / 'bundle').mkdir(parents=True, exist_ok=True)
    (entry / 'entry.json').write_text('{}\n')
    prepared = entry / 'run' / 'bundle' / 'prepared.json'
    assert not prepared.exists(), 'the evidence directory must start empty'
    epoch = 0x1d2c3b4a59687706
    assert peer.entry_epoch(str(entry)) is None
    try:
        peer.entry_epoch(str(out))
        raise AssertionError('a directory outside any entry was accepted')
    except ValueError:
        pass

    # Let the kernel reserve each protocol's port until discovery finishes.
    # A free UDP port number can already be in use by a TCP listener.
    local = ('127.0.0.1', 0)
    with (socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp,
          socket.create_server(local, backlog=1) as listener,
          socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as board,
          ThreadPoolExecutor(max_workers=1) as pool):
        udp.bind(local)
        server = pool.submit(peer.discover, udp, listener, peer.now() + 10, str(entry))
        # Discovery closes a connection from a host that has not asked.
        with socket.create_connection(listener.getsockname(), timeout=1) as early:
            assert early.recv(1) == b''
        board.settimeout(0.3)

        def ask(payload):
            board.sendto(payload, udp.getsockname())
            try:
                return board.recvfrom(64)[0]
            except socket.timeout:
                return None

        run = epoch.to_bytes(8, 'little')
        unanswered = {'before the launch is prepared': ask(peer.ASK + run)}
        prepared.write_text(json.dumps({'epoch': epoch}) + '\n')
        unanswered['another run'] = ask(peer.ASK + (epoch + 1).to_bytes(8, 'little'))
        unanswered['no run (the earlier ask)'] = ask(peer.ASK)
        for case, reply in unanswered.items():
            assert reply is None, case
        answer = ask(peer.ASK + run)
        assert answer == peer.ANSWER + run, answer
        # The result path board.py submit --no-wait prints names the same entry.
        assert peer.entry_epoch(str(entry / 'result.json')) == epoch
        with socket.create_connection(listener.getsockname(), timeout=5):
            connection, source, asks = server.result(timeout=10)
            with connection:
                assert source == '127.0.0.1' and asks == 1
    result = {'result': 'passed', 'unanswered': sorted(unanswered), 'answered': 'the ask naming the run'}
    (out / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    print('lan peer pairing: asks for another run, with no run, or before the launch is prepared go unanswered; '
          'the run\'s own ask is answered and its board connects')


if __name__ == '__main__':
    main()
