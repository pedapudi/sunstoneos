#!/usr/bin/env python3
"""List SunstoneOS boards on the LAN, start an interactive bench login, or run a command over USB0."""
import argparse
import contextlib
from contextlib import contextmanager
import fcntl
import hashlib
from importlib.util import find_spec
import json
import math
import os
from pathlib import Path
import subprocess
import sys
import tempfile

import dnssd
from session_lifetime import derive, US
from storage_bounds import encode_scratch, scratch_cards
from sunstone_ssh import CACHE, QUEUE, Entry, KEY_TYPE, SSHError, WAIT_SECONDS, decode_key, ssh_command


ROOT = Path(__file__).resolve().parents[1]
PYTHON = CACHE / 'venv/bin/python3'
BUILD = CACHE / 'build' / ROOT.name
TARGET = 'sunstone-a733-os-ssh-shell'
PORTS = ('3-1', '3-3')
DEFAULT_MINUTES = 5
DEFAULT_KEY = Path.home() / '.ssh/id_ed25519'
STARTUP_SECONDS = 50  # Returning radio's startup bound, apps/board/radio_profile.c.
FENCE_SECONDS = 1  # Radio's ADDRESS_FENCE_BOUND_US, apps/board/radio.c.
RADIO_CLEANUP_SECONDS = 3  # Radio's FAILURE_SHUTDOWN_BOUND_US, apps/board/radio.c.
RETURN_SECONDS = 5  # The typed session's default return reserve, apps/os/host.py.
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
        # One image for both: a session that grants card writes makes its card files writable.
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

    # Budget radio startup and its address fence around the requested login
    # interval. The session builder adds OS startup/setup and return reserve.
    run_s = STARTUP_SECONDS + seconds + FENCE_SECONDS + RADIO_CLEANUP_SECONDS
    reserve = RETURN_SECONDS * US
    lifetime = derive(run_s * US, reserve)
    inputs = ['--input', keys, '--input', mode]
    plan = [str(image), '--kind', 'cpu-return', '--port', args.port, '--reference', REFERENCE,
            '--template', str(work / 'session/template'), '--decode-application', '--radio-stage-limit', '8']
    if args.wifi:
        plan.extend(('--wifi', args.wifi))
    devices = []
    if args.scratch_card:
        cards = [(cid, record['partition']) for cid, record in scratch_cards().items()
                 if record.get('port') == args.port]
        if len(cards) != 1:
            raise SSHError('The selected port needs exactly one registered scratch card.')
        cid, partition = cards[0]
        bounds = work / 'bounds'
        bounds.write_bytes(encode_scratch(tuple(partition), cid))
        desc = work / 'image.board.json'
        with image.open('rb') as elf:
            digest = hashlib.file_digest(elf, 'sha256').hexdigest()
        desc.write_text(json.dumps({'image_sha256': digest,
                                   'storage_scratch': {'card_cid': cid, 'partition': partition}}) + '\n')
        inputs = ['--input', bounds, *inputs]
        devices = ['--device', 'radio', '--device', 'bluetooth', '--device', 'card-write', '--device-profile', 'radio-scan']
        plan.extend(('--storage-write', '--approved-by', 'coordinator', '--descriptor', str(desc),
                     *map(str, inputs)))
    run(tool('session.py', 'build', image, '--out', work / 'session', *inputs, *devices,
             '--clock-grant', '--run-us', run_s * US, '--return-reserve-us', reserve, '--result-bytes', 48),
        'Building the bench session', output=sys.stderr)
    run(tool('board.py', 'check', *plan, '--state', args.state or last_capture(args.port),
             '--evidence', work / 'check'), 'Checking board admission', output=subprocess.DEVNULL)

    hypothesis = (f'Expect one SSH service for the queued epoch and a clean return after the last login ends. '
                  f'Budget {STARTUP_SECONDS} s for radio startup, {seconds} s for login, '
                  f'{FENCE_SECONDS} s to fence the network, {RADIO_CLEANUP_SECONDS} s for radio cleanup '
                  f'and {RETURN_SECONDS} s for return. '
                  f'The typed session sets the watchdog lifetime to {lifetime} s, including OS setup.')
    if args.hypothesis:
        hypothesis = args.hypothesis.read_text().strip() + '\n' + hypothesis
    (work / 'hypothesis.txt').write_text(hypothesis + '\n')
    result = run(tool('board.py', 'submit', *plan, '--worker', 'sunstone-ssh', '--hypothesis', hypothesis, '--no-wait'),
                 'Submitting the shell run', output=subprocess.PIPE)
    lines = result.splitlines()
    if not lines or not Path(lines[-1]).is_absolute() or Path(lines[-1]).name != 'result.json':
        raise SSHError('Board runner did not return the queued result path.')
    return Entry(lines[-1])


def ssh(args):
    if not args.wifi and not args.scratch_card:
        raise SSHError('Pass --wifi with the runner profile or use an approved scratch card.')
    private = args.key.expanduser().absolute()
    if private.suffix == '.pub':
        private = private.with_suffix('')
    authorized = public_key(private)
    # Validate the session's supported bound before starting a build.
    seconds = args.minutes * 60
    derive((STARTUP_SECONDS + seconds + FENCE_SECONDS + RADIO_CLEANUP_SECONDS) * US, RETURN_SECONDS * US)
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


def usb_run(args):
    """Run one command on the OS over USB0 under the port's board lock (tools/usb0_console.py). A runner that holds the
    lock, such as a board.py run, makes this refuse; the two never share the device."""
    import importlib.util
    spec = importlib.util.spec_from_file_location('sunstone_usb_access', ROOT / 'tools/usb-access.py')
    access = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(access)
    sys.path.insert(0, str(ROOT / 'tools'))
    import usb0_console
    import usb_guard
    refusal = usb_guard.port_refusal(args.port)
    if refusal:
        raise ValueError(refusal)
    node = access.discover(args.port, revision=access.OS_REVISION)
    out = sys.stdout.buffer
    # `reboot` and `reboot usb` re-enumerate the board once (the OS leaves; the card's OS or FEL comes): an event in the
    # shared churn budget (tools/usb_guard.py), like the runner's.
    words = args.command.split()
    churn = usb_guard.a733_reenumeration(args.port, 'console ' + ' '.join(words), 1) if words[:1] == ['reboot'] \
        else contextlib.nullcontext()
    try:
        with access.board_lock(node) as node, churn:
            status, _ = usb0_console.run(node, args.command, args.timeout, output=lambda data: (out.write(data), out.flush()))
    except BlockingIOError as error:
        raise ValueError(f'{error.strerror}; a board run holds the port, so try again when it ends') from None
    except usb0_console.Refused as error:
        raise ValueError(f'the OS refused the command: {error}') from None
    except (usb0_console.Unresponsive, usb0_console.Gone) as error:
        raise ValueError(f'{error}; do not retry: pause the port (tools/board.py stop) and tell the owner') from None
    except TimeoutError as error:
        raise ValueError(str(error)) from None
    return status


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
    login.add_argument('--scratch-card', action='store_true',
                       help='enable settings on the approved scratch card for this port')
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
