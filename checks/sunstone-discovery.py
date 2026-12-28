#!/usr/bin/env python3
"""Exercise DNS-SD browsing, queue matching and the OpenSSH pin without board access."""
import argparse
import base64
from contextlib import contextmanager, redirect_stderr, redirect_stdout
from io import BytesIO, StringIO
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import threading
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))

import dnssd
import sunstone
import sunstone_ssh as ssh

GATE_RUNS = [['--output', '{output}']]
CHECK_INPUTS = ['tools/dnssd.py', 'tools/sunstone.py', 'tools/sunstone_ssh.py', 'tools/ssh_board.py',
                'tools/mpremote_ssh.py', 'tools/usb0_console.py', 'tools/usb-access.py', 'tools/usb_guard.py']
LOOPBACK = socket.inet_ntoa(bytes((127, 0, 0, 1)))
BLOB = b'\0\0\0\x0bssh-ed25519\0\0\0\x20' + bytes(range(32))
FINGERPRINT = ssh.fingerprint(BLOB)
RUN = 0x1122334455667788
OTHER_RUN = 0x2233445566778899


def record(name, kind, data, ttl=120, *, flush=False):
    owner = name if isinstance(name, bytes) else dnssd.encode_name(name)
    return owner + dnssd.RR.pack(kind, 0x8001 if flush else 1, ttl, len(data)) + data


def reply(*records):
    return dnssd.HEADER.pack(0, 0x8400, 0, len(records), 0, 0) + b''.join(records)


def txt(*values):
    return b''.join(bytes((len(value),)) + value for value in values)


def board(name, run, port, *, end=False):
    label = name.encode('ascii')
    instance = (label, *dnssd.SERVICE)
    target = (label, b'local')
    values = (b'name=' + label, b'fp=' + FINGERPRINT.encode('ascii'))
    if run:
        values += (f'run={run:016x}'.encode('ascii'),)
    # The first owner starts at offset 12. Its instance RDATA compresses
    # _ssh._tcp.local and the TXT/SRV owners compress the whole instance.
    ptr = record(dnssd.SERVICE, 12, bytes((len(label),)) + label + b'\xc0\x0c', ttl=0 if end else 120)
    offset = dnssd.HEADER.size + len(dnssd.encode_name(dnssd.SERVICE)) + dnssd.RR.size
    owner = bytes((0xc0, offset))
    packet = reply(ptr, record(owner, 33, b'\0\0\0\0' + port.to_bytes(2, 'big') + dnssd.encode_name(target),
                               flush=True), record(owner, 16, txt(*values), flush=True))
    return packet, reply(record(target, 1, socket.inet_aton(LOOPBACK), flush=True))


class Responder:
    """Serve compressed PTR, SRV and TXT answers and a separate A response on a loopback socket."""

    def __enter__(self):
        self.server = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.server.bind((LOOPBACK, 0))
        self.server.settimeout(2)
        self.address = self.server.getsockname()
        self.error = None
        self.thread = threading.Thread(target=self.respond)
        self.thread.start()
        return self

    def respond(self):
        try:
            query, caller = self.server.recvfrom(dnssd.PACKET_BYTES)
            name, _ = dnssd.read_name(query, dnssd.HEADER.size)
            assert name == dnssd.SERVICE
            for name, epoch, port in (('sunstone-1', RUN, 2222), ('sunstone-2', OTHER_RUN, 22), ('onsite', None, 22)):
                for packet in board(name, epoch, port):
                    self.server.sendto(packet, caller)
        except Exception as error:
            self.error = error

    @staticmethod
    def browser_socket():
        udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        udp.bind((LOOPBACK, 0))
        return udp

    def __exit__(self, kind, error, traceback):
        self.thread.join()
        self.server.close()
        if self.error is not None and kind is None:
            raise AssertionError('fake responder failed') from self.error


