#!/usr/bin/env python3
"""Check the SunstoneOS SSH server on the host (docs/designs/ssh.md section 10).

Builds the engine (network/ssh) with Monocypher and the storage digest under AddressSanitizer and
UndefinedBehaviorSanitizer, runs the primitives' known-answer tests, then serves the engine on a loopback TCP socket
(checks/ssh-linux.c) and drives it with the host's OpenSSH client:

- a shell session through a terminal: help, quoting, line editing, Ctrl-C of a running command, exit with a status;
- the key exchange: mlkem768x25519-sha256 negotiated with OpenSSH's defaults, curve25519-sha256 with a client that
  offers only it, and the engine's ML-KEM-768 encapsulation decapsulated by OpenSSL;
- exec requests: output, an unknown command's status 127, and 16 MiB through `cat` compared byte for byte;
- a client-initiated key re-exchange every MiB (RekeyLimit) during 16 MiB;
- SFTP with OpenSSH's sftp and scp: directories, upload and download of 20 MB, rename, removal, replacing an existing
  file with a shorter and a longer one; and, from a client in this script speaking SFTP version 3 directly, the
  original's tail kept after a partial overwrite, the original kept when a connection ends mid-write, a write away
  from the file's end refused, and ".." stopping at the served root;
- refusals: a key not in authorized_keys, a line with options, a key removed from the file since the last connection,
  a packet altered on the wire, and a peer that never authenticates within the grace time.

Needs Monocypher (python3 tools/fetch-sources.py monocypher) and OpenSSH's ssh and ssh-keygen."""
import argparse
import hashlib
import struct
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
ENGINE = ['network/ssh/ssh_drbg.c', 'network/ssh/ssh_transport.c', 'network/ssh/ssh_auth.c', 'network/ssh/ssh_channel.c',
          'network/ssh/ssh_commands.c', 'network/ssh/ssh_crypto.c', 'network/ssh/ssh_sftp.c',
          'network/ssh/ssh_mlkem.c', 'drivers/storage/storage_digest.c']
