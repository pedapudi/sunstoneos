#!/usr/bin/env python3
"""Log in to a board's SSH server over Wi-Fi for one queued ssh-shell run (docs/designs/ssh.md, stage 2).

Submit the run with `board.py submit ... --no-wait`, its session input the public half of KEY (the board's
authorized_keys), then start this tool with --entry set to the entry ID and wait with `board.py watch ID`. The board's
SSH service broadcasts an announce each second while no connection is open (include/sunstone_ssh.h struct ss_ssh
announce): SS_SSH_ANNOUNCE_MAGIC, the run's session epoch (8 bytes), the SSH port (2 bytes) and the host key's Ed25519
public key (32 bytes), integers little-endian. The tool takes the first announce that names its entry's epoch, which the
runner writes to the entry's run/bundle/prepared.json before the board starts (tools/lan_peer.py entry_epoch), so it
never logs in to another run's board. It pins the announced host key under an alias, so OpenSSH checks the key strictly
and no address reaches known_hosts. Then:

1. a shell session through a terminal at a human pace: help, echo with a quoted argument, uptime, exit 3;
2. exec requests: echo (status 0 and its output, with the negotiated key exchange read from ssh -v), an unknown command
   (status 127), exit 5 (status 5), each timed from the ssh process's start to its exit, which includes the TCP
   connection, key exchange and authentication;
3. 1 MiB of random bytes through cat, compared byte for byte.

The output holds results, counts and durations only: no address, name or MAC. The board's address is replaced in any
text the tool keeps.
"""
import argparse
import base64
import json
import os
import re
import select
import socket
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from lan_peer import entry_epoch  # noqa: E402

PORT = 41731  # apps/ssh-shell/main.c ANNOUNCE_PORT
MAGIC = b'sunstone-ssh'
ANNOUNCE_BYTES = len(MAGIC) + 8 + 2 + 32
ALIAS = 'sunstone-board'
CAT_BYTES = 1 << 20


def discover(entry, wait_s):
    """The board's address, SSH port and host key from the first announce naming entry's epoch."""
    udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    udp.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    udp.bind(('', PORT))
    start = time.monotonic()
    other = 0
    try:
        while time.monotonic() - start < wait_s:
            ready, _, _ = select.select([udp], [], [], max(0.0, wait_s - (time.monotonic() - start)))
            if not ready:
                break
            data, source = udp.recvfrom(2048)
            if len(data) != ANNOUNCE_BYTES or not data.startswith(MAGIC) or source[0] == '0.0.0.0':
                continue
            run = int.from_bytes(data[len(MAGIC):len(MAGIC) + 8], 'little')
            if run != entry_epoch(entry):
                other += 1
                continue
            port = int.from_bytes(data[len(MAGIC) + 8:len(MAGIC) + 10], 'little')
            return source[0], port, data[len(MAGIC) + 10:], time.monotonic() - start, other
        raise TimeoutError('no announce named the run within %.0f s (%d named another)' % (wait_s, other))
    finally:
        udp.close()


def host_key_line(key):
    def string(b):
        return len(b).to_bytes(4, 'big') + b
    return '%s ssh-ed25519 %s\n' % (ALIAS, base64.b64encode(string(b'ssh-ed25519') + string(key)).decode())


