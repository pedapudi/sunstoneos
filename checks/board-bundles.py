#!/usr/bin/env python3
"""Check the FEL register reader (tools/board-bundles-next-read.py) against a modeled device.

The model retains the reader's live register conditions, its refusal of malformed word lists, its preservation of earlier
evidence and the restoration of the 128 FEL scratch bytes.
"""
import argparse
import importlib.util
import json
from pathlib import Path
import subprocess
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    value = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(value)
    return value


reader = module('board_bundles_reader_check', ROOT / 'tools/board-bundles-next-read.py')
evidence_paths = module('board_read_evidence_paths', ROOT / 'tools/host_evidence.py')


def word(address, block=None, condition=None, note=''):
    """One word of a reader list: ungated in a block, or read only when its condition word has the given value."""
    value = {'address': f'0x{address:08x}', 'note': note}
    if block:
        value['block'] = block
    else:
        value['condition'] = {'address': f'0x{condition[0]:08x}', 'mask': f'0x{condition[1]:08x}',
                              'value': f'0x{condition[2]:08x}'}
    return value


class FakeFel:
    """sunxi-fel's read, readl and write commands over a word map and the 128 scratch bytes."""

    def __init__(self, words, restore=True):
        self.words, self.restore = dict(words), restore
        self.scratch = bytes(range(128))
        self.commands, self.ops = [], []

    def run(self, command, **kwargs):
        args = command[3:]
        self.commands.append(args)
        out = []
        while args:
            op = args[0]
            self.ops.append(op)
            if op == 'readl':
                address = int(args[1], 16)
                assert address in self.words, hex(address)
                # The stub and the word's slot: the first 52 bytes.
                self.scratch = bytes(52) + self.scratch[52:]
                out.append(f'0x{self.words[address]:08x}')
                args = args[2:]
            elif op == 'read':
                assert int(args[1], 16) == reader.SCRATCH and int(args[2]) == 128
                Path(args[3]).write_bytes(self.scratch)
                args = args[4:]
            elif op == 'write':
                assert int(args[1], 16) == reader.SCRATCH
                if self.restore:
                    self.scratch = Path(args[2]).read_bytes()
                args = args[3:]
            else:
                raise AssertionError(op)
        return subprocess.CompletedProcess(command, 0, '\n'.join(out) + '\n', '')


def run_reader(work, name, words, values, restore=True, reuse_output=False):
    """reader.main() with its device modules and FEL process modeled; returns the session, commands and quarantine."""
    from contextlib import contextmanager, redirect_stdout
    import io
    from types import SimpleNamespace
    from unittest.mock import patch
    fel = FakeFel(values, restore)
    quarantined, held = [], []

    @contextmanager
    def board_lock():
        yield Path('/dev/bus/usb/003/011')

    @contextmanager
    def sealed_source(data):
        path = work / f'{name}-sealed.bin'
        path.write_bytes(data)
        yield str(path), 0

    def stop_after_failure(record, save, quarantine, error):
        quarantine()

    def require(condition, message):
        if not condition:
            raise RuntimeError(message)

    base = SimpleNamespace(require=require, digest=lambda path: 'current-tool',
                           unique_directory=evidence_paths.unique_directory,
                           save_json=lambda path, value: Path(path).write_text(json.dumps(value)),
                           sync_file=lambda path: None, sealed_source=sealed_source,
                           stop_after_failure=stop_after_failure, hold_ownership=lambda: held.append(True))
    access = SimpleNamespace(board_lock=board_lock, require_session=lambda node: None,
                             require_rom=lambda node: None, identity=lambda node: [7, 1, 2, 0, 0],
                             target=lambda node: Path('/sys/bus/usb/devices/3-3'),
                             quarantine_instance=lambda *a: quarantined.append(a))
    words_path = work / f'{name}-WORDS.json'
    words_path.write_text(json.dumps({'schema': 'board-read-words-v1', 'purpose': 'fixture', 'words': words}))
    evidence = work / f'{name}-evidence'
    if reuse_output:
        evidence.mkdir()
        (evidence / 'earlier.json').write_text('preserve earlier evidence\n')
    modules = {'board_read_base': base, 'board_read_access': access}
    error = None
    with patch.object(reader, 'module', lambda n, path: modules[n]), patch.object(reader.subprocess, 'run', fel.run), \
            patch.object(sys, 'argv', ['board-read.py', str(words_path), str(evidence)]), \
            redirect_stdout(io.StringIO()):
        try:
            reader.main()
        except RuntimeError as e:
            error = str(e)
    assert set(fel.ops) <= {'read', 'readl', 'write'}, fel.ops
    if reuse_output:
        assert (evidence / 'earlier.json').read_text() == 'preserve earlier evidence\n'
        runs = list(evidence.glob('*/run.json'))
        assert len(runs) == 1 and not (evidence / 'run.json').exists()
        evidence = runs[0].parent
    return json.loads((evidence / 'run.json').read_text()), fel.commands, quarantined, error


