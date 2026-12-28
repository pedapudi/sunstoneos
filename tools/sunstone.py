#!/usr/bin/env python3
"""List SunstoneOS boards on the LAN, start an interactive bench login, or run a command over USB0."""
import argparse
import contextlib
from contextlib import contextmanager
import fcntl
import getpass
import hashlib
import importlib
from importlib.util import find_spec
import json
import math
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import time

import dnssd
from sunstone_ssh import CACHE, QUEUE, Entry, KEY_TYPE, SSHError, WAIT_SECONDS, decode_key, ssh_command


ROOT = Path(__file__).resolve().parents[1]
PYTHON = CACHE / 'venv/bin/python3'
BUILD = CACHE / 'build' / ROOT.name
TARGET = 'sunstone-a733-os-ssh-shell'
PORTS = ('3-1', '3-3')
DEFAULT_MINUTES = 5
DEFAULT_KEY = Path.home() / '.ssh/id_ed25519'
# The radio firmware's bootstrap bound (OS_RADIO_BOOTSTRAP_US, apps/os/radio_profile.c). The station then has no deadline
# of its own, so this is the budget for the network to come up, not a measured time.
STARTUP_SECONDS = 120
FENCE_SECONDS = 1  # Radio's ADDRESS_FENCE_BOUND_US, apps/os/board-radio.c.
RADIO_CLEANUP_SECONDS = 3  # Radio's FAILURE_SHUTDOWN_BOUND_US, apps/os/board-radio.c.
# Arm to the application's main(): EL3 startup and OS setup, 1.03 to 1.20 s measured on the 2026-11-02 runs, with margin.
SETUP_SECONDS = 3
REFERENCE = 'docs/designs/board-setup.md#stages'


def positive_int(text):
    number = int(text)
    if number <= 0:
        raise argparse.ArgumentTypeError('give a positive number of minutes')
    return number


def duration(text):
    seconds = float(text)
    if not math.isfinite(seconds) or seconds <= 0:
        raise argparse.ArgumentTypeError('give a positive, finite number of seconds')
    return seconds


def boards(args):
    found = dnssd.browse(args.wait)
    show_addresses = sys.stdout.isatty()
    for board in sorted(found, key=lambda board: (board.name.casefold(), board.run or 0)):
        epoch = f'{board.run:016x}' if board.run else '-'
        endpoint = '  ' + ', '.join(f'{address}:{board.port}' for address in board.addresses) if show_addresses else ''
        print(f'{board.name}.local  {epoch}  {board.fingerprint}{endpoint}')


def tool(name, *args):
    return [str(PYTHON), '-B', str(ROOT / 'tools' / name), *map(str, args)]


def run(command, stage, *, output=None, env=None):
    # A runner error can mention the network. Show its diagnostics on a
    # terminal only, and retain neither stderr nor the child command on failure.
    console = sys.stderr.isatty()
    completed = subprocess.run(command, stdout=output, stderr=None if console else subprocess.DEVNULL,
                               env=env, text=True)
    if completed.returncode:
        raise SSHError(f'{stage} failed with exit status {completed.returncode}.')
    return completed.stdout


