"""Pair a queued run with its DNS-SD record and enforce the advertised SSH key."""
import base64
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import time

import dnssd


CACHE = Path.home() / '.cache/sunstoneos'
QUEUE = CACHE / 'board-queue'
ENTRY_ID = re.compile(r'[0-9]+-[a-f0-9]{8}')
WAIT_SECONDS = 900  # The SSH fixture's queue wait, including work ahead of this run.
QUEUE_INTERVAL = 0.5  # board.py watch checks for changes at this interval.
ALIAS = 'sunstone-board'
KEY_TYPE = b'ssh-ed25519'
# OpenSSH hashes the public-key blob with its RFC 4253 string lengths.
KEY_HEADER = len(KEY_TYPE).to_bytes(4, 'big') + KEY_TYPE + (32).to_bytes(4, 'big')


class SSHError(Exception):
    """A connection refusal that can be reported without private endpoints."""


class Entry:
    def __init__(self, value):
        if ENTRY_ID.fullmatch(os.fspath(value)):
            location = QUEUE / 'entries' / value
        else:
            location = Path(value).resolve()
        for candidate in (location, *location.parents):
            if ENTRY_ID.fullmatch(candidate.name) and (candidate / 'entry.json').is_file():
                self.directory = candidate
                self.result = candidate / 'run/result.json'
                self.prepared = candidate / 'run/bundle/prepared.json'
                break
        else:
            raise SSHError('Path does not identify a board queue entry.')

    @property
    def id(self):
        return self.directory.name

    def check_active(self):
        if self.result.is_file():
            raise SSHError(f'Queue entry {self.id} ended before login. See its board runner result.')

    def epoch(self):
        try:
            with self.prepared.open() as stream:
                epoch = json.load(stream)['epoch']
        except FileNotFoundError:
            return None
        except (ValueError, KeyError, TypeError):
            raise SSHError(f'Queue entry {self.id} has an invalid prepared run record.') from None
        if type(epoch) is not int or not 0 < epoch < 1 << 64:
            raise SSHError(f'Queue entry {self.id} has an invalid run identity.')
        return epoch

    def discover(self, seconds, name=None):
        deadline = time.monotonic() + seconds
        epoch = None
        while (left := deadline - time.monotonic()) > 0:
            self.check_active()
            if (epoch := self.epoch()) is not None:
                break
            time.sleep(min(QUEUE_INTERVAL, left))
        if epoch is None:
            raise SSHError(f'Queue entry {self.id} was not prepared before the wait expired.')
        return find(max(0, deadline - time.monotonic()), epoch=epoch, name=name, ended=self.check_active)


def find(wait, *, epoch=None, name=None, ended=None):
    """Select one service instance by its run identity or configured name."""
    if not (epoch or name):
        raise ValueError('Discovery needs a run identity or board name.')
    label = name.lower().removesuffix('.').removesuffix('.local') if name else None

    def select(boards):
        matches = [board for board in boards if (epoch is None or board.run == epoch) and
                   (label is None or board.name.lower() == label)]
        if len(matches) > 1:
            raise SSHError('More than one board advertises the requested identity.')
        return matches[0] if matches else None

    board = dnssd.browse(wait, select, ended)
    if board is None:
        raise SSHError('No DNS-SD SSH record matched before the wait expired.')
    return board


def decode_key(encoded):
    blob = base64.b64decode(encoded, validate=True)
    if len(blob) != len(KEY_HEADER) + 32 or not blob.startswith(KEY_HEADER):
        raise ValueError('invalid Ed25519 SSH key blob')
    return blob


def fingerprint(blob):
    return 'SHA256:' + base64.b64encode(hashlib.sha256(blob).digest()).rstrip(b'=').decode('ascii')


def scan_key(address, port):
    # keyscan has a per-connection timeout. Bound process startup and exit
    # separately, and retain only the typed key field from its response.
    try:
        scan = subprocess.run(['ssh-keyscan', '-T', '3', '-t', 'ed25519', '-p', str(port), address],
                              stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=4)
    except subprocess.TimeoutExpired:
        return None
    if scan.returncode != 0:
        return None
    for line in scan.stdout.splitlines():
        fields = line.split()
        if len(fields) == 3 and fields[1] == KEY_TYPE:
            try:
                return decode_key(fields[2])
            except ValueError:
                pass
    return None


def ssh_command(board, key=None, *, batch=False):
    """Probe the public key, verify its fingerprint, and pin the same key for SSH."""
    had_key = False
    for address in board.addresses:
        blob = scan_key(address, board.port)
        if blob is None:
            continue
        had_key = True
        if fingerprint(blob) == board.fingerprint:
            break
    else:
        if had_key:
            raise SSHError('SSH host key fingerprint differs from the DNS-SD record.')
        raise SSHError('Board did not provide an Ed25519 SSH host key.')

    encoded = base64.b64encode(blob).decode('ascii')
    # KnownHostsCommand supplies one alias record from memory. OpenSSH
    # verifies possession in its own handshake with exactly this key.
    args = ['ssh', '-F', '/dev/null', '-o', 'UserKnownHostsFile=/dev/null',
            '-o', 'GlobalKnownHostsFile=/dev/null', '-o', 'StrictHostKeyChecking=yes',
            '-o', 'HostKeyAlias=' + ALIAS, '-o', 'CheckHostIP=no', '-o', 'UpdateHostKeys=no',
            '-o', 'KnownHostsCommand=/bin/echo ' + ALIAS + ' ssh-ed25519 ' + encoded,
            '-o', 'HostKeyAlgorithms=ssh-ed25519', '-o', 'WarnWeakCrypto=no', '-o', 'ConnectTimeout=10',
            '-p', str(board.port)]
    if key is not None:
        args += ['-o', 'IdentitiesOnly=yes', '-i', str(key)]
    if batch:
        args += ['-o', 'BatchMode=yes']
    return address, [*args, '-o', 'HostName=' + address, 'board@' + board.name + '.local']
