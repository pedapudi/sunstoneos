#!/usr/bin/env python3
"""Check the Wi-Fi credential path with a fake credential and no board.

A fake network lives in a temporary config directory under the output directory, never in ~/.config. The check shows:

- the PMK derivation matches the IEEE 802.11i test vectors, and the fingerprint is HMAC-SHA256 of the PMK under the label;
- `add` runs under a pseudo-terminal, never echoes the password, and writes the directory at 0700 and the file at 0600;
- `list` prints names and SSIDs only;
- a submission's record and the run's result carry the fingerprint only: the credential's name is the runner's input
  (the entry's options) and appears in no run evidence or refusal text; a dry-run launch writes the network file to its cluster in the
  modeled board's bench volume by readback, and no byte of the password or the PMK, raw, hex or base64, appears in any file of the queue, the entry, the
  ledger, state.json or the result;
- the scan fails when the PMK or the password is written into the entry (mutation);
- a missing file, a changed fingerprint, a bad file mode and a bad directory mode refuse the run before launch;
- the bench volume reserves the fixed /sunstone/wifi/network as zero bytes of the card file's size, the credential's
  name appears nowhere in the volume, and the plan names the file's cluster;
- the OS's card file size is the tool's, and the radio's card network list (apps/os/wifi_card.c) takes the files of
  /sunstone/wifi, refuses malformed ones, selects by priority, updates and forgets networks and wipes every record.

No device is opened.
"""
import argparse
import base64
import contextlib
import hashlib
import hmac
import io
import json
import os
from pathlib import Path
import pty
import re
import struct
import shutil
import subprocess
import sys
import types
from unittest.mock import patch

if not __debug__:
    raise RuntimeError('Checks require assertions.')
ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT/'tools'))
import board
import board_images as images

GATE_RUNS = [['--output', '{output}']]  # the live queue directory it reads is only compared before and after, never written
CONFIG_ENVIRONMENT = 'SUNSTONEOS_WIFI_CONFIG_DIR'
REAL_CONFIG = Path(os.path.expanduser('~'))/'.config/sunstoneos/wifi'
SSID, PASSWORD = 'SunstoneCheckNet', 'fake-pass-1103-xyz'
# Where the modeled bench volume's /sunstone/wifi/network file lies (tools/board_images.py bench_plan, plan['credential']).
WIFI_FILE = 0x44010000
rows = []


def snapshot_real_residue():
    """The live queue's credential-residue directory: names, times and digests. A check must leave it as it found it."""
    live = Path('~/.cache/sunstoneos/board-queue/credential-residue').expanduser()
    return {p.name: (p.stat().st_mtime_ns, hashlib.sha256(p.read_bytes()).hexdigest())
            for p in sorted(live.glob('*'))} if live.is_dir() else {}


def passed(name):
    rows.append(name)
    print('PASS', name)


def trash(path, label):
    """Never delete: move the file aside, inside the check's own output directory."""
    aside = Path(os.environ[CONFIG_ENVIRONMENT]).parent/'moved-aside'
    aside.mkdir(exist_ok=True)
    shutil.move(str(path), str(aside/('%s-%s' % (label, os.getpid()))))


def forms(wifi, entry):
    return wifi.secrets_of(entry)


def scan(root, needles):
    """Every file under root, byte for byte: the needles must be absent. Returns the number of files read."""
    count = 0
    for path in sorted(Path(root).rglob('*')):
        if path.is_file() and not path.is_symlink():
            data = path.read_bytes()
            count += 1
            for needle in needles:
                if needle in data:
                    raise AssertionError('secret bytes found in %s' % path)
    return count


def vector_cases(wifi):
    assert wifi.selftest() == 3
    for password, ssid, expected in wifi.VECTORS:
        assert wifi.pmk(password, ssid).hex() == expected
        # An independent PBKDF2-HMAC-SHA1 (RFC 8018) for the first block pair.
        mac = lambda key, data: hmac.new(key, data, hashlib.sha1).digest()
        out = b''
        for block in (1, 2):
            u = mac(password.encode(), ssid.encode()+block.to_bytes(4, 'big'))
            t = int.from_bytes(u, 'big')
            for _ in range(4095):
                u = mac(password.encode(), u)
                t ^= int.from_bytes(u, 'big')
            out += t.to_bytes(20, 'big')
        assert out[:32].hex() == expected
    key = wifi.pmk('password', 'IEEE')
    assert wifi.fingerprint(key) == hmac.new(b'sunstoneos wifi credential fingerprint v1', key, hashlib.sha256).digest()[:8].hex()
    assert len(wifi.fingerprint(key)) == 16
    passed('pmk-matches-ieee-802.11i-vectors-and-fingerprint-is-truncated-hmac')