def check_reader(work):
    """The fixed reader's command sequence, with the device modeled."""
    w = word
    gate = (0x0701020c, 0x10001, 0x10001)
    words = [w(0x02002580, 'ccu'), w(0x02002588, 'ccu'), w(gate[0], 'r_ccu'), w(0x07090160, condition=gate),
             w(0x07090164, condition=gate), w(0x08871000, 'cpu_pll')]
    values = {0x02002580: 0xc3000000, 0x02002588: 0x81000000, gate[0]: 0x10001, 0x07090160: 0x983fb0f7,
              0x07090164: 0x1, 0x08871000: 0xf8802600}
    session, commands, quarantined, error = run_reader(work, 'open', words, values)
    assert error is None and session['complete'] and session['scratch_restored'] and not quarantined, session
    assert session['words'] == {hex(a): v for a, v in values.items()} and session['skipped'] == []
    reused, _, refused, failure = run_reader(work, 'reused', words, values, reuse_output=True)
    assert failure is None and reused['complete'] and not refused
    assert reused['tool_sha256'] == 'current-tool'
    # Each FEL command records its wall-clock start and end.
    assert all(isinstance(t.get('start'), float) and t['start'] <= t.get('end', -1.0)
               for t in session['transactions']), session['transactions']
    verbs = [c[0] for c in commands]
    assert verbs[0] == 'read' and commands[-1][0] == 'write' and commands[-1][3] == 'read', commands
    readls = [c for c in commands if c[0] == 'readl']
    assert ['readl', hex(gate[0])] in readls, 'the condition word is read in its own command'
    assert ['readl', '0x2002580', 'readl', '0x2002588'] in readls
    assert ['readl', '0x7090160', 'readl', '0x7090164'] in readls
    closed = {**values, gate[0]: 0x1}
    session, commands, quarantined, error = run_reader(work, 'closed', words, closed)
    assert error is None and session['complete'] and not quarantined
    assert [x['address'] for x in session['skipped']] == ['0x7090160', '0x7090164'], session['skipped']
    assert not any('0x7090160' in c for c in commands), 'no dependent of a closed gate is read'
    session, commands, quarantined, error = run_reader(work, 'unrestored', words, values, restore=False)
    assert error == 'Scratch restoration failed' and len(quarantined) == 1 and not session['complete'], error
    refusals = {}
    for name, bad, reason in [
            ('extra-key', [dict(words[0], width=8)], 'keys outside'),
            ('later-condition', [words[3], words[2]], 'not an earlier word'),
            ('outside-block', [w(0x07010000, 'ccu')], 'not inside the ungated block'),
            ('both-gates', [dict(words[3], block='ccu')], 'exactly one of'),
            ('unaligned', [w(0x02002582, 'ccu')], 'aligned'),
            ('value-outside-mask', [words[2], w(0x07090160, condition=(gate[0], 1, 3))], 'outside it')]:
        try:
            reader.plan({'schema': 'board-read-words-v1', 'purpose': 'x', 'words': bad})
        except reader.Refused as e:
            assert reason in str(e), (name, str(e))
            refusals[name] = True
        else:
            raise AssertionError(name)
    return {'commands_open': len(commands), 'refusals': refusals}




def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    work = out / 'work'
    work.mkdir()
    (out / 'reader.json').write_text(json.dumps(check_reader(work), indent=2) + '\n')
    print('PASS: board reader preserves evidence and checks live register gates and scratch restoration.')


if __name__ == '__main__':
    main()
