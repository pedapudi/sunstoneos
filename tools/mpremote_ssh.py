#!/usr/bin/env python3
"""Run mpremote through OpenSSH or a SunstoneOS DNS-SD service.

    python3 tools/mpremote_ssh.py my-board exec 'import sunstone; print(list(sunstone.iter("cpu")))'

With --discover, resolve the board's name over DNS-SD and pin its advertised key.
--entry narrows that lookup to one board queue run. Otherwise OpenSSH reads the
user's authentication and host key configuration. A local raw PTY gives mpremote
the serial interface it expects. With no commands, enter the interactive REPL.
"""
import argparse
from contextlib import contextmanager
import os
import pty
import subprocess
import sys
import tty


class SSHExit(OSError):
    def __init__(self, status):
        self.status = status
        super().__init__(f'SSH exited with status {status}' if status > 0 else f'SSH died from signal {-status}')


@contextmanager
def serial_bridge(command, stderr=None):
    master, slave = pty.openpty()
    peer = None
    try:
        try:
            tty.setraw(slave)
            port = 'port:' + os.ttyname(slave)
            peer = subprocess.Popen(command, stdin=master, stdout=master, stderr=stderr)
        finally:
            # Only SSH should hold the master so its exit wakes a blocked serial reader.
            os.close(master)
        # Keep the slave open until mpremote has attached. With no slave reader, the
        # interpreter's first read of the master returns EIO during process startup.
        yield port
        # Sample before closing the slave or signalling SSH. Both can end a healthy session.
        status = peer.poll()
        if status:
            raise SSHExit(status)
    finally:
        os.close(slave)
        if peer is not None:
            if peer.poll() is None:
                peer.terminate()
            try:
                peer.wait(timeout=2)
            except subprocess.TimeoutExpired:
                peer.kill()
                peer.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mpremote', default='mpremote', help='mpremote executable')
    parser.add_argument('--discover', action='store_true', help='look up the board name over DNS-SD and pin its key')
    parser.add_argument('--entry', help='match the named board in this board queue run')
    parser.add_argument('--key', help='private key for a discovered board')
    parser.add_argument('host', help='board name or OpenSSH host alias')
    parser.add_argument('command', nargs=argparse.REMAINDER, help='mpremote command and arguments')
    args = parser.parse_args()
    base = ['ssh', args.host]
    discovered = args.entry or args.discover
    if discovered:
        from dnssd import BROWSE_SECONDS
        from sunstone_ssh import Entry, SSHError, WAIT_SECONDS, find, ssh_command
        try:
            board = Entry(args.entry).discover(WAIT_SECONDS, args.host) if args.entry else \
                find(BROWSE_SECONDS, name=args.host)
            _, base = ssh_command(board, args.key)
        except SSHError as error:
            parser.exit(1, f'mpremote_ssh: {error}\n')
        except OSError as error:
            parser.exit(1, 'mpremote_ssh: ' + (error.strerror or type(error).__name__) + '\n')
    elif args.key:
        base[1:1] = ['-i', args.key]
    stderr = subprocess.DEVNULL if discovered and not sys.stderr.isatty() else None
    try:
        with serial_bridge([*base[:-1], '-T', '--', base[-1], 'python --raw'], stderr=stderr) as port:
            return subprocess.call([args.mpremote, 'connect', port, *(args.command or ['repl'])])
    except SSHExit as error:
        print(f'mpremote_ssh: {error}', file=sys.stderr)
        return error.status if error.status > 0 else 128 - error.status


if __name__ == '__main__':
    raise SystemExit(main())