def tool_cases(wifi, work):
    config = work/'config'
    tool = ROOT/'tools/wifi-credential.py'
    # add under a pseudo-terminal: the password is typed twice and is never echoed.
    environment = dict(os.environ, **{wifi.CONFIG_ENVIRONMENT: str(config)})
    answers = [SSID, PASSWORD, PASSWORD, 'y']
    child, descriptor = pty.fork()
    if child == 0:
        os.execve(sys.executable, [sys.executable, '-I', str(tool), 'add', 'home'], environment)
    transcript = b''
    typed = 0
    while True:
        try:
            chunk = os.read(descriptor, 4096)
        except OSError:
            break
        if not chunk:
            break
        transcript += chunk
        prompts = (b'SSID: ', b'Password (not shown): ', b'Password again: ', b'[y/N] ')
        while typed < len(answers) and transcript.rstrip(b'\0').endswith(prompts[typed]):
            os.write(descriptor, answers[typed].encode()+b'\n')
            typed += 1
            transcript += b'<typed>'
    _, status = os.waitpid(child, 0)
    assert os.waitstatus_to_exitcode(status) == 0 and typed == 4, transcript
    assert PASSWORD.encode() not in transcript, 'password echoed'
    entry = wifi.load('home', config)
    assert os.stat(config).st_mode & 0o777 == 0o700 and os.stat(config/'home.json').st_mode & 0o777 == 0o600
    assert entry['ssid'] == SSID and entry['pmk'] == wifi.pmk(PASSWORD, SSID) and entry['password'] == PASSWORD
    assert not [p for p in config.iterdir() if p.name != 'home.json'], 'a temporary file remained'
    assert wifi.fingerprint(entry['pmk']).encode() in transcript
    passed('add-prompts-never-echoes-and-writes-0700-0600-atomically')
    # Without a terminal the tool refuses and writes nothing.
    result = subprocess.run([sys.executable, '-I', str(tool), '--config-dir', str(work/'refused'), 'add', 'x'],
                            capture_output=True, text=True, stdin=subprocess.DEVNULL)
    assert result.returncode == 2 and 'own terminal' in result.stderr and not (work/'refused').exists()
    # The no-password variant stores no password.
    wifi.store('nopass', SSID, PASSWORD, False, config)
    assert 'password' not in json.loads((config/'nopass.json').read_text())
    listing = subprocess.run([sys.executable, '-I', str(tool), '--config-dir', str(config), 'list'], capture_output=True, text=True)
    assert listing.returncode == 0 and 'home' in listing.stdout and SSID in listing.stdout
    for needle in forms(wifi, entry):
        assert needle not in listing.stdout.encode()
    printed = subprocess.run([sys.executable, '-I', str(tool), '--config-dir', str(config), 'fingerprint', 'home'],
                             capture_output=True, text=True)
    assert printed.stdout.strip() == wifi.fingerprint(entry['pmk'])
    for bad in ('../x', '.x', 'a/b', '', 'x'*41):
        try:
            wifi.check_name(bad)
        except wifi.CredentialError:
            pass
        else:
            raise AssertionError('name accepted: %r' % bad)
    wifi.remove('nopass', config)
    assert not (config/'nopass.json').exists()
    passed('list-and-fingerprint-print-no-secret-and-names-are-validated')
    return config


def arguments(root, *extra):
    parser = argparse.ArgumentParser()
    board.run_options(parser, True)
    parser.add_argument('--evidence', type=Path)
    parser.add_argument('--worker', default='worker')
    parser.add_argument('--hypothesis', default='the credential reaches the board without entering the queue')
    image = root/'source.bin'
    image.write_bytes(b'MODEL ONLY - never launch')
    return parser.parse_args([str(image), '--port', '3-1', '--evidence', str(root/'run'), '--kind', 'probe',
                              '--reference', 'docs/board-runner.md#submit-a-frozen-image-and-hypothesis', *extra])


def run_arguments(command):
    parser = argparse.ArgumentParser()
    board.run_options(parser)
    parser.add_argument('--evidence', type=Path)
    return parser.parse_args(command[4:])