class Board:
    def __init__(self, address, port, key, known_hosts):
        self.address = address
        self.base = ['ssh', '-F', '/dev/null', '-o', 'UserKnownHostsFile=' + str(known_hosts),
                     '-o', 'StrictHostKeyChecking=yes', '-o', 'HostKeyAlias=' + ALIAS, '-o', 'IdentitiesOnly=yes',
                     '-o', 'BatchMode=yes', '-o', 'WarnWeakCrypto=no', '-o', 'ConnectTimeout=10',
                     '-i', str(key), '-p', str(port), 'board@' + address]

    def clean(self, data):
        text = data.decode(errors='replace') if isinstance(data, bytes) else data
        return text.replace(self.address, '<board>')

    def run(self, command, data=b'', timeout=30, verbose=False):
        start = time.monotonic()
        r = subprocess.run([*self.base[:-1], *(['-v'] if verbose else []), self.base[-1], *command], input=data,
                           capture_output=True, timeout=timeout)
        return r, time.monotonic() - start

    def shell(self):
        keystrokes = [b'help\r', b'echo "a  b" c\r', b'uptime\r', b'exit 3\r']
        start = time.monotonic()
        proc = subprocess.Popen([*self.base[:-1], '-tt', self.base[-1]], stdin=subprocess.PIPE,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        for k in keystrokes:
            time.sleep(0.4)
            proc.stdin.write(k)
            proc.stdin.flush()
        stdout, stderr = proc.communicate(timeout=20)
        return proc.returncode, self.clean(stdout), self.clean(stderr), time.monotonic() - start


def serve(entry, key, wait_s, result):
    def check(name, ok, detail=''):
        result['checks'].append({'name': name, 'passed': bool(ok), 'detail': detail})

    address, port, host_key, waited, other = discover(entry, wait_s)
    result.update(announce_wait_s=round(waited, 3), announces_for_other_runs=other, ssh_port=port)
    known_hosts = Path(key).parent / 'known_hosts'
    known_hosts.write_text(host_key_line(host_key))
    board = Board(address, port, key, known_hosts)
    try:
        tests(board, check, result)
    except (OSError, subprocess.TimeoutExpired) as error:
        result['error'] = board.clean(type(error).__name__ + ': ' + str(error))


def tests(board, check, result):
    code, out, err, took = board.shell()
    result['shell'] = {'status': code, 'seconds': round(took, 3), 'output': out, 'stderr': err}
    check('shell lists the commands', 'uptime     time since the board started\r\n' in out)
    check('shell groups quoted words', 'a  b c\r\n' in out)
    up = re.search(r'up (\d+) s\r\n', out)
    check('shell reports the uptime', up is not None)
    result['board_uptime_s'] = int(up.group(1)) if up else None
    check('exit ends the shell with its status', code == 3, str(code))

    exec_times = []
    r, took = board.run(['echo', 'one', 'two'], verbose=True)
    exec_times.append(took)
    check('exec echo exits 0 with its output', r.returncode == 0 and r.stdout == b'one two\n',
          '%d %r' % (r.returncode, board.clean(r.stdout)))
    kex = re.search(rb'kex: algorithm: (\S+)', r.stderr)
    result['kex'] = kex.group(1).decode() if kex else None
    check('the key exchange is mlkem768x25519-sha256', result['kex'] == 'mlkem768x25519-sha256', str(result['kex']))
    r, took = board.run(['no-such-command'])
    exec_times.append(took)
    check('an unknown command exits 127', r.returncode == 127 and b'no-such-command: unknown command' in r.stderr,
          '%d %r' % (r.returncode, board.clean(r.stderr)))
    r, took = board.run(['exit', '5'])
    exec_times.append(took)
    check('exec exit 5 exits 5', r.returncode == 5, str(r.returncode))
    result['exec_seconds'] = [round(t, 3) for t in exec_times]

    data = os.urandom(CAT_BYTES)
    r, took = board.run(['cat'], data, timeout=60)
    check('1 MiB through cat arrives intact', r.returncode == 0 and r.stdout == data,
          '%d, %d bytes back' % (r.returncode, len(r.stdout)))
    result['cat_seconds'] = round(took, 3)
    result['cat_mbit_s'] = round(len(data) * 8 / took / 1e6, 2)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--entry', required=True, help="the run's board queue entry ID or a path inside it")
    p.add_argument('--key', required=True, help='the Ed25519 private key whose public half the session carries')
    p.add_argument('--out', required=True, help='JSON file for the results')
    p.add_argument('--wait', type=float, default=900, help='seconds to wait for the announce')
    a = p.parse_args()
    entry_epoch(a.entry)  # refuses an entry that is not in the queue before waiting
    result = {'checks': []}
    try:
        serve(a.entry, a.key, a.wait, result)
    except (OSError, TimeoutError) as error:
        result['error'] = type(error).__name__ + ': ' + str(error)
    result['passed'] = 'error' not in result and len(result['checks']) == 9 and \
        all(c['passed'] for c in result['checks'])
    tmp = a.out + '.part'
    with open(tmp, 'w') as f:
        json.dump(result, f, indent=2)
        f.write('\n')
    os.replace(tmp, a.out)
    print(json.dumps({k: v for k, v in result.items() if k != 'shell'}, indent=2))
    return 0 if result.get('passed') else 1


if __name__ == '__main__':
    sys.exit(main())
