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
3. 1 MiB of random bytes through cat, compared byte for byte;
4. the application's relay command (apps/ssh-shell/main.c), which copies input to output in the application's own
   task: 8 MiB each way intact with the exit status its argument names; through a terminal, Ctrl-C ends it with 130;
   a run whose connection drops mid-transfer is given up, and the next run works (the board's result counts the runs
   by how they ended);
5. with --files, for an image that serves the card's files (stage 5), the relay's checks give way to file checks
   under a directory named after the run, on the card's FAT32 data partition: sftp makes it, uploads 8 MiB of random
   bytes and 1000 more, lists both with their sizes, downloads the 8 MiB intact (SHA-256), renames the small file over
   the large one (posix-rename@openssh.com) and downloads the result, and removes it; scp writes a 1 MiB file and
   replaces it with a shorter one (the service's replacement file, renamed over the original at close); and the shell
   reads it back (cat), lists the directory with no partial file left (ls), renames (mv), refuses to remove a missing
   file with status 1 and its message (rm), removes the file (rm), creates a subdirectory (mkdir), removes both
   directories (rmdir), and lists the root to confirm the test directory is gone.
6. with --profile, for an image built with SUNSTONE_SSH_PROFILE, profiled cat transfers of 1 and 8 MiB: the host samples the TCP state of its ssh socket each 10 ms (ss -ti: round trip,
   congestion window, the board's advertised window, time limited by that window, retransmissions) and records when
   input is taken and output arrives; then the board's stats command reports where the service's time went in that
   connection (apps/os/ssh.c struct conn_stats).

The output holds results, counts and durations only: no address, name or MAC. The board's address is replaced in any
text the tool keeps.
"""
import argparse
import base64
import hashlib
import json
import os
import re
import select
import socket
import subprocess
import sys
import threading
import time
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from lan_peer import entry_epoch  # noqa: E402

PORT = 41731  # apps/ssh-shell/main.c ANNOUNCE_PORT
MAGIC = b'sunstone-ssh'
ANNOUNCE_BYTES = len(MAGIC) + 8 + 2 + 32
ALIAS = 'sunstone-board'
CAT_BYTES = 1 << 20
# The relay's transfer checks correctness, not rate: 8 MiB each way takes about 4.5 s at the 15.6 Mbit/s each way
# measured on this link (docs/status/ssh.md).
RELAY_BYTES = 8 << 20
# The file checks also check correctness, not rate: 8 MiB each way, as the relay's transfer.
FILE_BYTES = 8 << 20
BASE_CHECKS = 9
RELAY_CHECKS = 4
FILE_CHECKS = 5
SAMPLE_S = 0.01
LONG_GAP_MS = 10.0  # as the board's SSH_LONG_WAIT_TICKS: a stall at a Wi-Fi round trip
# ss -ti fields kept from each sample; the rest (addresses among them) are dropped.
SS_FIELDS = ('rtt', 'minrtt', 'ato', 'mss', 'cwnd', 'ssthresh', 'snd_wnd', 'rcv_wnd', 'unacked', 'retrans', 'lost',
             'bytes_retrans', 'reordering', 'reord_seen', 'dsack_dups', 'bytes_acked', 'bytes_received', 'busy',
             'rwnd_limited', 'sndbuf_limited', 'delivery_rate', 'rcv_rtt', 'rcv_space', 'notsent', 'app_limited')
# The profiled transfers: 1 MiB as the cat check, and 8 MiB, long enough that the congestion window's start is a small
# part of it.
PROFILE_BYTES = (1 << 20, 8 << 20)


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

    def profile(self, data):
        """cat with the host's view of the transfer: TCP samples and the times input is taken and output arrives."""
        proc = subprocess.Popen([*self.base, 'cat'], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE)
        start = time.monotonic()
        taken, arrived, samples, received = [], [], [], bytearray()

        def ms():
            return round((time.monotonic() - start) * 1000, 2)

        def writer():
            try:
                for i in range(0, len(data), 1 << 16):
                    proc.stdin.write(data[i:i + (1 << 16)])
                    proc.stdin.flush()
                    taken.append((ms(), i + min(1 << 16, len(data) - i)))
            finally:
                proc.stdin.close()

        def reader():
            while chunk := os.read(proc.stdout.fileno(), 1 << 16):
                received.extend(chunk)
                arrived.append((ms(), len(received)))

        def sampler():
            port = self.base[self.base.index('-p') + 1]
            while proc.poll() is None:
                out = subprocess.run(['ss', '-tinH', 'dst', self.address, 'dport', '=', ':' + port],
                                     capture_output=True, text=True).stdout
                sample = {'ms': ms()}
                tokens = out.split()
                for i, token in enumerate(tokens):
                    key, _, value = token.partition(':')
                    if key == 'delivery_rate' and i + 1 < len(tokens):
                        value = tokens[i + 1]  # the one field ss prints as "name value"
                    if key in SS_FIELDS:
                        sample[key] = value or True
                if len(sample) > 1:
                    samples.append(sample)
                time.sleep(SAMPLE_S)

        threads = [threading.Thread(target=f, daemon=True) for f in (writer, reader, sampler)]
        for t in threads:
            t.start()
        stderr = proc.stderr.read()
        proc.wait(timeout=60)
        for t in threads:
            t.join(timeout=5)
        return proc.returncode, bytes(received), self.clean(stderr), taken, arrived, samples, ms()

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


def serve(entry, key, wait_s, result, profile, files, sysinfo=False, mpremote=None):
    def check(name, ok, detail=''):
        result['checks'].append({'name': name, 'passed': bool(ok), 'detail': detail})

    address, port, host_key, waited, other = discover(entry, wait_s)
    result.update(announce_wait_s=round(waited, 3), announces_for_other_runs=other, ssh_port=port)
    known_hosts = Path(key).parent / 'known_hosts'
    known_hosts.write_text(host_key_line(host_key))
    board = Board(address, port, key, known_hosts)
    if sysinfo:
        from ssh_sysinfo import exercises
        exercises(board, entry_epoch(entry), mpremote, result, check)
        return
    try:
        tests(board, check, result, relay=not files)
        if files:
            file_tests(board, check, result, '/ssh-stage5-%08x' % (entry_epoch(entry) & 0xffffffff), Path(key).parent)
        if profile:
            profiles(board, check, result)
    except (OSError, subprocess.TimeoutExpired) as error:
        result['error'] = board.clean(type(error).__name__ + ': ' + str(error))


def tests(board, check, result, relay=True):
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
    if relay:
        relay_tests(board, check, result)


def relay_tests(board, check, result):
    data = os.urandom(RELAY_BYTES)
    r, took = board.run(['relay', '7'], data, timeout=90)
    check('8 MiB through the application relay arrives intact', r.stdout == data, '%d bytes back' % len(r.stdout))
    check('the relay exits with the status its argument names', r.returncode == 7, str(r.returncode))
    result['relay_seconds'] = round(took, 3)
    result['relay_mbit_s'] = round(len(data) * 8 / took / 1e6, 2)

    proc = subprocess.Popen([*board.base[:-1], '-tt', board.base[-1], 'relay'], stdin=subprocess.PIPE,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    time.sleep(1.0)
    proc.stdin.write(b'abc\r')
    proc.stdin.flush()
    time.sleep(0.5)
    proc.stdin.write(b'\x03')
    proc.stdin.flush()
    out, _ = proc.communicate(timeout=20)
    check('Ctrl-C through a terminal ends the relay with 130', proc.returncode == 130,
          '%s %r' % (proc.returncode, board.clean(out)[-80:]))

    proc = subprocess.Popen([*board.base, 'relay'], stdin=subprocess.PIPE, stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)
    proc.stdin.write(data[:256 << 10])
    proc.stdin.flush()
    time.sleep(1.0)
    proc.kill()
    proc.wait(10)
    time.sleep(0.5)
    r, _ = board.run(['relay', '3'], data[:64 << 10], timeout=30)
    check('after a run whose connection dropped, the next relay run works', r.returncode == 3 and
          r.stdout == data[:64 << 10], '%d, %d bytes back' % (r.returncode, len(r.stdout)))


def file_tests(board, check, result, d, work):
    """The card's files over SFTP, scp and the shell's file commands, under the run's own directory d."""
    up, small, mid, small2 = (work / n for n in ('files-up.bin', 'files-small.bin', 'files-mid.bin', 'files-small2.bin'))
    down, down2 = work / 'files-down.bin', work / 'files-down2.bin'
    for path, size in ((up, FILE_BYTES), (small, 1000), (mid, 1 << 20), (small2, 1000)):
        path.write_bytes(os.urandom(size))
    for path in (down, down2):
        if path.exists():
            path.replace(path.with_name(path.name + '.old'))
    options = ['-P' if a == '-p' else a for a in board.base[1:-1]]
    batch = work / 'files-batch'
    batch.write_text(f'mkdir {d}\nput {up} {d}/up.bin\nput {small} {d}/new.bin\nls -l {d}\nget {d}/up.bin {down}\n'
                     f'rename {d}/new.bin {d}/up.bin\nget {d}/up.bin {down2}\nrm {d}/up.bin\n')
    start = time.monotonic()
    r = subprocess.run(['sftp', *options, '-b', str(batch), board.base[-1]], capture_output=True, timeout=120)
    took = time.monotonic() - start
    out = board.clean(r.stdout)
    listed = [line for line in out.splitlines() if not line.startswith('sftp>')]
    sized = {name: any(re.search(r'\s%d\s.*%s$' % (size, re.escape(name)), line) for line in listed)
             for name, size in (('up.bin', FILE_BYTES), ('new.bin', 1000))}
    result['files'] = {'directory': d, 'sftp_status': r.returncode, 'sftp_seconds': round(took, 3),
                       'sftp_output': out[-1500:], 'sftp_stderr': board.clean(r.stderr)[-600:]}
    check('files: sftp makes a directory, uploads 8 MiB and 1000 bytes and lists both with their sizes',
          r.returncode == 0 and all(sized.values()), '%d %r' % (r.returncode, sized))
    digest = lambda p: hashlib.sha256(p.read_bytes()).hexdigest() if p.exists() else None  # noqa: E731
    check('files: sftp downloads the 8 MiB intact', digest(down) == digest(up), str(digest(down)))
    check('files: sftp renames a file over an existing one and the target then holds its bytes',
          digest(down2) == digest(small), str(digest(down2)))

    scp = ['scp', *options]
    target = '%s:%s/f.bin' % (board.base[-1], d)
    first = subprocess.run([*scp, str(mid), target], capture_output=True, timeout=60)
    second = subprocess.run([*scp, str(small2), target], capture_output=True, timeout=60)
    back, _ = board.run(['cat', d + '/f.bin'], timeout=60)
    listing, _ = board.run(['ls', d])
    check("files: scp replaces a file with a shorter one, and the listing holds it alone (sftp's rm removed the other, "
          'no partial file is left)',
          first.returncode == 0 and second.returncode == 0 and back.stdout == small2.read_bytes() and
          listing.stdout == b'- %12d  f.bin\n' % 1000,
          '%d %d %d bytes %r' % (first.returncode, second.returncode, len(back.stdout), board.clean(listing.stdout)))
    subdir = d + '/subdir'
    steps = [(['mv', d + '/f.bin', d + '/g.bin'], 0), (['rm', d + '/nope'], 1), (['rm', d + '/g.bin'], 0),
             (['ls', d], 0), (['mkdir', subdir], 0), (['rmdir', subdir, d], 0), (['ls', '/'], 0)]
    runs = [(board.run(cmd)[0], want) for cmd, want in steps]
    statuses = [res.returncode for res, _ in runs]
    result['files']['shell_statuses'] = statuses
    check('files: the shell renames and removes the file, reports a missing file with status 1, '
          'creates a subdirectory and removes both directories',
          statuses == [want for _, want in steps] and runs[1][0].stderr.startswith(('rm: %s/nope: ' % d).encode()) and
          runs[3][0].stdout == b'' and ('%s/' % d[1:]).encode() not in runs[5][0].stdout,
          '%r %r' % (statuses, board.clean(runs[1][0].stderr)))


def profiles(board, check, result):
    result['profile'], details = [], []
    for size in PROFILE_BYTES:
        data = os.urandom(size)
        code, out, err, taken, arrived, samples, total_ms = board.profile(data)
        r, _ = board.run(['stats'])
        stats = parse_stats(r.stdout.decode(errors='replace'))
        details.append(code == 0 and out == data and stats.get('bytes-in', 0) > size and stats.get('bytes-out', 0) > size)
        result['profile'].append({'bytes': size, 'status': code, 'intact': out == data, 'total_ms': total_ms,
                                  'input_taken': summary(taken), 'output_arrived': summary(arrived),
                                  'tcp_samples': samples, 'board': stats, 'stderr': err[-400:]})
    check('the profiled transfers arrive intact and stats reports them', all(details), repr(details))


def summary(points):
    """The span from the first point to the last, its rate, and the gaps of LONG_GAP_MS or more between points."""
    if len(points) < 2:
        return {'points': len(points)}
    gaps = [b[0] - a[0] for a, b in zip(points, points[1:]) if b[0] - a[0] >= LONG_GAP_MS]
    span = points[-1][0] - points[0][0]
    return {'first_ms': points[0][0], 'last_ms': points[-1][0], 'bytes': points[-1][1], 'points': len(points),
            'mbit_s': round((points[-1][1] - points[0][1]) * 8 / span / 1000, 2) if span else None,
            'long_gaps': len(gaps), 'long_gap_ms': round(sum(gaps), 2), 'longest_gap_ms': max(gaps, default=0),
            'timeline': points}


def parse_stats(text):
    """The stats command's lines (apps/os/ssh.c stats_cmd): name-value pairs, each stage's under its name."""
    stats = {}
    for line in text.splitlines():
        words = line.split()
        prefix = '' if words and words[0] == 'us' else (words[0] + '.' if words else '')
        words = words if not prefix else words[1:]
        for key, value in zip(words[::2], words[1::2]):
            if value.isdigit():
                stats[prefix + key] = int(value)
    return stats


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--entry', required=True, help="the run's board queue entry ID or a path inside it")
    p.add_argument('--key', required=True, help='the Ed25519 private key whose public half the session carries')
    p.add_argument('--out', required=True, help='JSON file for the results')
    p.add_argument('--wait', type=float, default=900, help='seconds to wait for the announce')
    p.add_argument('--profile', action='store_true', help='profile 1 and 8 MiB transfers (a SUNSTONE_SSH_PROFILE image)')
    p.add_argument('--files', action='store_true', help="the card's file checks in place of the relay's (stage 5)")
    p.add_argument('--sysinfo', action='store_true', help='run the registry, streams and embedded Python checks')
    p.add_argument('--mpremote', default='mpremote', help='upstream mpremote executable for the raw REPL check')
    a = p.parse_args()
    if a.sysinfo and (a.profile or a.files):
        p.error('--sysinfo is a separate workload from --profile and --files')
    entry_epoch(a.entry)  # refuses an entry that is not in the queue before waiting
    result = {'checks': []}
    try:
        serve(a.entry, a.key, a.wait, result, a.profile, a.files, a.sysinfo, a.mpremote)
    except (OSError, TimeoutError) as error:
        result['error'] = type(error).__name__ + ': ' + str(error)
    expected = 10 if a.sysinfo else BASE_CHECKS + (FILE_CHECKS if a.files else RELAY_CHECKS) + a.profile
    result['passed'] = 'error' not in result and len(result['checks']) == expected and \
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