CHECK_INPUTS = ['network/ssh', 'third_party/libcrux-mlkem768', 'drivers/storage/storage_digest.c', 'include/a733_storage_digest.h',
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
             f'-I{ROOT / "network/ssh"}', f'-I{ROOT / "include"}', f'-I{ROOT / "third_party/libcrux-mlkem768"}',
             f'-I{src}', f'-I{src / "optional"}']
    lib = [str(src / 'monocypher.c'), str(src / 'optional/monocypher-ed25519.c')]
    for name, main, sources in [('ssh-kat', 'checks/ssh-kat.c', ['network/ssh/ssh_crypto.c',
                                                                    'network/ssh/ssh_drbg.c',
                                                                    'network/ssh/ssh_mlkem.c',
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


class Sftp:
    """A minimal SFTP version 3 client over `ssh -s ... sftp`, for requests OpenSSH's clients never make."""
    def __init__(self, args):
        self.proc = subprocess.Popen([*args[:-1], '-s', args[-1], 'sftp'], stdin=subprocess.PIPE,
                                     stdout=subprocess.PIPE)
        self.id = 0
        self.send(1, struct.pack('>I', 3), with_id=False)
        assert self.recv()[0] == 2

    def send(self, kind, body, with_id=True):
        if with_id:
            self.id += 1
            body = struct.pack('>I', self.id) + body
        self.proc.stdin.write(struct.pack('>IB', len(body) + 1, kind) + body)
        self.proc.stdin.flush()

    def recv(self):
        n = struct.unpack('>I', self.proc.stdout.read(4))[0]
        msg = self.proc.stdout.read(n)
        return msg[0], msg[5:]

    @staticmethod
    def string(b):
        return struct.pack('>I', len(b)) + b

    def request(self, kind, body):
        self.send(kind, body)
        return self.recv()

    def status(self, kind, body):
        t, rest = self.request(kind, body)
        return struct.unpack('>I', rest[:4])[0] if t == 101 else None

    def open(self, path, flags):
        t, rest = self.request(3, self.string(path) + struct.pack('>II', flags, 0))
        return rest[4:8] if t == 102 else None

    def write(self, handle, offset, data):
        return self.status(6, self.string(handle) + struct.pack('>Q', offset) + self.string(data))

    def close(self, handle):
        return self.status(4, self.string(handle))

    def end(self):
        self.proc.stdin.close()
        self.proc.wait(10)


def sftp_tests(out, key, port, root):
    args = ssh_args(out, key, port)
    batch = out / 'sftp-batch'
    upload = out / 'upload.bin'
    upload.write_bytes(os.urandom(20_000_000))
    down = out / 'download.bin'
    if down.exists():
        down.replace(out / 'download.bin.old')
    batch.write_text(f'mkdir d\ncd d\nput {upload} up.bin\nls -l\nget up.bin {down}\nrename up.bin moved.bin\n'
                     'ls\nrm moved.bin\ncd ..\nrmdir d\n')
    sftp = ['sftp', *['-P' if a == '-p' else a for a in args[1:-1]], '-b', str(batch), args[-1]]
    r = run(sftp)
    listing = r.stdout.decode(errors='replace')
    check('sftp makes a directory, uploads, lists, downloads, renames and removes', r.returncode == 0 and
          down.read_bytes() == upload.read_bytes() and ' 20000000 up.bin' in listing and 'moved.bin' in listing and
          not any(root.iterdir()), listing[-400:] + r.stderr.decode(errors='replace')[-400:])
    scp = ['scp', *['-P' if a == '-p' else a for a in args[1:-1]]]
    short = out / 'short.bin'
    short.write_bytes(upload.read_bytes()[:1000])
    target = f'{args[-1]}:/f.bin'
    ok = []
    for src in (upload, short, upload):
        r = run([*scp, str(src), target])
        ok.append(r.returncode == 0 and (root / 'f.bin').read_bytes() == src.read_bytes() and r.stderr == b'')
    check('scp replaces a file with a shorter and then a longer one', all(ok), str(ok))
    r = run([*scp, target, str(down)])
    check('scp downloads', r.returncode == 0 and down.read_bytes() == upload.read_bytes())

    (root / 'tail.bin').write_bytes(b'0123456789')
    c = Sftp(args)
    h = c.open(b'/tail.bin', 2)
    w = c.write(h, 0, b'abc')
    check('a partial overwrite keeps the original tail',
          w == 0 and c.close(h) == 0 and (root / 'tail.bin').read_bytes() == b'abc3456789')
    h = c.open(b'/tail.bin', 2)
    check('a write away from the end of the new file is refused as unsupported', c.write(h, 5, b'x') == 8)
    c.close(h)
    h = c.open(b'/../../tail.bin', 1)
    check('".." stops at the served root', h is not None)
    c.close(h)
    h = c.open(b'/tail.bin', 2)
    c.write(h, 0, b'zz')
    c.end()
    time.sleep(0.3)
    check('a connection that ends mid-write leaves the original and no partial file',
          (root / 'tail.bin').read_bytes() == b'abc3456789' and sorted(p.name for p in root.iterdir()) ==
          ['f.bin', 'tail.bin'], str(sorted(p.name for p in root.iterdir())))
    for name in ('f.bin', 'tail.bin'):
        (root / name).replace(out / f'{name}.served')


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


def mlkem_against_openssl(out):
    """The engine's ML-KEM-768 encapsulation, decapsulated by OpenSSL (an independent FIPS 203 implementation): the
    shared secrets agree for fresh keys, and an encapsulation key with a coefficient at or above q is refused."""
    listed = subprocess.run(['openssl', 'list', '-kem-algorithms'], capture_output=True, text=True).stdout
    if 'ML-KEM-768' not in listed:
        check('OpenSSL offers ML-KEM-768 for the cross-check', False, 'OpenSSL 3.5 or later is needed')
        return
    agreed = 0
    for i in range(4):
        key, ek, rnd, enc, ct, ss = (out / f'mlkem-{i}.{x}' for x in ('pem', 'ek', 'rnd', 'enc', 'ct', 'ss'))
        subprocess.run(['openssl', 'genpkey', '-algorithm', 'ML-KEM-768', '-out', str(key)], check=True)
        spki = subprocess.run(['openssl', 'pkey', '-in', str(key), '-pubout', '-outform', 'DER'], check=True,
                              capture_output=True).stdout
        ek.write_bytes(spki[-1184:])    # the SubjectPublicKeyInfo ends with the raw encapsulation key
        rnd.write_bytes(os.urandom(32))
        r = subprocess.run([str(out / 'ssh-kat'), '--mlkem', str(ek), str(rnd), str(enc)],
                           env={**os.environ, **SANITIZER_ENV})
        if r.returncode:
            break
        data = enc.read_bytes()
        ct.write_bytes(data[:1088])
        subprocess.run(['openssl', 'pkeyutl', '-decap', '-inkey', str(key), '-in', str(ct), '-secret', str(ss)],
                       check=True, capture_output=True)
        agreed += ss.read_bytes() == data[1088:]
    check('ML-KEM-768 encapsulation agrees with OpenSSL decapsulation for 4 keys', agreed == 4, f'{agreed} of 4')
    bad = bytearray((out / 'mlkem-0.ek').read_bytes())
    bad[0], bad[1] = 0xff, bad[1] | 0x0f    # the first 12-bit coefficient becomes 4095, above q = 3329
    (out / 'mlkem-bad.ek').write_bytes(bytes(bad))
    r = subprocess.run([str(out / 'ssh-kat'), '--mlkem', str(out / 'mlkem-bad.ek'), str(out / 'mlkem-0.rnd'),
                        str(out / 'mlkem-bad.enc')], env={**os.environ, **SANITIZER_ENV})
    check('an encapsulation key with a coefficient above q is refused', r.returncode == 2, str(r.returncode))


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
    mlkem_against_openssl(out)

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

    root = out / 'sftp-root'
    if root.exists():
        root.replace(out / f'sftp-root.old-{time.time_ns()}')
    root.mkdir()
    server = Server(out, 'server', authorized, '--sftp-root', str(root))
    try:
        owner = ssh_args(out, keys['owner'], server.port)
        r = run([*owner[:-1], '-v', owner[-1], 'echo', 'one', 'two'])
        check('exec writes the output', r.returncode == 0 and r.stdout == b'one two\n', repr(r))
        check("OpenSSH's default client negotiates mlkem768x25519-sha256",
              b'kex: algorithm: mlkem768x25519-sha256' in r.stderr)
        r = run([*owner[:-1], '-o', 'KexAlgorithms=curve25519-sha256', owner[-1], 'echo', 'x25519'])
        check('a client offering X25519 alone still logs in', r.returncode == 0 and r.stdout == b'x25519\n', repr(r))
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
        proc = subprocess.Popen([*owner, 'hold'], stdin=subprocess.PIPE, stdout=subprocess.DEVNULL,
                                stderr=subprocess.DEVNULL)
        proc.stdin.write(b'x' * 4096)
        proc.stdin.flush()
        time.sleep(1)
        proc.kill()
        proc.wait(10)
        r = run([*owner, 'hold'], b'y' * 4096)
        check('a command whose input ends exits 0', r.returncode == 0, repr(r.returncode))
        shell_session(out, keys['owner'], server.port)
        sftp_tests(out, keys['owner'], server.port, root)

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
    check("a running command's stop hook runs once when its connection drops", log.count('hold stopped') == 1,
          str(log.count('hold stopped')))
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