class CLI(unittest.TestCase):
    def setUp(self):
        self.entry = OUTPUT / 'entries/1-00000000'
        self.prepared = self.entry / 'run/bundle/prepared.json'
        self.prepared.parent.mkdir(parents=True, exist_ok=True)
        (self.entry / 'entry.json').write_text('{}')
        self.prepared.write_text(json.dumps({'epoch': RUN}))
        self.key = OUTPUT / 'client'
        self.key.write_text('test fixture')
        self.authorized = b'ssh-ed25519 ' + base64.b64encode(BLOB) + b'\n'
        self.key.with_suffix('.pub').write_bytes(self.authorized)
        self.image = OUTPUT / 'fixed.elf'
        self.image.write_bytes(b'fixture')

    def test_listing_prints_distinct_records_without_addresses_when_redirected(self):
        with Responder() as peer, patch.object(dnssd, 'GROUP', peer.address), \
                patch.object(dnssd, 'multicast_socket', peer.browser_socket), redirect_stdout(StringIO()) as output:
            self.assertEqual(sunstone.main(['boards', '--wait', '0.5']), 0)
        rows = output.getvalue().splitlines()
        self.assertEqual(rows, [f'onsite.local  -  {FINGERPRINT}',
                                f'sunstone-1.local  {RUN:016x}  {FINGERPRINT}',
                                f'sunstone-2.local  {OTHER_RUN:016x}  {FINGERPRINT}'])

    def test_interactive_launch_selects_epoch_and_execs_pinned_ssh(self):
        invocations = []

        def run(command, stage, **kwargs):
            first = command.index('--input')
            name, _, path = command[first + 1].partition('=')
            self.assertEqual((name, Path(path).read_bytes()), ('authorized_keys', self.authorized))
            name, _, path = command[command.index('--input', first + 1) + 1].partition('=')
            self.assertEqual((name, Path(path).read_bytes()), ('mode', b'bench-v1'))
            invocations.append(command)
            if 'submit' in command:
                return str(self.entry / 'run/result.json') + '\n'
            return None

        def scan(address, port):
            self.assertEqual((address, port), (LOOPBACK, 2222))
            return BLOB

        with Responder() as peer, patch.object(dnssd, 'GROUP', peer.address), \
                patch.object(dnssd, 'multicast_socket', peer.browser_socket), \
                patch.object(sunstone, 'BUILD', OUTPUT), patch.object(sunstone, 'run', run), \
                patch.object(ssh, 'scan_key', scan), patch.object(os, 'execvp') as execute, patch.dict(os.environ, SUNSTONE_WIFI_PROFILE='test-profile'):
            self.assertEqual(sunstone.main(['ssh', '--port', '3-3', '--key', str(self.key),
                                            '--image', str(self.image), '--state', str(self.prepared),
                                            '--minutes', '2', '--wait', '1']), 0)
        check, submit = invocations
        # The runner's limit covers OS setup, radio startup, the login, the address fence and radio cleanup; check and
        # submit carry the same plan.
        for command in (check, submit):
            self.assertEqual(command[command.index('--run-seconds') + 1], str(3 + 120 + 120 + 1 + 3))
        self.assertNotIn('--run-us', check)
        self.assertEqual(check[3], 'check')
        self.assertEqual(submit[3], 'submit')
        self.assertEqual(submit[submit.index('--port') + 1], '3-3')
        self.assertIn('--no-wait', submit)
        self.assertEqual(submit[submit.index('--wifi') + 1], 'test-profile')
        work = Path(check[check.index('--evidence') + 1]).parent
        self.assertFalse(work.exists())
        self.assertIn('120 s for login', submit[submit.index('--hypothesis') + 1])
        executable, command = execute.call_args.args
        self.assertEqual(executable, 'ssh')
        self.assertEqual(command[-1], 'board@sunstone-1.local')
        self.assertIn('HostName=' + LOOPBACK, command)
        self.assertIn('KnownHostsCommand=/bin/echo sunstone-board ssh-ed25519 ' +
                      base64.b64encode(BLOB).decode('ascii'), command)
        self.assertIn('StrictHostKeyChecking=yes', command)
        self.assertIn('UserKnownHostsFile=/dev/null', command)
        self.assertIn('GlobalKnownHostsFile=/dev/null', command)

    def test_refuses_mismatched_key_without_invoking_ssh(self):
        board = dnssd.Board('board', RUN, FINGERPRINT, 22, (LOOPBACK,))
        with patch.object(subprocess, 'run', return_value=subprocess.CompletedProcess(
                ['ssh-keyscan'], 0, b'server ssh-ed25519 ' + base64.b64encode(BLOB[:-1] + b'?') + b'\n')), \
                self.assertRaisesRegex(ssh.SSHError, 'fingerprint differs'):
            ssh.ssh_command(board)

    def test_exits_when_the_run_finishes_before_discovery(self):
        result = self.entry / 'run/result.json'
        result.write_text('{}')
        try:
            with self.assertRaisesRegex(ssh.SSHError, 'ended before login'):
                ssh.Entry(self.entry).discover(0.5)
        finally:
            result.replace(result.with_name('test-completed.json'))


