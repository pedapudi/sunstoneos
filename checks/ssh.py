#!/usr/bin/env python3
"""Check the SunstoneOS SSH server on the host (docs/designs/ssh.md section 10).

Builds the engine (network/ssh) with Monocypher and the storage digest under AddressSanitizer and
UndefinedBehaviorSanitizer, runs the primitives' known-answer tests, then serves the engine on a loopback TCP socket
(checks/ssh-linux.c) and drives it with the host's OpenSSH client:

- a shell session through a terminal: help, quoting, line editing, Ctrl-C of a running command, exit with a status;
- exec requests: output, an unknown command's status 127, and 16 MiB through `cat` compared byte for byte;
- a client-initiated key re-exchange every MiB (RekeyLimit) during 16 MiB;
- refusals: a key not in authorized_keys, a line with options, a key removed from the file since the last connection,
  a packet altered on the wire, and a peer that never authenticates within the grace time.

Needs Monocypher (python3 tools/fetch-sources.py monocypher) and OpenSSH's ssh and ssh-keygen."""
import argparse
import hashlib
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import threading
import time

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--monocypher', '{cache}/sources/monocypher-4.0.2', '--output', '{output}']]
ENGINE = ['network/ssh/ssh_transport.c', 'network/ssh/ssh_auth.c', 'network/ssh/ssh_channel.c',
          'network/ssh/ssh_commands.c', 'network/ssh/ssh_crypto.c', 'drivers/storage/storage_digest.c']
CHECK_INPUTS = ['network/ssh', 'drivers/storage/storage_digest.c', 'include/a733_storage_digest.h',
                'checks/ssh-linux.c', 'checks/ssh-kat.c']
SANITIZER_ENV = {**harness.SANITIZER_ENV, 'ASAN_OPTIONS': 'detect_leaks=1'}

failures = []


def check(name, ok, detail=''):
    print(f"{'PASS' if ok else 'FAIL'} {name}" + (f": {detail}" if detail and not ok else ''))
    if not ok:
        failures.append(name)


def build(out, monocypher):
    src = monocypher / 'src'
    flags = ['-std=c11', '-D_GNU_SOURCE', '-Wall', '-Wextra', '-Werror', '-g', '-O1', *harness.SANITIZE,
             f'-I{ROOT / "network/ssh"}', f'-I{ROOT / "include"}', f'-I{src}', f'-I{src / "optional"}']
    lib = [str(src / 'monocypher.c'), str(src / 'optional/monocypher-ed25519.c')]
    for name, main, sources in [('ssh-kat', 'checks/ssh-kat.c', ['network/ssh/ssh_crypto.c',
                                                                    'drivers/storage/storage_digest.c']),
                                ('ssh-linux', 'checks/ssh-linux.c', ENGINE)]:
        subprocess.run([str(harness.CLANG), *flags, str(ROOT / main), *[str(ROOT / s) for s in sources], *lib,
                        '-o', str(out / name)], check=True)


class Server:
    def __init__(self, out, name, keys, *extra):
        self.log = out / f'{name}.log'
        port_file = out / f'{name}.port'
        if port_file.exists():
            port_file.replace(out / f'{name}.port.old')
        self.proc = subprocess.Popen([str(out / 'ssh-linux'), '--port-file', str(port_file), '--authorized-keys',
                                      str(keys), *extra], stderr=self.log.open('w'),
                                     env={**os.environ, **SANITIZER_ENV})
        for _ in range(200):
            if port_file.exists() and port_file.read_text().strip():
                break
            time.sleep(0.02)
        self.port = int(port_file.read_text())

    def stop(self):
        self.proc.terminate()
        self.proc.wait(10)
        return self.log.read_text()


def ssh_args(out, key, port):
    return ['ssh', '-F', '/dev/null', '-o', f'UserKnownHostsFile={out / "known_hosts"}',
            '-o', 'StrictHostKeyChecking=accept-new', '-o', 'IdentitiesOnly=yes', '-o', 'BatchMode=yes',
            '-o', 'WarnWeakCrypto=no', '-o', 'ConnectTimeout=10', '-i', str(key), '-p', str(port), 'board@127.0.0.1']


def run(args, data=b'', timeout=60):
    return subprocess.run(args, input=data, capture_output=True, timeout=timeout)


