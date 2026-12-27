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
- the same over a FAT32 card image through the board's file code (checks/ssh-linux.c --card): sftp's upload, listing,
  download, rename over an existing file (posix-rename@openssh.com) and removal; scp replacing a file; a long name; the
  shell's ls, cat, mv, rm, mkdir and rmdir with an error's message and status; a connection that ends mid-write; and
  at the server's stop, a clean unmount that fsck.fat -n accepts;
- refusals: a key not in authorized_keys, a line with options, a key removed from the file since the last connection,
  a packet altered on the wire, and a peer that never authenticates within the grace time.

Needs Monocypher (python3 tools/fetch-sources.py monocypher) and OpenSSH's ssh and ssh-keygen."""
import argparse
import hashlib
import struct
import os
import select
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
from fat_fixture import directory_names, fsck_partition

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--monocypher', '{cache}/sources/monocypher-4.0.2', '--output', '{output}']]
# The shell, which every OS image links (the USB0 console runs it with no network), and the SSH transport over it. The
# console's check links the shell alone, as an image without the SSH service does.
SHELL = ['network/ssh/ssh_session.c', 'network/ssh/ssh_shell.c', 'network/ssh/ssh_token.c', 'network/ssh/ssh_commands.c',
         'network/ssh/ssh_pipe.c']
ENGINE = SHELL + ['network/ssh/ssh_drbg.c', 'network/ssh/ssh_transport.c', 'network/ssh/ssh_auth.c',
                  'network/ssh/ssh_channel.c', 'network/ssh/ssh_editor.c', 'network/ssh/ssh_file_commands.c',
                  'network/ssh/ssh_crypto.c', 'network/ssh/ssh_sftp.c', 'network/ssh/ssh_mlkem.c',
                  'drivers/storage/storage_digest.c']
CARD = ['apps/os/volume.c', 'network/ssh/ssh_identity.c', 'drivers/storage/fat32_rw.c',
        'drivers/storage/sunstone_fs.c']
CHECK_INPUTS = ['network/ssh', 'third_party/libcrux-mlkem768', 'drivers/storage/storage_digest.c', 'include/a733_storage_digest.h',
                'checks/ssh-pipe.c', 'checks/ssh-console.c', 'apps/os/console.c', 'apps/os/console.h', 'checks/ssh-editor.c', 'checks/ssh-linux.c', 'checks/ssh-kat.c', 'drivers/storage/fat32_rw.c', 'drivers/storage/sunstone_fs.c',
                'include/fat32_rw.h', 'include/sunstone_fs.h', 'apps/os/volume.c', 'apps/os/volume.h',
                'include/sunstone_file_request.h', 'include/sunstone_storage.h', 'apps/os/owner-memory.h', 'include/umem.h']
# The card image: one FAT32 partition from sector CARD_BASE, 512 MiB with 4 KiB clusters (FAT32 needs 65525 clusters).
CARD_BASE = 2048
CARD_SECTORS = 1 << 20
SANITIZER_ENV = {**harness.SANITIZER_ENV, 'ASAN_OPTIONS': 'detect_leaks=1'}

failures = []


def check(name, ok, detail=''):
    print(f"{'PASS' if ok else 'FAIL'} {name}" + (f": {detail}" if detail and not ok else ''))
    if not ok:
        failures.append(name)