@contextmanager
def bench_image(image):
    if image is not None:
        yield image.resolve(strict=True)
        return
    BUILD.mkdir(parents=True, exist_ok=True)
    # Hold this through submission, which freezes this ELF and its metadata.
    # Two ports can submit together without rebuilding an image in use.
    with (BUILD / 'bench-build.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        # One image for both bench runs, with and without card writes.
        build = BUILD / 'bench-image'
        run(tool('configure.py', ROOT, build, '-DSUNSTONE_A733_OS=ON', '-DSUNSTONE_IRQ_FP_UNSAVED=ON',
                 '-DSUNSTONE_APPLICATION=ssh-shell'),
            'Configuring the shell image', output=sys.stderr)
        llvm = CACHE / 'host/usr/lib/llvm-21/bin'
        env = dict(os.environ, PATH=str(llvm) + os.pathsep + os.environ.get('PATH', ''))
        run(['cmake', '--build', str(build), '--target', TARGET, '-j8'],
            'Building the shell image', output=sys.stderr, env=env)
        yield build / (TARGET + '.elf')


def public_key(private):
    try:
        fields = private.with_name(private.name + '.pub').read_bytes().split()
        if len(fields) < 2 or fields[0] != KEY_TYPE:
            raise ValueError()
        decode_key(fields[1])
    except (OSError, ValueError):
        raise SSHError('An OpenSSH Ed25519 .pub file is required beside the private key.') from None
    return b' '.join(fields[:2]) + b'\n'


def last_capture(port):
    """An offline admission specimen from the requested USB port."""
    for state in sorted((QUEUE / 'entries').glob('*/run/state-after.json'), reverse=True):
        try:
            with state.open() as stream:
                saved = json.load(stream)
            if saved.get('port') == port and saved.get('words'):
                return state
        except (FileNotFoundError, ValueError):
            continue
    raise SSHError(f'No saved runner capture for port {port}. Supply an offline capture with --state.')


def submit(image, args, authorized, seconds):
    BUILD.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix='bench-run-', dir=BUILD))
    keys = work / 'authorized_keys'
    keys.write_bytes(authorized)
    mode = work / 'mode'
    mode.write_bytes(b'bench-v1')

    # The runner's limit for the run (board.py --run-seconds): OS setup, radio startup, the requested login interval,
    # the address fence and radio cleanup. The run itself has no length; at the limit the runner sends `reboot usb`.
    run_s = SETUP_SECONDS + STARTUP_SECONDS + seconds + FENCE_SECONDS + RADIO_CLEANUP_SECONDS
    # The image reads them as /input/authorized_keys and /input/mode on the bench volume.
    inputs = ['--input', f'authorized_keys={keys}', '--input', f'mode={mode}']
    plan = [str(image), '--kind', 'cpu-return', '--port', args.port, '--reference', REFERENCE,
            '--run-seconds', str(run_s), '--decode-application', '--radio-stage-limit', '8', '--wifi', args.wifi]
    plan.extend(map(str, inputs))
    run(tool('board.py', 'check', *plan, '--state', args.state or last_capture(args.port),
             '--evidence', work / 'check'), 'Checking board admission', output=subprocess.DEVNULL)

    hypothesis = (f'Expect one SSH service for the queued epoch and a clean return after the last login ends. '
                  f'Budget {STARTUP_SECONDS} s for radio startup, {seconds} s for login, '
                  f'{FENCE_SECONDS} s to fence the network, {RADIO_CLEANUP_SECONDS} s for radio cleanup '
                  f'and {SETUP_SECONDS} s for OS setup. '
                  f'The runner sends `reboot usb` {run_s} s after launch if the login has not ended.')
    if args.hypothesis:
        hypothesis = args.hypothesis.read_text().strip() + '\n' + hypothesis
    result = run(tool('board.py', 'submit', *plan, '--worker', 'sunstone-ssh', '--hypothesis', hypothesis, '--no-wait'),
                 'Submitting the shell run', output=subprocess.PIPE)
    lines = result.splitlines()
    if not lines or not Path(lines[-1]).is_absolute() or Path(lines[-1]).name != 'result.json':
        raise SSHError('Board runner did not return the queued result path.')
    entry = Entry(lines[-1])
    # The queue froze both inputs before reporting the entry. Preserve scratch on admission failure.
    try:
        shutil.rmtree(work)
    except OSError as error:
        print(f'Could not remove {work}: {error}', file=sys.stderr)
    return entry


