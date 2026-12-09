#!/usr/bin/env python3
"""Check the rail restore after a return: the pinned both-rail helper restores from any approved operating point.

The restore after a return used a separate DCDC5-only helper, which refused any board whose DCDC3 was not already at
800 mV. A clock grant whose raises expired after their voltage writes left DCDC3 at 1050 mV on 3-3 (entry
1796799500515299089-6fc4aca4); that helper refused and the runner paused the port. The restore now runs the helper
the runner already runs before every launch (state.RAIL_HELPER, board bundle 33), which lowers either rail from any
voltage between 800 mV and the bin's top point and writes nothing to a rail already at 800 mV.
checks/data/rail-restore-logs.json holds three logs that helper printed on the boards: DCDC3 1050 mV with DCDC5
1000 mV, DCDC5 1000 mV alone, and both at 800 mV. Cases:
  logs      each log restores both rails to 800 mV, with the entry voltages it read and a write for each raised rail;
  mutations a refusal, a missing or extra VOLT line, a VOLT readback off 800 mV, a wrong clock row, a missing COMPLETE
            and the wrong magic are refused (RailRestoreRefused);
  stage     the runner's restore stage with the 1050/1000 mV log completes and restores the DRAM it saved; with a refused
            log it raises RailRestoreRefused after restoring that DRAM;
  port      the queue keeps the application's outcome and pauses the port only when the result says the rails were not
            restored.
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
        outcome = images.post_rail_outcome(entry['values'], entry['log'])
        dcdc3, dcdc5, written = expected[name]
        assert outcome['outcome'] == 'restored' and outcome['dcdc3_uv'] == outcome['dcdc5_uv'] == 800000, (name, outcome)
        assert outcome['entry_dcdc3_uv'] == dcdc3 and outcome['entry_dcdc5_uv'] == dcdc5 and outcome['written'] == written, (name, outcome)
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
            outcome = images.post_rail_outcome(values, text)
        except images.RailRestoreRefused as error:
            assert error.record['outcome'] == 'refused', (name, error.record)
        else:
            raise AssertionError(f'{name}: accepted as {outcome["outcome"]}')
    try:
        images.post_rail_outcome([0, 5, 0], log)
    except images.RailRestoreRefused:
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
    record = {'normal_return': True, 'native_retirement_validated': True, 'dram_unsaved': True}
    owner = board.Live(args, root, record, access=model, process=model.process, now=model.now, sleep=model.sleep,
                       elapsed_now=lambda: model.clock, wall_now=lambda: model.clock, instance_created=lambda node: model.clock)
    error = None
    with patch.object(board.state, 'RAIL_HELPER_SHA256', images.sha(helper)), \
            patch.object(board.os, 'access', return_value=True), owner.locked():
        try:
            owner.rails('restore-rails')
        except images.RailRestoreRefused as exc:
            error = exc
    return owner, error


def port_case(out, rails_unrestored):
    root = out / ('port-' + ('unrestored' if rails_unrestored else 'noop'))
    root.mkdir()
    queue = board.Queue(root / 'state')
    runner = runner_check()
    job = queue.submit(runner.arguments(root, submit=True))
    with queue.locked() as state:
        entry = next(j for j in state['jobs'] if j['id'] == job['id'])
        entry.update(state='running', assigned_port='3-1')
    result = {'outcome': 'returned', 'first_failure': None, 'normal_return': True, 'rom_returned': True,
              'rails_restored': not rails_unrestored, 'rail_restore': {'outcome': 'x'}}
    if rails_unrestored:
        result['rails_unrestored'] = True
    queue.complete(job['id'], result)
    status = queue.status()['boards']['3-1']
    done = queue.job(job['id'])
    assert done['result']['outcome'] == 'returned'
    return bool(status['pause'])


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
    assert error is None and owner.record['rails']['outcome'] == 'restored' and not owner.armed, (error, owner.record.get('rails'))
    assert owner.record['rail_runs']['restore-rails']['rails']['written'] == ['dcdc3', 'dcdc5']
    refused = entry['log'].replace('COMPLETE board bundle 33: DCDC3 and DCDC5 restored to 800 mV at boot clock words',
                                   'REFUSED board bundle 33: CPU supplies')
    owner, error = stage_case(runner, out, 'stage-refused', refused, [entry['values'][0], 5, 1])
    assert error is not None and owner.record['rails']['outcome'] == 'refused' and not owner.armed
    assert port_case(out, False) is False, 'a verified no-op paused the port'
    assert port_case(out, True) is True, 'unrestored rails did not pause the port'
    print(f'PASS rail restore: {replayed} both-rail helper logs from the boards restore both rails, DCDC3 1050 mV included; '
          f'{mutated} mutated logs are refused; the stage records the helper outcome; the port pauses only for unrestored rails')


if __name__ == '__main__':
    main()
