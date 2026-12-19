#!/usr/bin/env python3
"""Refuse a latency record whose wake samples skip a kernel period.

Each wake task takes one sample per kernel tick, so a period that gives no sample leaves two consecutive release stamps
of one core and phase more than a tick apart, and the remaining samples would hide that wake from the latency bar
(apps/latency/host.py, missing_periods). The inputs are latency payloads from board runs on 3-1, as the runner saved
them (output.bin): one whose wake tasks of CPUs 1-4, 6 and 7 use the precise deadline wait, whose stamps are rounded up
to a microsecond, and one whose wake tasks use a one-tick notification timeout. Each must decode. Its mutant moves one
busy sample of CPU1 back by one period, release and running stamp together, so that its duration, the phase bounds and
the maximum's provenance are unchanged and only the period between it and the next sample is missing; the decoder
must refuse it for that reason.

The image's report may end with a drop report (apps/latency/workload.h): the releases that gave a core no sample, each
with its reason. A second mutant moves every busy sample of CPU1 after one point forward by a period, so that one period
gives no sample and nothing else changes. With a drop report that records a release in that period (a task other than
the measured one was running, or the previous wake was still pending), the decoder accepts the record and names the
reason; with a report that records no release in that period, or none, it refuses the record."""
import argparse
import importlib.util
from pathlib import Path
import struct

import harness

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['apps/latency/host.py']
GATE_RUNS = [['--record', '{cache}/evidence/latency-periods-20261208/precise-wait.bin',
              '--record', '{cache}/evidence/latency-periods-20261208/tick-timeout.bin', '--output', '{output}']]
DROP_MAGIC = 0x53534c4144524f31
RAW_WAKES = 20848  # the raw wake samples of the latency result: 8 cores of 192 (ready, running, metric, flags)


def drop_report(host, events):
    """A drop report of the layout in apps/latency/workload.h holding `events`, {(phase row, core): [(due, reason, index,
    task, name)]}, with exact counts."""
    counts, body = [0] * 32, bytearray()
    for row in range(2):
        for core in range(8):
            listed = events.get((row, core), [])
            for reason, *_ in listed:
                counts[(row * 8 + core) * 2 + reason] += 1
            slots = [struct.pack('<2Q2I16s', due, task, index, reason, name.encode())
                     for reason, due, index, task, name in listed]
            body += b''.join(slots) + bytes(40 * (host.DROP_EVENTS - len(listed)))
    return struct.pack('<8Q', DROP_MAGIC, 1, host.DROP_BYTES, host.DROP_EVENTS, 8, 2, 64, 128) + \
        struct.pack('<32Q', *counts) + bytes(body)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--record', action='append', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    spec = importlib.util.spec_from_file_location('latency_periods_host', ROOT / 'apps/latency/host.py')
    host = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(host)
    for record in args.record:
        payload = record.read_bytes()
        decoded = host.decode(payload)
        period = decoded['frequency'] // host.KERNEL_TICK_HZ
        core = decoded['cores'][1]
        busy_max = core['metrics']['wake_busy']['max_start']
        # A busy sample in the middle of the phase that is not the maximum, whose provenance the decoder also checks.
        index = next(i for i in range(128, 190) if core['raw_wakes'][i]['ready'] != busy_max)
        mutant = bytearray(payload)
        at = RAW_WAKES + (1 * 192 + index) * 24
        ready, running = struct.unpack_from('<2Q', mutant, at)
        struct.pack_into('<2Q', mutant, at, ready - period, running - period)
        harness.refused(lambda: host.decode(bytes(mutant)), 'wake samples skip kernel periods')
        # One period gives no sample: CPU1's busy samples from `at` on move one period later. The shifted samples must not
        # hold the phase's maximum, whose provenance the decoder also checks.
        busy = core['raw_wakes'][64:]
        at = next(i for i in range(len(busy) - 20, 0, -1) if all(w['ready'] != busy_max for w in busy[i:]))
        gap = bytearray(payload)
        for i in range(64 + at, 192):
            where = RAW_WAKES + (1 * 192 + i) * 24
            ready, running = struct.unpack_from('<2Q', gap, where)
            struct.pack_into('<2Q', gap, where, ready + period, running + period)
        gap_due = core['raw_wakes'][64 + at - 1]['ready'] + period
        harness.refused(lambda: host.decode(bytes(gap)), 'wake samples skip kernel periods')
        task = 0xffff000000123450
        for label, event, name in (('not admitted', (1, gap_due + 3, 64 + at, task, 'shell'), 'shell'),
                                   ('pending', (0, gap_due, 64 + at, 0, ''), None)):
            decoded_gap = host.decode(bytes(gap) + drop_report(host, {(1, 1): [event]}))
            skip, = decoded_gap['explained_skips']
            assert (skip['core'], skip['metric'], skip['sample'], skip['periods']) == (1, 'wake_busy', at, 2), (skip, at)
            assert (name in skip['reasons'][0]) if name else skip['reasons'] == ['pending'], skip
            assert decoded_gap['dropped_samples']['busy_core1']['counts'][host.DROP_REASONS[event[0]]] == 1
            print('PASS %s: a skipped period that a recorded %s release explains is accepted' % (record.name, label))
        # No explanation: no report, an empty one, a release of another period, another core, or another phase.
        for label, events in (('empty', {}), ('another period', {(1, 1): [(1, gap_due + period, 64 + at, task, 'shell')]}),
                              ('another core', {(1, 2): [(1, gap_due, 64 + at, task, 'shell')]}),
                              ('another phase', {(0, 1): [(1, core['raw_wakes'][5]['ready'], 5, task, 'shell')]})):
            harness.refused(lambda: host.decode(bytes(gap) + drop_report(host, events)), 'no drop explains', ValueError)
            print('PASS %s: a skipped period with a drop report that holds %s is refused' % (record.name, label))
        print('PASS %s: every core takes one wake sample per period, and a record that skips one is refused' % record.name)


if __name__ == '__main__':
    main()