class Board:
    """A modeled FEL and board access: write-then-read transfers into sparse memory, nothing else."""
    def __init__(self):
        self.memory = {}
        self.node = Path('/MODEL/003/001')

    def identity(self, node): return [1, 1, 3, 4, 5]
    def target(self, node): return Path('/MODEL/3-1')
    def require_rom(self, node): pass

    def process(self, command, **keywords):
        arguments = command[3:]
        assert arguments[0] == 'write' and arguments[3] == 'read' and arguments[1] == arguments[4]
        data = Path(arguments[2]).read_bytes()
        self.memory[int(arguments[1], 0)] = data
        assert int(arguments[5]) == len(data)
        Path(arguments[6]).write_bytes(self.memory[int(arguments[4], 0)])
        return types.SimpleNamespace(returncode=0, stdout='', stderr='')


class Dry(board.Live):
    """Live with its device stages replaced; launch performs the credential delivery the real launch performs."""
    model = None

    def __init__(self, args, evidence, record):
        super().__init__(args, evidence, record, access=Dry.model, process=Dry.model.process)

    @contextlib.contextmanager
    def locked(self):
        yield self

    def sanity(self): self.node, self.identity = Dry.model.node, Dry.model.identity(None)
    def usb_source_off(self, *a, **k): pass
    def reset(self): pass
    def dram(self): pass
    def rails_at_target(self): return False   # the runner's FEL rails read finds nothing: the helper path
    def rails(self, phase='rails'): pass
    def prepare(self, info):
        return {'format': 'generic', 'uploads': [], 'credential': {'address': WIFI_FILE,
                                                                   'bytes': wifi_module().CARD_FILE_BYTES}}

    def launch(self, plan):
        self.deliver_credential(plan)
        self.record['launch_attempted'] = True
        return 'returned'

    def capture(self, plan): return {'payload': b'', 'report': {}, 'valid': True}


def wifi_module():
    return board.wifi_module()


def dry_run(queue, job, wifi, entry):
    """Claim the job and run it as the daemon's child would, with the modeled board."""
    Dry.model = Board()
    with patch.object(board, 'port_idle', return_value=True):
        claimed = queue.claim('3-1')
    if claimed is None:
        return queue.job(job['id'])['result'], None
    command = queue.runner_command(claimed, '3-1')
    assert '--wifi' in command and '--wifi-fingerprint' in command
    assert not [c for c in command if any(n in c.encode() for n in forms(wifi, entry))], 'secret on the runner command line'
    run = run_arguments(command)
    info = {'generic': True}
    stub = types.SimpleNamespace(verify_delivered=lambda a: None)
    real_load = images.load
    stubs = {'storage_bounds': stub}
    with patch.object(images, 'inspect', return_value=info), patch.object(images, 'policy'), \
         patch.object(board, 'application_inputs'), \
         patch.object(images, 'symbols', return_value={'os_wifi_card_load': (0x41000000, 4)}), \
         patch.object(images, 'load', side_effect=lambda n, p: stubs[n] if n in stubs else real_load(n, p)), \
         contextlib.redirect_stdout(io.StringIO()):
        result = board.run_image(run, backend=lambda a, e, r: Dry(a, e, r))
    queue.complete(job['id'], result)
    return result, Dry.model


# The fake credential's name in the forms a record would hold it: quoted in JSON, and as its file's name.
NAME_FORMS = ('"home"', 'home.json')


def no_name(*places):
    """Fail when a run's evidence (its directory) or the ledger holds the credential's name."""
    files = [f for p in places for f in ([p] if p.is_file() else sorted(p.rglob('*'))) if f.is_file()]
    assert files
    for f in files:
        text = f.read_bytes().decode('utf-8', 'replace')
        assert not any(form in text for form in NAME_FORMS), f