def build(out, monocypher):
    src = monocypher.resolve() / 'src'
    flags = ['-std=c11', '-D_GNU_SOURCE', '-Wall', '-Wextra', '-Werror', '-g', '-O1', *harness.SANITIZE,
             f'-I{ROOT / "network/ssh"}', f'-I{ROOT / "apps/os"}', f'-I{ROOT / "include"}', f'-I{ROOT / "third_party/libcrux-mlkem768"}',
             f'-I{src}', f'-I{src / "optional"}']
    lib = [src / 'monocypher.c', src / 'optional/monocypher-ed25519.c']
    # Share objects only within this build. REKEY_PACKETS belongs to the transport.
    objects = {}

    def compile_unit(source, options):
        key = (source, options)
        if key not in objects:
            obj = out / f'{len(objects)}-{source.stem}.o'
            subprocess.run([harness.CLANG, *flags, *options, '-c', source, '-o', obj], check=True)
            objects[key] = obj
        return objects[key]

    for name, main, sources in [('ssh-kat', 'checks/ssh-kat.c', ['network/ssh/ssh_crypto.c',
                                                                    'network/ssh/ssh_drbg.c',
                                                                    'network/ssh/ssh_mlkem.c',
                                                                    'drivers/storage/storage_digest.c']),
                                ('ssh-pipe', 'checks/ssh-pipe.c', ['network/ssh/ssh_pipe.c']),
                                ('ssh-editor', 'checks/ssh-editor.c', ['network/ssh/ssh_editor.c', 'network/ssh/ssh_token.c']),
                                ('ssh-linux', 'checks/ssh-linux.c', ENGINE + CARD),
                                ('ssh-rekey', 'checks/ssh-linux.c', ENGINE + CARD),
                                ('ssh-console', 'checks/ssh-console.c', SHELL)]:
        options = ('-pthread',) if name == 'ssh-pipe' else ()
        units = [compile_unit(ROOT / path, ('-DREKEY_PACKETS=50',)
                              if name == 'ssh-rekey' and path == 'network/ssh/ssh_transport.c' else options)
                 for path in (main, *sources, *lib)]
        subprocess.run([harness.CLANG, *harness.SANITIZE, *options, *units, '-o', out / name], check=True)


