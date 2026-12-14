#!/usr/bin/env python3
"""Check the runner's read of DCDC3 and DCDC5 inside the FEL instance, which skips the pinned rail helper, without a board.

Before an OS launch the runner reads the rails itself through S_TWI0 (tools/board.py Live.rails_at_target, decided by
tools/board_state.py rails_bus_findings and rails_value_findings) and runs the pinned helper, whose return re-enumerates
the board, only when the read does not find both rails at 800 mV with the CPU domains at their boot words
(docs/board-runner.md, "The rails before a launch"). The read may only skip the helper: it never refuses a run.

1. The decision against recorded runs (checks/data/rails-read-records.json): the helper's own entry readbacks and the
   CPU domain words it read before writing anything. The read skips the helper on every run the helper found at 800 mV
   and wrote nothing, and runs it on the run whose rails it lowered from 1,050 and 1,000 mV. S_TWI0's pins, divisor
   and controller words were never recorded: the model gives them the values the PMIC driver's baseline requires.
2. The transaction against a model of S_TWI0 and the PMIC: the byte-mode sequence of apps/os/boot.c pmic_byte, its
   bytes, a slow phase, a NACK, a phase that never ends (STOP, then SRST), a bus that does not stop, a closed gate,
   pins elsewhere, a busy bus, a rail disabled or above 800 mV and a domain off its boot words. Every failure runs the
   helper, the runner writes only DATA, CNTR and SRST, and every transaction ends with the bus idle.
3. The rails step: the read-only path never enters the USB churn guard or the helper; any finding runs the helper once;
   the rail-helper command always runs the helper.
"""
import argparse
import json
from pathlib import Path
import sys
import types

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['tools/board.py', 'tools/board_state.py', 'checks/data/rails-read-records.json']
GATE_RUNS = [['--output', '{output}']]
if not __debug__:
    raise RuntimeError('checks require assertions')


def baseline_words(state, words=None):
    """The read's words: the recorded ones, and the controller words no run recorded, as the PMIC driver requires them."""
    twi = state.TWI0
    model = {0x07025000: 0x22, twi + 0x0c: 0x40, twi + 0x10: 0xf8, twi + 0x14: 0x5a, twi + 0x18: 0, twi + 0x20: 0x3a}
    if words is None:
        words = {0x0701019c: 0x10001, 0x0701000c: 0, 0x07010010: 0x04000000, 0x07090160: 0x983fb0f7,
                 0x02002000: 0xf8006300, 0x0300624c: 0x00040000}
        for d in range(3):
            base = 0x8871000 + 0x1000 * d
            words.update({base: state.BOOT_PLL[d], base + 4: 0, base + 8: 0x30000000, base + 0x18: 0x40000001,
                          base + 0x1c: state.BOOT_MUX[d]})
    merged = {**model, **words}
    assert set(merged) == set(state.RAILS_READ_WORDS)
    return merged


class Bus:
    """S_TWI0 and the PMIC behind it, as FEL readl and writel see them. The controller follows the PMIC driver's byte
    mode: a CNTR write with INT_FLAG starts a phase, whose INT_FLAG and STAT appear after `delay` reads."""

    def __init__(self, state, words, registers, nack=None, stuck=None, delay=0, no_stop=False):
        self.state, self.twi, self.mem = state, state.TWI0, dict(words)
        self.registers, self.nack, self.stuck, self.delay, self.no_stop = registers, nack, stuck, delay, no_stop
        self.phase, self.pending, self.writes, self.selected, self.data = 0, None, [], None, 0
        self.transactions = 0

    def finish(self, cntr, stat):
        self.mem[self.twi + 0x0c], self.mem[self.twi + 0x10] = cntr, stat

    def write(self, address, value):
        self.writes.append(address)
        assert address in (self.twi + 0x08, self.twi + 0x0c, self.twi + 0x18), hex(address)
        if address == self.twi + 0x08:
            self.data = value
        elif address == self.twi + 0x18:
            assert value == 1
            self.pending, self.phase = None, 0
            self.finish(0x40, 0xf8)
        elif value == 0x58:
            self.pending, self.phase = None, 0
            self.finish(0x50 if self.no_stop else 0x40, 0x08 if self.no_stop else 0xf8)
        else:
            self.phase += 1
            if self.phase == 1:
                self.transactions += 1
            expected = {1: (0x68, None, 0x08), 2: (0x48, 0x6c, 0x18), 3: (0x48, None, 0x28), 4: (0x68, None, 0x10),
                        5: (0x48, 0x6d, 0x40), 6: (0x48, None, 0x58)}[self.phase]
            assert value == expected[0] and (expected[1] is None or self.data == expected[1]), (self.phase, value)
            if self.phase == 3:
                self.selected = self.data
            stat = expected[2]
            if self.nack == (self.transactions, self.phase):
                stat = {2: 0x20, 3: 0x30, 5: 0x48}[self.phase]
            if self.phase == 6:
                self.mem[self.twi + 0x08] = self.registers[self.selected]
            self.pending = [None if self.stuck == (self.transactions, self.phase) else self.delay, 0x48, stat]
            self.finish(value & ~8, self.mem[self.twi + 0x10])

    def read(self, address):
        if address == self.twi + 0x0c and self.pending is not None:
            if self.pending[0] == 0:
                self.finish(self.pending[1], self.pending[2])
                self.pending = None
            elif self.pending[0] is not None:
                self.pending[0] -= 1
        return self.mem[address]

    def tx(self, *words):
        out, i = [], 0
        while i < len(words):
            if words[i] == 'readl':
                out.append(hex(self.read(int(words[i + 1], 16))))
                i += 2
            else:
                assert words[i] == 'writel', words
                self.write(int(words[i + 1], 16), int(words[i + 2], 16))
                i += 3
        return ' '.join(out)