def queue_cases(wifi, config, work):
    entry = wifi.load('home', config)
    os.environ[wifi.CONFIG_ENVIRONMENT] = str(config)
    assert Path(wifi.config_directory()) != REAL_CONFIG
    root = work/'queue-case'
    root.mkdir()
    queue = board.Queue(root/'queue')
    args = arguments(root, '--wifi', 'home')
    job = queue.submit(args)
    fingerprint = wifi.fingerprint(entry['pmk'])
    assert job['wifi'] == {'fingerprint': fingerprint}
    assert job['options']['wifi'] == 'home' and job['options']['wifi_fingerprint'] == fingerprint
    entry_record = json.loads((Path(job['directory'])/'entry.json').read_text())
    assert entry_record['wifi'] == {'fingerprint': fingerprint}
    passed('submit-records-the-fingerprint-and-keeps-the-name-as-the-runner-input')
    result, model = dry_run(queue, job, wifi, entry)
    assert result['outcome'] == 'returned' and result['wifi'] == {'fingerprint': fingerprint}, result
    record = wifi.card_file(entry)
    assert model.memory[WIFI_FILE] == record and len(record) == 260
    done = queue.job(job['id'])
    assert done['result']['wifi'] == {'fingerprint': fingerprint}
    no_name(Path(job['directory'])/'run', queue.root/'ledger.jsonl')
    passed('the-run-evidence-and-the-ledger-carry-no-credential-name')
    assert json.loads((Path(job['directory'])/'run/result.json').read_text())['wifi_delivered'] is True
    transfers = [t['arguments'] for t in json.loads((Path(job['directory'])/'run/run.json').read_text())['transactions']]
    assert any(a[0] == 'write' and a[1] == hex(WIFI_FILE) and a[2].startswith('/proc/self/fd/') for a in transfers)
    passed('dry-run-launch-delivers-the-record-by-readback-from-memory')
    needles = forms(wifi, entry)
    # Positive control: the scanner sees the secret where it really is, in the modeled board memory and the record.
    assert any(n in model.memory[WIFI_FILE] for n in needles)
    count = scan(queue.root, needles)
    assert count >= 8, count
    kinds = {p.name for p in queue.root.rglob('*') if p.is_file()}
    assert {'state.json', 'ledger.jsonl', 'entry.json', 'result.json', 'run.json'} <= kinds, kinds
    passed('no-secret-byte-in-any-queue-entry-ledger-state-or-result-file (%d files scanned)' % count)
    # Mutation: writing the PMK, or the password, into the entry, ledger or state must fail the scan.
    for label, payload, place in (('pmk-raw', entry['pmk'], Path(job['directory'])/'note.bin'),
                                  ('pmk-hex', entry['pmk'].hex().encode(), Path(job['directory'])/'run/note.txt'),
                                  ('pmk-base64', base64.b64encode(entry['pmk']), queue.root/'ledger.jsonl'),
                                  ('password', PASSWORD.encode(), queue.root/'state.json')):
        original = place.read_bytes() if place.exists() else None
        place.write_bytes((original or b'')+payload)
        try:
            scan(queue.root, needles)
        except AssertionError:
            pass
        else:
            raise AssertionError('mutation %s not detected' % label)
        if original is None:
            trash(place, label)
        else:
            place.write_bytes(original)
    scan(queue.root, needles)
    passed('mutation-writing-the-pmk-or-password-into-the-queue-fails-the-scan')
    return entry


def refusal_cases(wifi, config, work):
    entry = wifi.load('home', config)
    needles = forms(wifi, entry)

    def submit(name):
        root = work/('refusal-'+name)
        root.mkdir()
        queue = board.Queue(root/'queue')
        return queue, queue.submit(arguments(root, '--wifi', 'home'))

    def refused(queue, job, text):
        result, model = dry_run(queue, job, wifi, entry)
        assert model is None and result['outcome'] == 'refused-before-launch' and not result['launch_attempted'], result
        assert text in result['first_failure']['detail'], result['first_failure']
        assert set(result['wifi']) == {'fingerprint'} and NAME_FORMS[0] not in json.dumps(result), result
        no_name(Path(job['directory'])/'run', queue.root/'ledger.jsonl')
        scan(queue.root, needles)
        return result

    original = (config/'home.json').read_bytes()
    # A missing file.
    queue, job = submit('missing')
    trash(config/'home.json', 'missing')
    refused(queue, job, 'does not exist')
    try:
        board.Queue(work/'refusal-missing-submit').submit(arguments(work/'refusal-missing', '--wifi', 'home'))
    except ValueError as error:
        assert 'does not exist' in str(error)
        assert not (work/'refusal-missing-submit/entries').exists() or not list((work/'refusal-missing-submit/entries').iterdir())
    else:
        raise AssertionError('submit accepted a missing credential')
    # The direct runner path refuses before it builds a backend.
    queue_args = arguments(work/'refusal-missing', '--wifi', 'home')
    queue_args.wifi_fingerprint = job['wifi']['fingerprint']
    queue_args.image = work/'refusal-missing/source.bin'
    direct = board.run_image(queue_args, backend=lambda *a: (_ for _ in ()).throw(AssertionError('backend built')))
    assert direct['outcome'] == 'refused-before-launch' and not direct['launch_attempted']
    passed('missing-file-refused-at-submit-claim-and-run-before-launch')
    (config/'home.json').write_bytes(original)
    os.chmod(config/'home.json', 0o600)
    # A changed fingerprint: the same name now holds another password.
    queue, job = submit('changed')
    wifi.store('home', SSID, PASSWORD+'-changed', True, config)
    result = refused(queue, job, 'changed since submit')
    assert result['wifi']['fingerprint'] == job['wifi']['fingerprint']
    (config/'home.json').write_bytes(original)
    os.chmod(config/'home.json', 0o600)
    passed('changed-fingerprint-refused-before-launch')
    # A bad file mode and a bad directory mode.
    queue, job = submit('file-mode')
    os.chmod(config/'home.json', 0o644)
    refused(queue, job, 'mode 0644')
    os.chmod(config/'home.json', 0o600)
    queue, job = submit('directory-mode')
    os.chmod(config, 0o755)
    refused(queue, job, 'mode 0755')
    os.chmod(config, 0o700)
    queue, job = submit('link')
    (config/'home.json').rename(config/'moved')
    (config/'home.json').symlink_to(config/'moved')
    refused(queue, job, 'not a plain file')
    (config/'home.json').unlink()
    (config/'moved').rename(config/'home.json')
    passed('bad-file-mode-bad-directory-mode-and-link-refused-before-launch')
    volume_rule_cases(work)
    wifi.load('home', config)