def ssh(args):
    if not args.wifi:
        raise SSHError('Pass --wifi with the runner profile.')
    private = args.key.expanduser().absolute()
    if private.suffix == '.pub':
        private = private.with_suffix('')
    authorized = public_key(private)
    seconds = args.minutes * 60
    with bench_image(args.image) as image:
        entry = submit(image, args, authorized, seconds)
    print(f'Queued run {entry.id} on port {args.port}. Waiting for its SSH service.', file=sys.stderr)
    board = entry.discover(args.wait)
    _, command = ssh_command(board, private)
    if args.tty:
        command[1:1] = ['-tt']
    # OpenSSH diagnostics can include the numeric endpoint. Interactive
    # transport details stay on the terminal.
    if not sys.stderr.isatty():
        command[1:1] = ['-o', 'LogLevel=QUIET']
    os.execvp(command[0], command)


def usb_access():
    import importlib.util
    spec = importlib.util.spec_from_file_location('sunstone_usb_access', ROOT / 'tools/usb-access.py')
    access = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(access)
    return access


@contextmanager
def usb_session(port, reboot=None):
    """Bind discovery, health checks and the entire command sequence to one locked port."""
    import usb0_console
    import usb_guard
    access = usb_access()
    node = access.discover(port, revision=access.OS_REVISION)
    try:
        with access.board_lock(node):
            port = access.target(node).name
            refusal = usb_guard.port_refusal(port)
            if refusal:
                raise ValueError(refusal)
            churn = usb_guard.a733_reenumeration(port, 'console ' + reboot, 1) if reboot else contextlib.nullcontext()
            with churn, contextlib.closing(usb0_console.Channel(node)) as channel:
                yield channel
    except BlockingIOError as error:
        raise ValueError(f'{error.strerror}; a board run holds the port, so try again when it ends') from None
    except usb0_console.Refused as error:
        raise ValueError(f'the OS refused the command: {error}') from None
    except (usb0_console.Unresponsive, usb0_console.Gone) as error:
        raise ValueError(f'{error}; do not retry: pause the port (tools/board.py stop) and tell the owner') from None
    except TimeoutError as error:
        raise ValueError(str(error)) from None


def usb_run(args):
    import usb0_console
    data = usb0_console.command_bytes(args.command)
    words = args.command.split()
    reboot = ' '.join(words) if words[:1] == ['reboot'] else None

    def write(page):
        sys.stdout.buffer.write(page)
        sys.stdout.buffer.flush()

    with usb_session(args.port, reboot) as channel:
        return usb0_console.stream_command(channel, data, time.monotonic() + args.timeout, write)