def owner(board, bus, seconds=2.0):
    """The runner's own read methods on a stand-in Live whose FEL requests go to BUS."""
    o = types.SimpleNamespace(record={}, tx=bus.tx, journal=lambda: None, PMIC_READ_SECONDS=seconds)
    for name in ('twi_phase', 'pmic_byte', 'rails_at_target'):
        setattr(o, name, getattr(board.Live, name).__get__(o))
    return o


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    sys.path.insert(0, str(ROOT / 'tools'))
    import board
    # The runner's FEL lock and scratch go to this check's own directory (checks/gate-slots.py); nothing here takes them.
    board.CACHE = args.output.resolve() / 'board-cache'
    state = board.state
    selectors = {800: 30, 1000: 50, 1050: 55}

    # 1. The decision on recorded runs.
    runs = json.loads((ROOT / 'checks/data/rails-read-records.json').read_text())['runs']
    paths = {'read-only': 0, 'helper': 0}
    for run in runs:
        words = baseline_words(state, {int(k, 16): v for k, v in run['words'].items()})
        assert not state.rails_bus_findings(words), (run['entry'], state.rails_bus_findings(words))
        pmic = {'enable': 0x1f, 'dcdc3': selectors[run['entry_dcdc3_uv'] // 1000],
                'dcdc5': selectors[run['entry_dcdc5_uv'] // 1000]}
        skip = not state.rails_value_findings(pmic)
        assert skip == (not run['written']), run['entry']
        paths['read-only' if skip else 'helper'] += 1
    assert paths['helper'] == 1 and paths['read-only'] == len(runs) - 1 and {r['port'] for r in runs} == {'3-1', '3-3'}
    print(f"PASS recorded runs: {paths['read-only']} skip the helper, the 1 the helper wrote runs it "
          f"(ports {', '.join(sorted({r['port'] for r in runs}))})")

    # 2. The transaction and the decision against the bus model.
    at_800 = {0x10: 0x1f, 0x14: 30, 0x16: 30}
    cases = [
        ('normal', {}, at_800, 'read-only', None),
        ('slow phases', {'delay': 3}, at_800, 'read-only', None),
        ('DCDC3 at 1050 mV', {}, {0x10: 0x1f, 0x14: 55, 0x16: 30}, 'helper', 'DCDC3 at 1050 mV'),
        ('DCDC5 disabled', {}, {0x10: 0x0f, 0x14: 30, 0x16: 30}, 'helper', 'disabled'),
        ('NACK of the address', {'nack': (1, 2)}, at_800, 'helper', 'PMIC read failed'),
        ('NACK of the register', {'nack': (2, 3)}, at_800, 'helper', 'PMIC read failed'),
        ('NACK of the read address', {'nack': (3, 5)}, at_800, 'helper', 'PMIC read failed'),
        ('a phase that never ends', {'stuck': (2, 4)}, at_800, 'helper', 'PMIC read failed'),
        ('a bus that does not stop', {'stuck': (1, 6), 'no_stop': True}, at_800, 'helper', 'PMIC read failed'),
    ]
    for label, options, registers, path, finding in cases:
        bus = Bus(state, baseline_words(state), registers, **options)
        o = owner(board, bus, seconds=0.2)
        assert o.rails_at_target() == (path == 'read-only'), label
        read = o.record['rails_read']
        assert read['path'] == path and (finding is None or any(finding in f for f in read['findings'])), (label, read)
        assert bus.mem[bus.twi + 0x0c] & 0xff == 0x40 and bus.mem[bus.twi + 0x10] & 0xff == 0xf8, label
        if path == 'read-only':
            assert read['pmic'] == {'enable': 0x1f, 'dcdc3': 30, 'dcdc5': 30} and read['dcdc3_uv'] == 800000
            assert o.record['rails']['path'] == 'read-only' and o.record['rails']['already_normalized']
        else:
            assert 'rails' not in o.record
        print(f'PASS read {label}: {path}')
    for label, change, finding in [('S_TWI0 gate closed', {0x0701019c: 0x10000}, 'gate or reset'),
                                   ('pins elsewhere', {0x07025000: 0x77}, 'PL0/PL1'),
                                   ('bus busy', {state.TWI0 + 0x10: 0x08}, 'not idle'),
                                   ('divisor below 10 kHz', {state.TWI0 + 0x14: 0x7f}, 'route or rate'),
                                   ('CPU-B off its boot PLL', {0x8872000: 0xf8803500}, 'CPU-B')]:
        words = {**baseline_words(state), **change}
        bus = Bus(state, words, at_800)
        o = owner(board, bus)
        assert not o.rails_at_target() and not bus.writes, label
        assert any(finding in f for f in o.record['rails_read']['findings']), (label, o.record['rails_read'])
        print(f'PASS {label}: no bus write, the helper runs')

    # 3. The rails step.
    for label, at_target, helper_only, helper_runs in [('read-only path', True, False, 0), ('helper path', False, False, 1),
                                                         ('rail-helper command', True, True, 1)]:
        calls = []
        o = types.SimpleNamespace(rails_at_target=lambda: calls.append('read') or at_target,
                                  rails=lambda: calls.append('helper'),
                                  churn=lambda *values: (_ for _ in ()).throw(AssertionError('churn')), guard=None)
        board.rails_step(o, helper_only)
        assert calls.count('helper') == helper_runs and calls.count('read') == (0 if helper_only else 1), (label, calls)
        print(f'PASS rails step {label}')
    print('PASS rails read: recorded decisions, S_TWI0 transaction model and the rails step; no device access')


if __name__ == '__main__':
    main()
