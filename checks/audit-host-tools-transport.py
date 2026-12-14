#!/usr/bin/env python3
"""Check host transport bounds with fixtures only; no USB, FEL or board access.

Covers size-aware FEL timeouts through the real preload and their refusal
before any transfer, a USB instance that vanishes during the identity read,
and named lock contention. The supervised capture path
these checks also drove is deleted: the runner refuses a standalone image.
"""
import errno
import hashlib
import importlib.util
import os
from pathlib import Path
import subprocess
import tempfile
import types
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    value = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(value)
    return value


base = module('audit_transport_base', ROOT / 'tools/check-a733-smp.py')
MEASURED_BYTES_PER_SECOND = 570000  # 14.3 MB read in about 25 s at full speed.


def refused(call, text=''):
    try:
        call()
    except ValueError as error:
        assert text in str(error), (text, error)
        return
    raise AssertionError('Accepted: ' + text)


def timeouts(directory):
    small = directory / 'small.bin'
    small.write_bytes(bytes(128))
    assert base.fel_timeout(['version']) == base.fel_timeout(['readl', '0x02050014']) == 15
    assert base.fel_timeout(['write', '0x52c00', small, 'read', '0x52c00', 128, directory / 'r']) == 16
    for size in (14758784, 7501968, 6560592, 0x1200000):
        source = directory / f'segment-{size}.bin'
        source.write_bytes(bytes(size))
        bound = base.fel_timeout(['write', '0x41000000', source, 'read', '0x41000000', size, directory / 'r'])
        assert bound >= 15 + 2 * size / base.FEL_BYTES_PER_SECOND and bound <= base.FEL_TIMEOUT_LIMIT
        assert bound > 2 * 2 * size / MEASURED_BYTES_PER_SECOND  # Twice the measured transfer time.
        source.unlink()
    refused(lambda: base.fel_timeout(['read', '0x41000000', 80 * 1024 * 1024, directory / 'r']),
            'bounded transfer time')
    # An oversized later segment is refused before the first request.
    sizes = {'segment-0.bin': 4096, 'segment-1.bin': 40 * 1024 * 1024, 'result-zero.bin': 16384,
             'contract.bin': 4096, 'request.bin': 128, 'report-zero.bin': 128, 'launch.bin': 1024}
    oversized = {'segments': [{'name': 'segment-0.bin', 'address': 0x41000000},
                              {'name': 'segment-1.bin', 'address': 0x41100000}], '_sizes': sizes}
    refused(lambda: base.require_upload_bounds(oversized), 'bounded transfer time')
    calls = []
    refused(lambda: base.preload(lambda *a, **k: calls.append(a), directory, oversized, directory),
            'bounded transfer time')
    assert not calls
    sizes['segment-1.bin'] = 14758784
    base.require_upload_bounds(oversized)