def shell_session(out, key, port):
    """Types into a terminal session at a human pace: each line waits for the previous prompt."""
    keystrokes = [b'help\r', b'echo "a  b" c\r', b'ecjo\x7f\x7fho edited\r', b'sleep 30\r', b'\x03',
                  b'exit 3\r']
    proc = subprocess.Popen([*ssh_args(out, key, port)[:-1], '-tt', ssh_args(out, key, port)[-1]],
                            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    start = time.monotonic()
    for k in keystrokes:
        time.sleep(0.4)
        proc.stdin.write(k)
        proc.stdin.flush()
    time.sleep(0.4)
    stdout, _ = proc.communicate(timeout=20)
    elapsed = time.monotonic() - start
    text = stdout.decode(errors='replace')
    (out / 'shell.txt').write_text(text)
    check('shell lists the commands', 'cat        copy input to output\r\n' in text)
    check('shell groups quoted words', 'a  b c\r\n' in text)
    check('shell line editing erases with backspace', 'edited\r\n' in text and 'ecjo' in text)
    check('Ctrl-C interrupts a running command', elapsed < 15, f'{elapsed:.1f} s')
    check('exit ends the shell with its status', proc.returncode == 3, str(proc.returncode))


class Tamper:
    """A TCP relay that flips one bit of the client's stream at a given offset, past the key exchange."""
    def __init__(self, port, offset):
        self.listener = socket.create_server(('127.0.0.1', 0))
        self.port = self.listener.getsockname()[1]
        self.target, self.offset = port, offset
        threading.Thread(target=self.serve, daemon=True).start()

    def serve(self):
        client, _ = self.listener.accept()
        server = socket.create_connection(('127.0.0.1', self.target))
        threading.Thread(target=self.pipe, args=(server, client, None), daemon=True).start()
        self.pipe(client, server, self.offset)

    @staticmethod
    def pipe(a, b, offset):
        seen = 0
        try:
            while data := a.recv(65536):
                if offset is not None and seen <= offset < seen + len(data):
                    data = bytearray(data)
                    data[offset - seen] ^= 1
                seen += len(data)
                b.sendall(data)
        except OSError:
            pass
        for s in (a, b):
            try:
                s.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--monocypher', type=Path, default=harness.CACHE / 'sources/monocypher-4.0.2')
    args = parser.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    if not (args.monocypher / 'src/monocypher.c').exists():
        sys.exit(f'Monocypher is missing at {args.monocypher}: run python3 tools/fetch-sources.py monocypher')
    for tool in ('ssh', 'ssh-keygen'):
        if not shutil.which(tool):
            sys.exit(f'{tool} is missing')
    build(out, args.monocypher)
    kat = subprocess.run([str(out / 'ssh-kat')], capture_output=True, text=True, env={**os.environ, **SANITIZER_ENV})
    print(kat.stdout, end='')
    check('known-answer tests', kat.returncode == 0)

    keys = {}
    for name in ('owner', 'stranger'):
        key = out / name
        for p in (key, key.with_suffix('.pub')):
            if p.exists():
                p.replace(out / f'{p.name}.old')
        subprocess.run(['ssh-keygen', '-q', '-t', 'ed25519', '-N', '', '-C', name, '-f', str(key)], check=True)
        keys[name] = key
    owner_line = keys['owner'].with_suffix('.pub').read_text()
    stranger_line = keys['stranger'].with_suffix('.pub').read_text()
    authorized = out / 'authorized_keys'
    authorized.write_text('# test keys\n\n' + f'from="192.0.2.1" {stranger_line}' + owner_line)
    if (out / 'known_hosts').exists():
        (out / 'known_hosts').replace(out / 'known_hosts.old')

    server = Server(out, 'server', authorized)
    try:
        owner = ssh_args(out, keys['owner'], server.port)
        r = run([*owner, 'echo', 'one', 'two'])
        check('exec writes the output', r.returncode == 0 and r.stdout == b'one two\n', repr(r))
        r = run([*owner, 'no-such-command'])
        check('an unknown command exits 127 with a message on standard error',
              r.returncode == 127 and b'no-such-command: unknown command' in r.stderr, repr(r))
        data = os.urandom(16 << 20)
        start = time.monotonic()
        r = run([*owner, 'cat'], data)
        rate = len(data) * 8 / (time.monotonic() - start) / 1e6
        check('16 MiB through cat arrive intact', r.returncode == 0 and r.stdout == data,
              f'{len(r.stdout)} bytes, status {r.returncode}')
        print(f'  cat round trip of 16 MiB: {rate:.0f} Mbit/s with sanitizers')
        r = run([*owner[:-1], '-o', 'RekeyLimit=1M', owner[-1], 'cat'], data)
        check('16 MiB with a key re-exchange every MiB arrive intact', r.returncode == 0 and
              hashlib.sha256(r.stdout).digest() == hashlib.sha256(data).digest(), f'status {r.returncode}')
        shell_session(out, keys['owner'], server.port)

        r = run(ssh_args(out, keys['stranger'], server.port) + ['echo', 'x'])
        check('a key granted only by a line with options is refused', r.returncode == 255, repr(r.returncode))
        authorized.write_text(stranger_line)
        r = run([*owner, 'echo', 'x'])
        check('a key removed from authorized_keys is refused at the next connection', r.returncode == 255)
        r = run(ssh_args(out, keys['stranger'], server.port) + ['echo', 'x'])
        check('a key added to authorized_keys is accepted at the next connection',
              r.returncode == 0 and r.stdout == b'x\n', repr(r))
        authorized.write_text(owner_line)

        relay = Tamper(server.port, 300000)
        r = run([*ssh_args(out, keys['owner'], relay.port)[:-1], '-o', 'StrictHostKeyChecking=no',
                 ssh_args(out, keys['owner'], relay.port)[-1], 'cat'], data[:1 << 20])
        check('an altered packet ends the connection', r.returncode != 0)
    finally:
        log = server.stop()
    check('the altered packet failed authentication', 'disconnect 5: packet authentication failed' in log)
    check('the line with options was reported', 'a line with options grants nothing' in log)
    check('no sanitizer report', 'ERROR: AddressSanitizer' not in log and 'runtime error' not in log)

    grace = Server(out, 'grace', authorized, '--grace-ms', '1000')
    try:
        s = socket.create_connection(('127.0.0.1', grace.port))
        s.sendall(b'SSH-2.0-silent\r\n')
        s.settimeout(10)
        start = time.monotonic()
        try:
            while s.recv(4096):
                pass
        except OSError:
            pass
        waited = time.monotonic() - start
        check('an unauthenticated peer is closed at the grace time', 0.8 < waited < 5, f'{waited:.2f} s')
    finally:
        log = grace.stop()
    check('the grace time was reported', 'login grace time ended' in log)

    print('FAIL' if failures else 'PASS', f'{len(failures)} failed' if failures else 'ssh')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