def volume_rule_cases(work):
    """The bench volume reserves the fixed /sunstone/wifi/network as zero bytes of the card file's size, and the plan's credential
    names that file's cluster in the uploaded volume (tools/board_images.py volume_files and bench_plan): the bundle
    holds no credential byte, and the credential's name is nowhere in the volume (its FAT directory included): the name
    stays in the job's --wifi option."""
    import fat32_image
    image = work/'no-radio.elf'
    image.write_bytes(b'not a radio image')
    args = types.SimpleNamespace(input=[], wifi='home', image=image, radio_stage_limit=0)
    files = images.volume_files(args, {})
    assert files == [('/sunstone/wifi/network', wifi_module().CARD_FILE_BYTES)], files
    volume = fat32_image.build(fat32_image.minimum_size(), files, ['/input', '/output'])
    offset, count = volume.files['/sunstone/wifi/network']
    assert count == 260 and offset % volume.geometry['cluster_bytes'] == 0 and not any(volume.image[offset:offset + count])
    for spelling in (b'home', b'HOME', 'home'.encode('utf-16-le')):
        assert spelling not in bytes(volume.image), ('the credential name is in the volume', spelling)
    passed('bench-volume-reserves-the-wifi-file-and-holds-no-credential-byte')


def card_file_cases(wifi, work):
    """The OS reads the files that the tool writes: the same card file size (apps/os/wifi-card.h)."""
    card = (ROOT/'apps/os/wifi-card.h').read_text()
    assert int(re.search(r'#define OS_WIFI_CARD_BYTES[^\n]*?(\d+)', card).group(1)) == wifi.CARD_FILE_BYTES, 'the card file size'
    card_check = work/'card-wifi'
    subprocess.run(['clang', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror', '-I', str(ROOT/'include'),
                    '-I', str(ROOT/'checks/deadline-host'),
                    '-ffunction-sections', '-Wl,--gc-sections',
                    str(ROOT/'checks/card-wifi.c'), str(ROOT/'apps/os/wifi_card.c'),
                    str(ROOT/'apps/os/wifi-card-format.c'),
                    '-o', str(card_check)], check=True)
    for mode in ('empty', 'list'):
        subprocess.run([card_check, mode], check=True)
    passed('card-network-list-load-validation-priority-update-and-wipe')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True, help='new directory for the fake config and queue')
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    work = args.output.resolve()
    # The board runner's FEL lock, run evidence and scratch go to this check's own directory (checks/gate-slots.py).
    board.CACHE = work/'board-cache'; board.CACHE.mkdir()
    wifi = board.wifi_module()
    real = snapshot_real_residue()
    vector_cases(wifi)
    config = tool_cases(wifi, work)
    queue_cases(wifi, config, work)
    refusal_cases(wifi, config, work)
    card_file_cases(wifi, work)
    assert snapshot_real_residue() == real, 'the check left a file in the live credential-residue directory'
    passed('no-file-left-in-the-live-credential-residue-directory')
    board.save(work/'results.json', rows)
    print('%d checks passed; fake credential only, no device access' % len(rows))


if __name__ == '__main__':
    main()