def preload(directory):
    """Run the real preload through fel_request with a proportional fake FEL."""
    bundle = directory / 'bundle'
    bundle.mkdir()
    evidence = directory / 'preload-evidence'
    evidence.mkdir()
    prepared = {'files': {}, '_sizes': {}, 'segments': []}
    payloads = [('segment-0.bin', 0x41000000, bytes([0x5a]) * 4096),
                ('assets.bin', 0x43000000, bytes(range(256)) * (14758784 // 256)),
                ('result-zero.bin', 0x42000000, bytes(16384)), ('contract.bin', base.CONTRACT, bytes(4096)),
                ('request.bin', 0x52c00, bytes(128)), ('report-zero.bin', 0x52d00, bytes(128)),
                ('launch.bin', 0x52000, bytes(1024))]
    for name, address, data in payloads:
        (bundle / name).write_bytes(data)
        prepared['files'][name] = hashlib.sha256(data).hexdigest()
        prepared['_sizes'][name] = len(data)
        if name.startswith(('segment-', 'assets')):
            prepared['segments'].append({'name': name, 'address': address})
    memory, journal = {}, []
    node = Path('/fixture-usb/003/056')

    def fel(command, **kwargs):
        arguments = command[3:]
        moved, index = 0, 0
        while index < len(arguments):
            operation = arguments[index]
            if operation == 'write':
                data = Path(arguments[index + 2]).read_bytes()
                memory[int(arguments[index + 1], 16)] = data
                moved += len(data); index += 3
            elif operation == 'read':
                size = int(arguments[index + 2])
                data = memory.get(int(arguments[index + 1], 16), bytes(size))[:size]
                Path(arguments[index + 3]).write_bytes(data.ljust(size, b'\0'))
                moved += size; index += 4
            else:
                index = len(arguments)
        # Half the measured full-speed rate plus fixed request overhead.
        if 1 + moved / (MEASURED_BYTES_PER_SECOND / 2) > kwargs['timeout']:
            raise subprocess.TimeoutExpired(command, kwargs['timeout'])
        stdout = '0x00000000\n' if arguments[:1] == ['readl'] else ''
        return types.SimpleNamespace(returncode=0, stdout=stdout, stderr='')

    def transaction(*arguments, pass_fds=()):
        entry = {'arguments': [str(x) for x in arguments]}
        journal.append(entry)
        return base.fel_request(Path('/fixture/fel'), node, arguments, entry, pass_fds).stdout

    with patch.object(subprocess, 'run', fel):
        base.preload(transaction, bundle, prepared, evidence)
    large = next(e for e in journal if 'assets.bin' in ' '.join(e['arguments']) or
                 e['arguments'][:2] == ['write', hex(0x43000000)])
    assert large['timeout_seconds'] >= 15 + 2 * 14758784 / base.FEL_BYTES_PER_SECOND
    assert all(e['finished_monotonic'] >= e['started_monotonic'] for e in journal)
    assert (evidence / 'readback-assets.bin').read_bytes() == payloads[1][2]
    with patch.object(subprocess, 'run', lambda command, **kwargs: (_ for _ in ()).throw(
            subprocess.TimeoutExpired(command, kwargs['timeout']))):
        entry = {}
        try:
            base.fel_request(Path('/fixture/fel'), node, ['version'], entry)
        except subprocess.TimeoutExpired:
            assert entry['timeout_seconds'] == 15 and 'finished_monotonic' in entry
        else:
            raise AssertionError('Timeout was not propagated.')


def instances():
    node = Path('/fixture-usb/003/057')

    def access(error):
        def identity(_):
            if error:
                raise error
            return [1, 57]
        return types.SimpleNamespace(session_node=lambda config: node, identity=identity)
    assert base.present_instance(access(None), {}) == (node, [1, 57])
    for code in (errno.ENOENT, errno.ENODEV):
        assert base.present_instance(access(OSError(code, 'gone')), {}) == (None, None)
    assert base.present_instance(access(FileNotFoundError(errno.ENOENT, 'gone')), {}) == (None, None)
    try:
        base.present_instance(access(PermissionError(errno.EACCES, 'denied')), {})
    except PermissionError:
        pass
    else:
        raise AssertionError('Unexpected identity error was hidden.')
    empty = types.SimpleNamespace(session_node=lambda config: None, identity=None)
    assert base.present_instance(empty, {}) == (None, None)


def lock(directory):
    access = module('audit_transport_access', ROOT / 'tools/usb-access.py')
    port = directory / '3-1'
    port.mkdir()
    (port / 'idVendor').write_text('1f3a')
    original = access.board_lock_path
    with patch.object(access, 'board_lock_path', lambda name: directory / original(name).name), \
            patch.object(access, 'target', lambda node: port), patch.object(access, 'identity', lambda node: [1]):
        with access.board_lock(Path('/fixture/003/001')):
            try:
                with access.board_lock(Path('/fixture/003/002')):
                    raise AssertionError('Same port admitted twice.')
            except BlockingIOError as error:
                assert '3-1' in str(error) and str(directory / 'sunstoneos-a733-3-1.lock') in str(error), error
        with access.board_lock(Path('/fixture/003/003')):
            pass


def main():
    with tempfile.TemporaryDirectory(prefix='audit-host-tools-transport-') as directory:
        directory = Path(directory)
        timeouts(directory)
        preload(directory)
        instances()
        lock(directory)
    print('PASS: size-aware FEL timeouts through preload and before any transfer, a vanished USB instance, named '
          'lock contention; '
          'no device access.')


if __name__ == '__main__':
    main()