def usb_setup(args):
    """Give a running board its network, login key, name and locale over the cable (apps/os/console-setup.c)."""
    import sunstone_card
    lines = []
    if args.name:
        lines.append(['setup', 'name', args.name])
    if args.locale:
        lines.append(['setup', 'locale', args.locale])
    if args.key:
        lines.append(['setup', 'key', *sunstone_card.public_configuration(args.key)[sunstone_card.SSH_KEYS].decode().split()])
    if args.ssid:
        wifi = importlib.import_module('wifi-credential')
        ssid = wifi.check_ssid(args.ssid)
        passphrase = wifi.check_passphrase(getpass.getpass(f'Passphrase of {ssid}: '))
        # The board keeps the derived key in a file, named after the network where a file can be.
        name = ssid if re.fullmatch(r'[A-Za-z0-9]([A-Za-z0-9_.-]{0,38}[A-Za-z0-9_-])?', ssid) \
            else 'net-' + hashlib.sha256(ssid.encode()).hexdigest()[:12]
        lines.append(['setup', 'wifi', name, ssid, wifi.pmk(passphrase, ssid).hex()])
    if not lines:
        raise ValueError('Give at least one of --ssid, --key, --name and --locale.')
    import usb0_console
    commands = [(words[1], usb0_console.command_bytes(shlex.join(words))) for words in lines]
    fields = [field for field, _ in commands]
    with usb_session(args.port) as channel:
        for index, (field, data) in enumerate(commands):
            print(field + ': ', end='', flush=True)
            status = None
            try:
                status, reply = usb0_console.run_command(channel, data, time.monotonic() + 30)
                print(reply.decode(errors='replace'), end='', flush=True)
                if status == 127:
                    raise ValueError('This image lacks USB setup. Build with -DSUNSTONE_MANAGEMENT=usb.')
                if status:
                    return 1
            finally:
                if status != 0:
                    print(f"Confirmed saves: {', '.join(fields[:index]) or 'none'}. "
                          f"Check {field} before continuing. Not attempted: {', '.join(fields[index + 1:]) or 'none'}.",
                          file=sys.stderr)
    return 0


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__)
    sub = p.add_subparsers(dest='action', required=True)
    listing = sub.add_parser('boards', help='list boards that advertise SSH on the LAN')
    listing.add_argument('--wait', default=dnssd.BROWSE_SECONDS, type=duration, metavar='SECONDS')
    listing.set_defaults(action=boards)
    login = sub.add_parser('ssh', help='start and log in to a returning SSH run')
    login.add_argument('--port', choices=PORTS, required=True, help='USB port in the board queue')
    login.add_argument('--minutes', type=positive_int, default=DEFAULT_MINUTES,
                       help='minutes to allow for login and shell use (default %(default)s)')
    login.add_argument('--key', type=Path, default=DEFAULT_KEY,
                       help='Ed25519 key with its .pub file (default ~/.ssh/id_ed25519)')
    login.add_argument('--wait', default=WAIT_SECONDS, type=duration, metavar='SECONDS',
                       help='how long to wait for the queued run to advertise SSH (default %(default)s)')
    login.add_argument('--wifi', default=os.environ.get('SUNSTONE_WIFI_PROFILE'),
                       help='runner Wi-Fi profile (default from SUNSTONE_WIFI_PROFILE)')
    login.add_argument('--tty', action='store_true', help='force a terminal even when stdin is a pipe')
    login.add_argument('--hypothesis', type=Path, help='append an experiment prediction to the queue record')
    login.add_argument('--image', type=Path, help='use a built returning ssh-shell ELF')
    login.add_argument('--state', type=Path, help='use this saved board runner capture for offline admission')
    login.set_defaults(action=ssh)
    over_usb = sub.add_parser('usb', help='talk to a running OS over USB0')
    over_usb.add_argument('--port', choices=PORTS, help='USB port of the board (default: the only OS device attached)')
    usb_actions = over_usb.add_subparsers(dest='usb_action', required=True)
    run = usb_actions.add_parser('run', help='run one shell command, such as info or log, and print its output')
    run.add_argument('command', help='the command line, quoted as one argument')
    run.add_argument('--timeout', default=10, type=duration, metavar='SECONDS',
                     help='how long the command may run (default %(default)s)')
    run.set_defaults(action=usb_run)
    setup = usb_actions.add_parser('setup', help='give the board its Wi-Fi network, login key, name and locale')
    setup.add_argument('--ssid', help='Wi-Fi network to join; asks for its passphrase')
    setup.add_argument('--key', type=Path, metavar='PUB', help='OpenSSH Ed25519 public key that may log in')
    setup.add_argument('--name', help='board name: it answers at NAME.local')
    setup.add_argument('--locale', metavar='ll_CC', help='locale such as en_US, or en, or none to remove it; its territory selects '
                        'the Wi-Fi rules, so it must be where the board is: channels it permits to initiate on are probed, '
                        'not only listened to')
    setup.set_defaults(action=usb_setup)
    if find_spec('sunstone_card') is not None:
        import sunstone_card
        sunstone_card.add_parser(sub)
    args = p.parse_args(argv)
    try:
        status = args.action(args)
    except (SSHError, ValueError, RuntimeError) as error:
        p.exit(1, f'sunstone: {error}\n')
    except OSError as error:
        p.exit(1, 'sunstone: ' + (error.strerror or type(error).__name__) + '\n')
    except KeyboardInterrupt:
        return 130
    return status if isinstance(status, int) else 0


if __name__ == '__main__':
    sys.exit(main())