class Console(unittest.TestCase):
    def test_usb_output(self):
        import usb0_console as usb
        args = argparse.Namespace(command='info', timeout=2, port=None)
        for offset in (3, 4):
            with patch.object(sunstone, 'usb_session') as session, patch('sys.stdout') as stdout:
                stdout.buffer = BytesIO()
                channel = session.return_value.__enter__.return_value
                channel.late_poll = channel.dead = False
                channel.receive.side_effect = [(usb.OUTPUT, 0, 0, b'abc'), (usb.DONE, 7, offset, b'd')]
                if offset == 3:
                    self.assertEqual(sunstone.usb_run(args), 7)
                    self.assertEqual(stdout.buffer.getvalue(), b'abcd')
                else:
                    with self.assertRaisesRegex(ValueError, 'offset 4 follows 3 bytes'):
                        sunstone.usb_run(args)
                    self.assertEqual(stdout.buffer.getvalue(), b'abc')
                    channel.reset.assert_called_once()

    def test_bridge_exit(self):
        import mpremote_ssh
        launch = subprocess.Popen

        def peer(command, **kwargs):
            nonlocal child
            child = launch([sys.executable, '-B', '-c', code], **kwargs)
            return child

        def client(args):
            if status == 255:
                child.wait(timeout=2)
                return 1
            return 7

        child = None
        for code, status in [('raise SystemExit(255)', 255), ('import sys; sys.stdin.read()', 7)]:
            with (patch.object(sys, 'argv', ['mpremote_ssh', 'board']), patch('subprocess.Popen', peer),
                  patch('subprocess.call', client),
                  redirect_stderr(StringIO()) as errors):
                self.assertEqual(mpremote_ssh.main(), status)
                self.assertEqual('SSH exited with status 255' in errors.getvalue(), status == 255)
                self.assertIsNotNone(child.returncode)


class USBSetup(unittest.TestCase):
    def test_one_session_and_partial_save(self):
        import usb0_console
        args = argparse.Namespace(port=None, name='board', locale='en_US', key=None, ssid='private')
        events = []

        @contextmanager
        def lock(node):
            events.append(('lock', node))
            try:
                yield node
            finally:
                events.append(('unlock', node))

        def command(connection, data, deadline):
            self.assertIs(connection, channel.return_value)
            field = data.split()[1]
            events.append(field)
            if field == b'locale' and failure:
                if failure == 'lost':
                    raise usb0_console.Gone('device left')
                return 1, b'the card is read-only\n'
            return 0, b'saved\n'

        for failure in (None, 'read-only', 'lost'):
            events.clear()
            stdout, stderr = StringIO(), StringIO()
            with (patch.object(sunstone, 'usb_access') as load, patch('usb_guard.port_refusal', return_value=None) as guard,
                  patch('usb0_console.Channel') as channel, patch('usb0_console.run_command', command),
                  patch('getpass.getpass', return_value='secret-passphrase'), redirect_stdout(stdout), redirect_stderr(stderr)):
                access = load.return_value
                access.discover.return_value = 'board-node'
                access.target.return_value = Path('3-3')
                access.board_lock.side_effect = lock
                channel.return_value.close.side_effect = lambda: events.append('close')
                if failure == 'lost':
                    with self.assertRaisesRegex(ValueError, 'do not retry'):
                        sunstone.usb_setup(args)
                elif failure:
                    self.assertEqual(sunstone.usb_setup(args), 1)
                    self.assertIn('card is read-only', stdout.getvalue())
                else:
                    self.assertEqual(sunstone.usb_setup(args), 0)
                    self.assertFalse(stderr.getvalue())
                guard.assert_called_once_with('3-3')
                access.discover.assert_called_once_with(None, revision=access.OS_REVISION)
                channel.assert_called_once_with('board-node')
            fields = [b'name', b'locale'] if failure else [b'name', b'locale', b'wifi']
            self.assertEqual(events, [('lock', 'board-node'), *fields, 'close', ('unlock', 'board-node')])
            if failure:
                self.assertIn('Confirmed saves: name. Check locale before continuing. Not attempted: wifi.', stderr.getvalue())
            self.assertNotIn('private', stdout.getvalue() + stderr.getvalue())


class DNS(unittest.TestCase):
    def test_malformed_compression_and_txt(self):
        for packet in (b'\xc0\x00', b'\x01x\xc0\x00', b'\xc0\x02', b'\x40'):
            with self.assertRaises(ValueError):
                dnssd.read_name(packet, 0)
        self.assertIsNone(dnssd.text_fields(b'\xffx'))
        self.assertIsNone(dnssd.text_fields(txt(b'name=board', b'run=0000000000000000',
                                                b'fp=' + FINGERPRINT.encode('ascii'))))
        self.assertIsNone(dnssd.text_fields(txt(b'name=x.y', b'fp=' + FINGERPRINT.encode('ascii'))))

    def test_goodbye_and_cache_expiry(self):
        records = dnssd.Records()
        for packet in board('board', RUN, 22):
            records.update(packet, 1)
        self.assertEqual([r.run for r in records.scan()[0]], [RUN])
        goodbye, _ = board('board', RUN, 22, end=True)
        records.update(goodbye, 10)
        records.expire(11)
        self.assertEqual(records.scan()[0], [])
        records.expire(131)
        self.assertFalse(records.sets)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    OUTPUT = parser.parse_args().output
    OUTPUT.mkdir(parents=True, exist_ok=True)
    unittest.main(argv=[sys.argv[0]], verbosity=2)
