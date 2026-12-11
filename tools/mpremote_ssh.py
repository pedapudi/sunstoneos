#!/usr/bin/env python3
"""Run mpremote through an OpenSSH host or configured host alias.

    python3 tools/mpremote_ssh.py my-board exec 'import sunstone; print(list(sunstone.iter("cpu")))'

With no mpremote commands, enter the interactive REPL. OpenSSH reads the user's regular authentication
and host key configuration. A local raw PTY gives mpremote the serial interface it expects.
"""
import argparse
from contextlib import contextmanager
import os
import pty
import subprocess
import tty


@contextmanager
def serial_bridge(command, stderr=None):
    master, slave = pty.openpty()
    peer = None
    try:
        tty.setraw(slave)
        peer = subprocess.Popen(command, stdin=master, stdout=master, stderr=stderr)
        # Keep the slave open until mpremote has attached. With no slave reader, the
        # interpreter's first read of the master returns EIO during process startup.
        yield 'port:' + os.ttyname(slave)
    finally:
        os.close(master)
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
    parser.add_argument('host', help='OpenSSH host')
    parser.add_argument('command', nargs=argparse.REMAINDER, help='mpremote command and arguments')
    args = parser.parse_args()
    with serial_bridge(['ssh', '-T', '--', args.host, 'python --raw']) as port:
        return subprocess.call([args.mpremote, 'connect', port, *(args.command or ['repl'])])


if __name__ == '__main__':
    raise SystemExit(main())
