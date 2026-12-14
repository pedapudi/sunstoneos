#!/usr/bin/env python3
"""Check the pinned rail helper before an OS launch: it restores both CPU rails from any approved operating point, and
writes nothing when both are already at 800 mV.

An OS run ends in a system reset that loses DRAM, so no helper can run after it: the runner runs the helper before every
OS launch (tools/board.py Live.rails), and whatever the previous run left, this run's helper restores. A clock grant whose
raises expired after their voltage writes once left DCDC3 at 1050 mV on 3-3 (entry 1796799500515299089-6fc4aca4).
checks/data/rail-restore-logs.json holds three logs that helper printed on the boards: DCDC3 1050 mV with DCDC5
1000 mV, DCDC5 1000 mV alone, and both at 800 mV. Cases:
  logs      each log ends with both rails at 800 mV, with the entry voltages it read and a write for each raised rail;
            the both-800 log writes nothing (already_normalized);
  mutations a refusal, a missing or extra VOLT line, a VOLT readback off 800 mV, a wrong clock row, a missing COMPLETE
            and the wrong magic are refused;
  stage     the runner's helper stage with the 1050/1000 mV log completes and restores the DRAM it saved; with a refused
            log it raises.
Usage: rail-restore-noop.py --output DIR
"""
import argparse
import importlib.util
import json
from pathlib import Path
import struct
import sys
import types
from unittest.mock import patch

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import board
import board_images as images

CHECK_INPUTS = ['tools/board.py', 'tools/board_images.py', 'tools/board_state.py', 'checks/data/rail-restore-logs.json']
LOGS = json.loads((ROOT / 'checks/data/rail-restore-logs.json').read_text())


def runner_check():
    spec = importlib.util.spec_from_file_location('rail_restore_runner_check', ROOT / 'checks/board-runner.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def logs_cases():
    expected = {'dcdc3-1050-dcdc5-1000': (1050000, 1000000, ['dcdc3', 'dcdc5']),
                'dcdc5-1000': (800000, 1000000, ['dcdc5']), 'both-800': (800000, 800000, [])}
    for name, entry in LOGS['logs'].items():
        outcome = images.rail_result(entry['values'], entry['log'])
        dcdc3, dcdc5, written = expected[name]
        assert outcome['dcdc3_uv'] == outcome['dcdc5_uv'] == 800000, (name, outcome)
        assert outcome['entry_dcdc3_uv'] == dcdc3 and outcome['entry_dcdc5_uv'] == dcdc5 and outcome['written'] == written, (name, outcome)
        assert outcome['already_normalized'] == (not written), (name, outcome)
    entry = LOGS['logs']['dcdc3-1050-dcdc5-1000']
    log, values = entry['log'], entry['values']
    complete = [x for x in log.splitlines() if x.startswith('COMPLETE ')][0]
    mutations = {
        'refused': log.replace(complete, 'REFUSED board bundle 33: CPU supplies'),
        'no dcdc3 write': '\n'.join(x for x in log.splitlines() if not x.startswith('VOLT dcdc3')) + '\n',
        'extra write': log.replace(complete, 'VOLT dcdc5_selector=0x9e dcdc5_uv=800000\n' + complete),
        'readback off 800 mV': log.replace('dcdc3_selector=0x9e dcdc3_uv=800000', 'dcdc3_selector=0xa3 dcdc3_uv=850000'),
        'wrong clock row': log.replace('CPU-B before pll=0xf8802700 mux=0x3000000 mhz=1014', 'CPU-B before pll=0xf8802700 mux=0x3000000 mhz=1508'),
        'no complete': log.replace(complete, ''),
    }
    assert all(text != log for text in mutations.values()), [k for k, v in mutations.items() if v == log]
    for name, text in mutations.items():
        try:
            outcome = images.rail_result(values, text)
        except ValueError:
            pass
        else:
            raise AssertionError(f'{name}: accepted as {outcome}')
    try:
        images.rail_result([0, 5, 0], log)
    except ValueError:
        pass
    else:
        raise AssertionError('wrong magic accepted')
    return len(LOGS['logs']), len(mutations) + 1


def stage_case(runner, out, name, log, values):
    root = out / name
    root.mkdir()
    args = runner.arguments(root)
    helper = root / 'rail-helper.bin'
    helper.write_bytes(b'MODEL PINNED HELPER')
    args.rail_helper = helper
    raw = bytearray(16384)
    encoded = log.encode()
    struct.pack_into('<4Q', raw, 0, values[0], values[1], values[2], len(encoded))
    raw[256:256 + len(encoded)] = encoded

    class Model(runner.Model):
        def process(self, command, **kwargs):
            if command[3:] == ['reset64', '0x41000000']:
                self.pending = True
                self.memory.update({0x42000000 + n: b for n, b in enumerate(raw)})
                return types.SimpleNamespace(returncode=0, stdout='', stderr='')
            return super().process(command, **kwargs)

    model = Model('normal')
    model.registers[0x07090160] = 0x10008002
    record = {}
    owner = board.Live(args, root, record, access=model, process=model.process, now=model.now, sleep=model.sleep,
                       elapsed_now=lambda: model.clock, wall_now=lambda: model.clock, instance_created=lambda node: model.clock)
    error = None
    with patch.object(board.state, 'RAIL_HELPER_SHA256', images.sha(helper)), \
            patch.object(board.os, 'access', return_value=True), owner.locked():
        try:
            owner.rails()
        except ValueError as exc:
            error = exc
    return owner, error


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--output', type=Path, required=True)
    out = parser.parse_args().output
    out.mkdir(parents=True, exist_ok=True)
    # The board runner's FEL lock, run evidence and scratch go to this check's own directory (checks/gate-slots.py).
    board.CACHE = out.resolve() / 'board-cache'; board.CACHE.mkdir(exist_ok=True)
    replayed, mutated = logs_cases()
    runner = runner_check()
    entry = LOGS['logs']['dcdc3-1050-dcdc5-1000']
    owner, error = stage_case(runner, out, 'stage-both-raised', entry['log'], entry['values'])
    assert error is None and not owner.armed, (error, owner.record.get('rails'))
    assert owner.record['rail_runs']['rails']['rails']['written'] == ['dcdc3', 'dcdc5']
    assert owner.record['rail_runs']['rails']['dram_restored'] and owner.record['dram_restored']
    refused = entry['log'].replace('COMPLETE board bundle 33: DCDC3 and DCDC5 restored to 800 mV at boot clock words',
                                   'REFUSED board bundle 33: CPU supplies')
    owner, error = stage_case(runner, out, 'stage-refused', refused, [entry['values'][0], 5, 1])
    assert error is not None and not owner.armed
    print(f'PASS rail restore: {replayed} both-rail helper logs from the boards restore both rails, DCDC3 1050 mV included, '
          f'and the both-800 mV log writes nothing; {mutated} mutated logs are refused; the stage records the helper outcome')


if __name__ == '__main__':
    main()
