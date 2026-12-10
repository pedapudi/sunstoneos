#!/usr/bin/env python3
"""The local measurement peer (tools/lan_peer.py) answers only the board of its own run. Two boards run at once, and a
peer waits through other workers' runs before its own; on 2026-12-09 two runs on port 3-1 (entries 20fd1a28 and
19a06a2d) found another worker's peer by broadcast and stalled. The board's ask names its run by the session epoch the
runner draws at launch and writes to the entry's run/bundle/prepared.json; the peer answers an ask only when it names
the epoch of the entry it was started for.

On loopback, on a free port rather than the peer's own (a peer serving a board on this host keeps it): an ask naming
another run, the earlier 18-byte ask with no run, and an ask before the runner has prepared the launch all go
unanswered; the ask naming the run is answered with ANSWER and the same 8 bytes, and the asking board's connection is
the one discovery returns. The entry is named by its directory and by the result path board.py submit prints."""
import argparse
import importlib.util
import json
import socket
import threading
from pathlib import Path

GATE_RUNS = [['--evidence', '{output}']]
ROOT = Path(__file__).resolve().parents[1]


def load_peer():
    spec = importlib.util.spec_from_file_location('lan_peer', ROOT / 'tools/lan_peer.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.bind(('127.0.0.1', 0))
        return s.getsockname()[1]


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--evidence', required=True)
    a = p.parse_args()
    out = Path(a.evidence)
    out.mkdir(parents=True, exist_ok=True)
    peer = load_peer()
    peer.PORT = free_port()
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

    found = {}
    server = threading.Thread(target=lambda: found.update(zip(('connection', 'board', 'asks'),
                                                             peer.discover(peer.now() + 10, str(entry)))))
    server.start()
    # The peer binds UDP, then TCP; a connection from a host that has not asked is closed and discovery goes on.
    for _ in range(100):
        try:
            socket.create_connection(('127.0.0.1', peer.PORT), timeout=1).close()
            break
        except ConnectionRefusedError:
            server.join(0.05)
    board = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    board.settimeout(0.3)

    def ask(payload):
        board.sendto(payload, ('127.0.0.1', peer.PORT))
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
    with socket.create_connection(('127.0.0.1', peer.PORT), timeout=5):
        server.join(10)
    assert not server.is_alive() and found['board'] == '127.0.0.1' and found['asks'] == 1
    found['connection'].close()
    board.close()
    result = {'result': 'passed', 'unanswered': sorted(unanswered), 'answered': 'the ask naming the run'}
    (out / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    print('lan peer pairing: asks for another run, with no run, or before the launch is prepared go unanswered; '
          'the run\'s own ask is answered and its board connects')


if __name__ == '__main__':
    main()