class Server:
    def __init__(self, out, name, keys, *extra, program='ssh-linux'):
        self.log = out / f'{name}.log'
        port_file = out / f'{name}.port'
        if port_file.exists():
            port_file.replace(out / f'{name}.port.old')
        auth = ['--authorized-keys', str(keys)] if keys else ['--card-identity', 'on']
        self.proc = subprocess.Popen([str(out / program), '--port-file', str(port_file), *auth, *extra],
                                     stderr=self.log.open('w'),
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


def private_input(owner):
    sample = b'synthetic private line'
    r = run([*owner, 'private receive'], sample + b'\n')
    check('private exec receives piped input without output',
          r.returncode == 0 and not r.stdout and sample not in r.stderr)

    traffic = bytearray()
    proc = subprocess.Popen([*owner[:-1], '-tt', owner[-1]], stdin=subprocess.PIPE,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    def expect(suffix):
        deadline = time.monotonic() + 10
        while not traffic.endswith(suffix):
            wait = max(0, deadline - time.monotonic())
            assert select.select([proc.stdout], [], [], wait)[0], 'private input terminal stopped replying'
            data = os.read(proc.stdout.fileno(), 4096)
            assert data, 'private input terminal closed'
            traffic.extend(data)

    def send(data):
        proc.stdin.write(data)
        proc.stdin.flush()

    try:
        expect(b'sunstone> ')
        send(b'private receive\r')
        expect(b'Passphrase: ')
        send(sample + b'\rqueued trailing bytes\r')
        expect(b'sunstone> ')
        send(b'private receive\r\x03queued after interrupt\r')
        expect(b'private receive\r\nsunstone> ')
        send(b'\x1b[A\x03exit\r')
        stdout, stderr = proc.communicate(timeout=10)
        traffic.extend(stdout)
        traffic.extend(stderr)
        check('a private terminal line and queued bytes stay out of the editor and history',
              proc.returncode == 0 and all(value not in traffic for value in
                                          (sample, b'queued trailing bytes', b'queued after interrupt')))
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()


def shell_session(out, key, port):
    """Types into a terminal session at a human pace: each line waits for the previous prompt."""
    keystrokes = [b'help\r', b'echo "a  b" c\r', b'ecjo\x7f\x7fho edited\r', b'sleep 30\r', b'\x03',
                  b'watch 0.05 echo watch-tick; echo after-watch\r', b'\x03', b'exit 3\r']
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
    check('shell lists the commands', 'cat        copy input, or FILE..., to output\r\n' in text)
    check('shell groups quoted words', 'a  b c\r\n' in text)
    check('shell line editing erases with backspace', 'edited\r\n' in text and 'ecjo' in text)
    check('Ctrl-C interrupts a running command', elapsed < 15, f'{elapsed:.1f} s')
    check('watch repeats on its deadline and interrupt skips the rest of the line',
          text.count('\r\nwatch-tick\r\n') >= 2 and '\r\nafter-watch\r\n' not in text)
    check('exit ends the shell with its status', proc.returncode == 3, str(proc.returncode))


def pipelines(owner, root):
    def command(line):
        return run([*owner, line])

    text = 'x' * 135
    script = f"mkdir folder && cd folder; echo '{text}|&&;' >a && echo b >>a; cat <a|cat|cat >b; pwd && cat b"
    r = command(script)
    expected = (text + '|&&;\nb\n').encode()
    check('relative redirects, append, wrapped pipes, pwd and lists', r.returncode == 0
          and r.stdout == b'/folder\n' + expected and (root / 'folder/b').read_bytes() == expected, repr(r))
    r = command("no-such-command && echo wrong >skipped; echo '' a\\ b | cat;")
    check('failed conditional skips file open, semicolon resumes with escaped and empty arguments',
          r.returncode == 0 and r.stdout == b' a b\n' and not (root / 'skipped').exists(), repr(r))
    for line in ("echo bad >absent; echo x|", "echo bad >absent|cat", "echo bad >absent; cat <",
                 "echo bad >absent; echo 'unterminated", "echo bad >absent; echo x|cat <folder/a"):
        r = command(line)
        check('parse before side effects: ' + line, r.returncode == 2 and not (root / 'absent').exists(), repr(r))
    r = command('cat <missing && echo wrong; echo final | cat')
    check('failed input open and a subsequent pipeline', r.returncode == 0 and r.stdout == b'final\n'
          and b'missing' in r.stderr, repr(r))
    r = command('no-such | echo downstream && echo final')
    check('the last pipeline stage supplies its status', r.returncode == 0 and r.stdout == b'downstream\nfinal\n'
          and b'no-such: unknown command' in r.stderr, repr(r))
    r = command('cd folder | cat')
    check('cd requires one command', r.returncode == 2, repr(r))
    for line, catches in [('trap-int', True), ('trap-int | cat', False),
                          ('trap-int; echo unwanted', False), ('watch 1 trap-int', False)]:
        proc = subprocess.Popen([*owner[:-1], '-tt', owner[-1], line], stdin=subprocess.PIPE,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        def reply():
            assert select.select([proc.stdout], [], [], 10)[0], f'{line} did not reply'
            return proc.stdout.readline()

        try:
            ready = reply()
            for _ in range(2 if catches else 1):
                proc.stdin.write(bytes([3]))
                proc.stdin.flush()
                if catches:
                    assert reply() == b'caught\r\n'
            out, _ = proc.communicate(timeout=10)
            check('foreground interrupt handling in ' + line, ready == b'ready\r\n' and out == b''
                  and proc.returncode == (42 if catches else 130), repr((ready, out, proc.returncode)))
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
    r = command('help | cat')
    check('a formatted help row crosses a tiny ring', r.returncode == 0 and b'copy input, or FILE...' in r.stdout)
    r = command('echo short | echo early')
    check('early consumer exit supplies the last status', r.returncode == 0 and r.stdout == b'early\n', repr(r))
    r = command('rm folder/a folder/b && rmdir folder')
    check('remove pipeline fixture through the shell', r.returncode == 0, repr(r))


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


def sftp_small_window(out, key, port, root):
    """A program that declares a small window still receives every size of SFTP request."""
    c = Sftp(ssh_args(out, key, port))
    stuck = threading.Timer(20, c.proc.kill)
    stuck.start()
    try:
        h = c.open(b'/window.bin', 0x1a)
        done = [c.write(h, 0, b'a' * 15900), c.write(h, 15900, b'b' * 20000), c.close(h)]
    except struct.error:
        done = None
    finally:
        stuck.cancel()
    c.end()
    check('a large SFTP write after a smaller one fits a small declared window', done == [0, 0, 0] and
          (root / 'window.bin').stat().st_size == 35900, repr(done))
    (root / 'window.bin').unlink(missing_ok=True)


def sftp_slow_files(out, key, port, root):
    """Each file operation takes 400 ms. Another login's command does not wait for it, and a connection that ends at any
    point of an upload leaves the original alone."""
    args = ssh_args(out, key, port)
    (root / 'slow.bin').write_bytes(b'original')
    c = Sftp(args)
    started = time.monotonic()
    h = c.open(b'/slow.bin', 2)
    c.send(6, c.string(h) + struct.pack('>Q', 0) + c.string(b'n' * 32768))
    c.send(6, c.string(h) + struct.pack('>Q', 32768) + c.string(b'n' * 32768))
    c.send(6, c.string(h) + struct.pack('>Q', 65536) + c.string(b'n' * 32768))
    c.send(4, c.string(h))
    waits = []
    other = Sftp(args)                          # a second login, whose requests need no file
    for _ in range(40):
        t = time.monotonic()
        other.request(16, other.string(b'/x'))  # REALPATH
        waits.append(time.monotonic() - t)
        time.sleep(0.02)
    other.end()
    results = [struct.unpack('>I', c.recv()[1][:4])[0] for _ in range(4)]
    took = time.monotonic() - started
    c.end()
    check('a login does not wait for another login\'s file operations', max(waits) < 0.2 and took > 1.6 and
          results == [0] * 4 and (root / 'slow.bin').read_bytes() == b'n' * 98304, f'{max(waits):.3f} s, {took:.1f} s, {results}')
    left = []
    for delay in (0.2, 0.6, 1.0, 1.4):          # in the stat, the open, the write and the close that follow each other
        (root / 'slow.bin').write_bytes(b'original')
        c = Sftp(args)
        c.send(3, c.string(b'/slow.bin') + struct.pack('>II', 2, 0))
        c.send(6, c.string(struct.pack('>I', 0)) + struct.pack('>Q', 0) + c.string(b'x' * 9))
        c.send(4, c.string(struct.pack('>I', 0)))
        time.sleep(delay)
        c.proc.kill()
        c.proc.wait()
        time.sleep(2.4)
        left.append((directory_names(root), (root / 'slow.bin').read_bytes() in (b'original', b'x' * 9)))
    check('a connection that ends during any file operation of an upload leaves one whole file',
          all(x == (['slow.bin'], True) for x in left), repr(left))
    (root / 'slow.bin').unlink()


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
          not directory_names(root), listing[-400:] + r.stderr.decode(errors='replace')[-400:])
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
    w = c.write(h, 0, b'axc') or c.write(h, 1, b'b')
    check('an overlapping overwrite keeps the original tail',
          w == 0 and c.close(h) == 0 and (root / 'tail.bin').read_bytes() == b'abc3456789')
    h = c.open(b'/tail.bin', 2)
    check('a hole in a staged replacement is refused', c.write(h, 5, b'x') == 8)
    c.close(h)
    h = c.open(b'/../../tail.bin', 1)
    check('".." stops at the served root', h is not None)
    c.close(h)
    h = c.open(b'/tail.bin', 2)
    c.write(h, 0, b'zz')
    c.end()
    time.sleep(0.3)
    names = directory_names(root)
    check('a connection that ends mid-write leaves the original and no partial file',
          (root / 'tail.bin').read_bytes() == b'abc3456789' and names == ['f.bin', 'tail.bin'], str(names))
    for name in ('f.bin', 'tail.bin'):
        (root / name).replace(out / f'{name}.served')


def card_image(path):
    """A disk image with an MBR naming one FAT32 partition (type 0x0c), as the board's card has."""
    with open(path, 'wb') as f:
        f.truncate((CARD_BASE + CARD_SECTORS) * 512)
    subprocess.run(['/usr/sbin/mkfs.fat', '-F', '32', '-s', '8', '-n', 'SUNSTONE', '--offset', str(CARD_BASE), str(path),
                    str(CARD_SECTORS // 2)], check=True, capture_output=True)
    with open(path, 'r+b') as f:
        f.seek(446)
        f.write(bytes([0, 0, 0, 0, 0x0c, 0, 0, 0]) + struct.pack('<II', CARD_BASE, CARD_SECTORS) + bytes(48) + b'\x55\xaa')


def card_tests(out, key, port):
    """SFTP and the shell's file commands over the card image; the files are checked over SSH itself."""
    args = ssh_args(out, key, port)
    upload = out / 'card-upload.bin'
    upload.write_bytes(os.urandom(20_000_000))
    short = out / 'card-short.bin'
    short.write_bytes(os.urandom(1000))
    down, down2, down3 = out / 'card-down.bin', out / 'card-down2.bin', out / 'card-down3.bin'
    for p in (down, down2, down3):
        if p.exists():
            p.replace(out / f'{p.name}.old')
    batch = out / 'card-batch'
    batch.write_text(f'mkdir d\ncd d\nput {upload} up.bin\nput {short} "A long name.bin"\nls -l\nget up.bin {down}\n'
                     f'rename "A long name.bin" up.bin\nget up.bin {down2}\nls\nrm up.bin\ncd ..\nrmdir d\n')
    sftp = ['sftp', *['-P' if a == '-p' else a for a in args[1:-1]], '-b', str(batch), args[-1]]
    r = run(sftp)
    listing = r.stdout.decode(errors='replace')
    after = run([*args, 'ls', '/'])
    check('card: sftp makes a directory, uploads, lists, downloads, renames over a file and removes',
          r.returncode == 0 and down.read_bytes() == upload.read_bytes() and down2.read_bytes() == short.read_bytes() and
          ' 20000000 ' in listing and 'A long name.bin' in listing and after.returncode == 0 and b' d/' not in after.stdout,
          listing[-600:] + r.stderr.decode(errors='replace')[-400:] + repr(after))
    scp = ['scp', *['-P' if a == '-p' else a for a in args[1:-1]]]
    target = f'{args[-1]}:/f.bin'
    ok = []
    for src in (upload, short, upload):
        r = run([*scp, str(src), target])
        got = run([*args, 'cat', '/f.bin'])
        ok.append(r.returncode == 0 and got.returncode == 0 and got.stdout == src.read_bytes())
    check('card: scp replaces a file with a shorter and then a longer one', all(ok), str(ok))
    r = run([*scp, target, str(down3)])
    check('card: scp downloads', r.returncode == 0 and down3.read_bytes() == upload.read_bytes())

    steps = [(['mkdir', '/s'], 0), (['mv', '/f.bin', '/s.bin'], 0), (['ls', '/'], 0), (['cat', '/s.bin'], 0),
             (['rm', '/nope'], 1), (['rmdir', '/'], 1), (['rm', '/s'], 1), (['ls', '/s.bin'], 0), (['rm', '/s.bin'], 0),
             (['rmdir', '/s'], 0), (['ls'], 0)]
    results = [(run([*args, *cmd]), want) for cmd, want in steps]
    statuses = [res.returncode == want for res, want in results]
    root = results[2][0].stdout.decode(errors='replace')
    check('card: the shell makes, renames, lists, writes and removes files with their statuses',
          all(statuses) and f'd {0:12}  s/\n' in root and f'- {20_000_000:12}  s.bin\n' in root and
          results[3][0].stdout == upload.read_bytes() and
          results[4][0].stderr.startswith(b'rm: /nope: ') and results[7][0].stdout == f'- {20_000_000:12}  s.bin\n'.encode() and
          results[10][0].stdout == b'', f'{statuses} {root!r} {results[4][0].stderr!r} {results[10][0].stdout!r}')

    r = run([*scp, str(short), target])
    c = Sftp(args)
    h = c.open(b'/f.bin', 2)
    c.write(h, 0, b'zz')
    c.end()
    time.sleep(0.3)
    r = run([*args, 'ls', '/'])
    got = run([*args, 'cat', '/f.bin'])
    check('card: a connection that ends mid-write leaves the original and no partial file',
          r.stdout == f'- {1000:12}  f.bin\n'.encode() and got.stdout == short.read_bytes(), repr(r.stdout))


def provision_card_identity(out, port, key, authorized_keys):
    host_key = out / 'provisioned-host-key'
    subprocess.run(['ssh-keygen', '-q', '-t', 'ed25519', '-N', '', '-C', 'card fixture', '-f', str(host_key)], check=True)
    batch = out / 'provision-identity'
    batch.write_text(f'mkdir /ssh\nput {host_key} /ssh/host_ed25519\n'
                     f'put {host_key.with_suffix(".pub")} /ssh/host_ed25519.pub\n'
                     f'put {authorized_keys} /ssh/authorized_keys\n')
    args = ssh_args(out, key, port)
    r = run(['sftp', *['-P' if a == '-p' else a for a in args[1:-1]], '-b', str(batch), args[-1]])
    check('card identity: the fixture provisions the key pair and login keys', r.returncode == 0)
    return host_key.with_suffix('.pub')


def card_identity_tests(out, image, public_key, owner, replacement):
    def pinned(key, port):
        host_file = out / 'card-known-hosts'
        public = public_key.read_text()
        host_file.write_text(f'[127.0.0.1]:{port} {public}')
        args = ssh_args(out, key, port)
        args[args.index('StrictHostKeyChecking=accept-new')] = 'StrictHostKeyChecking=yes'
        args[args.index(f'UserKnownHostsFile={out / "known_hosts"}')] = f'UserKnownHostsFile={host_file}'
        return args

    server = Server(out, 'card-identity', None, '--card', str(image))
    try:
        args = pinned(owner, server.port)
        r = run([*args, 'echo', 'card'])
        check('card identity: the pinned host key and card login key authenticate', r.returncode == 0 and r.stdout == b'card\n')
        incoming = out / 'card-public-key'
        batch = out / 'check-card-identity'
        batch.write_text(f'get /ssh/host_ed25519.pub {incoming}\n'
                         f'put {replacement.with_suffix(".pub")} /ssh/authorized_keys.part-0\n'
                         'rename /ssh/authorized_keys.part-0 /ssh/authorized_keys\n')
        r = run(['sftp', *['-P' if a == '-p' else a for a in args[1:-1]], '-b', str(batch), args[-1]])
        check('card identity: SFTP obtains the matching public key and replaces authorized_keys',
              r.returncode == 0 and incoming.is_file() and incoming.read_bytes() == public_key.read_bytes(),
              r.stderr.decode(errors='replace'))
        denied = run([*args, 'exit', '0'])
        args = pinned(replacement, server.port)
        admitted = run([*args, 'exit', '0'])
        check('card identity: the next login sees the changed authorized_keys',
              denied.returncode == 255 and admitted.returncode == 0)
        private_paths = ('/ssh/host_ed25519', '/SSH/host_ed25519', '/ssh/HOST_E~1')
        denied = [run([*args, 'cat', path]) for path in private_paths]
        check('card identity: the private key and its aliases are unreadable through shell cat',
              all(r.returncode == 1 and not r.stdout for r in denied))
        c = Sftp(args)
        try:
            check('card identity: SFTP refuses to open the private key',
                  c.open(b'/SSH/host_ed25519', 1) is None)
            direct_truncate = c.open(b'/ssh/authorized_keys', 2 | 8 | 16)
            check('card identity: authorization updates require an atomic replacement', direct_truncate is None)
            if direct_truncate is not None:
                c.close(direct_truncate)
            open_files = [c.open(b'/f.bin', 1) for _ in range(4)]
            saturated_login = run([*args, 'exit', '0'])
            check('card identity: root files and authentication remain available with all file descriptors held',
                  all(open_files) and saturated_login.returncode == 0)
            for handle in open_files:
                if handle is not None:
                    c.close(handle)
        finally:
            c.end()
        refused = run([*args, 'rm', '/ssh/host_ed25519'])
        check('card identity: shell file commands cannot remove the private key', refused.returncode == 1)
    finally:
        log = server.stop()
    check('card identity: the first service unmounted cleanly', 'card unmounted' in log)

    server = Server(out, 'card-identity-reopen', None, '--card', str(image))
    try:
        r = run([*pinned(replacement, server.port), 'echo', 'reopened'])
        check('card identity: the same host key and updated authorization survive a reopen',
              r.returncode == 0 and r.stdout == b'reopened\n')
    finally:
        log = server.stop()
    check('card identity: the reopened service unmounted cleanly', 'card unmounted' in log)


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
    run([str(out / 'ssh-pipe')]).check_returncode()
    subprocess.run([str(out / 'ssh-editor')], check=True, env={**os.environ, **SANITIZER_ENV})
    kat = subprocess.run([str(out / 'ssh-kat')], capture_output=True, text=True, env={**os.environ, **SANITIZER_ENV})
    print(kat.stdout, end='')
    check('known-answer tests', kat.returncode == 0)
    budget = subprocess.run([str(out / 'ssh-linux'), '--packet-budget'], capture_output=True, text=True,
                            env={**os.environ, **SANITIZER_ENV})
    check('a declared 64 KiB packet fits, and the connection refuses insufficient backing memory',
          budget.returncode == 0, budget.stderr)
    exchange = subprocess.run([str(out / 'ssh-linux'), '--exchange'], capture_output=True, text=True,
                              env={**os.environ, **SANITIZER_ENV})
    check('a request sent during a key exchange ends the connection and takes no memory',
          exchange.returncode == 0, exchange.stderr)
    end = subprocess.run([str(out / 'ssh-linux'), '--end'], capture_output=True, text=True,
                         env={**os.environ, **SANITIZER_ENV})
    check('a command that ends with the output nearly full still closes its channel', end.returncode == 0, end.stderr)
    local = subprocess.run([str(out / 'ssh-linux'), '--local'], capture_output=True, text=True,
                           env={**os.environ, **SANITIZER_ENV})
    check('a local channel runs one line at a time with no input, its output bounded and taken in pieces, and its end '
          'drops a running line', local.returncode == 0, local.stderr)
    console = subprocess.run([str(out / 'ssh-console')], capture_output=True, text=True,
                             env={**os.environ, **SANITIZER_ENV})
    print(console.stdout, end='')
    check('the USB0 console passes all output before the status, bounds a running line and ends on cancel',
          console.returncode == 0, console.stderr)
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
        pipelines(owner, root)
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
        # The server's own exchanges, with the client sending nearly every packet: the received count falls only with the
        # client's NEWKEYS, so the server must not start a second exchange before that.
        rekey = Server(out, 'server-rekey', authorized, program='ssh-rekey')
        r = run([*ssh_args(out, keys['owner'], rekey.port), 'hold'], data)
        rekey.stop()
        check('an upload with an exchange started by the server every 50 packets completes', r.returncode == 0, repr(r))
        proc = subprocess.Popen([*owner, 'hold'], stdin=subprocess.PIPE, stdout=subprocess.DEVNULL,
                                stderr=subprocess.DEVNULL)
        proc.stdin.write(b'x' * 4096)
        proc.stdin.flush()
        time.sleep(1)
        proc.kill()
        proc.wait(10)
        r = run([*owner, 'hold'], b'y' * 4096)
        check('a command whose input ends exits 0', r.returncode == 0, repr(r.returncode))
        private_input(owner)
        shell_session(out, keys['owner'], server.port)
        sftp_tests(out, keys['owner'], server.port, root)

        small = Server(out, 'server-window', authorized, '--sftp-root', str(root), '--window', '1')
        sftp_small_window(out, keys['owner'], small.port, root)
        small.stop()

        slow = Server(out, 'server-slow-files', authorized, '--sftp-root', str(root), '--file-ms', '400')
        sftp_slow_files(out, keys['owner'], slow.port, root)
        slow.stop()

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

    work = harness.ram_directory('ssh-card-')
    image = work / 'card.img'
    card_image(image)
    card = Server(out, 'card', authorized, '--card', str(image))
    try:
        card_tests(out, keys['owner'], card.port)
        public_key = provision_card_identity(out, card.port, keys['owner'], authorized)
    finally:
        log = card.stop()
    check('card: the server unmounted the volume at its stop', 'card unmounted' in log, log[-400:])
    check('card: no sanitizer report', 'ERROR: AddressSanitizer' not in log and 'runtime error' not in log, log[-2000:])
    card_identity_tests(out, image, public_key, keys['owner'], keys['stranger'])
    r = fsck_partition(image, CARD_BASE, CARD_SECTORS)
    check('card: fsck.fat -n finds the volume clean', r.returncode == 0, r.stdout[-600:] + r.stderr[-300:])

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
