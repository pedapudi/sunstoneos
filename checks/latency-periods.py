#!/usr/bin/env python3
"""Refuse a latency record whose wake samples skip a kernel period.

Each wake task takes one sample per kernel tick, so a period that gives no sample leaves two consecutive release stamps
of one core and phase more than a tick apart, and the remaining samples would hide that wake from the latency bar
(apps/latency/host.py, missing_periods). The inputs are latency payloads from board runs on 3-1, as the runner saved
them (output.bin): one whose wake tasks of CPUs 1-4, 6 and 7 use the precise deadline wait, whose stamps are rounded up
to a microsecond, and one whose wake tasks use a one-tick notification timeout. Each must decode. Its mutant moves one
busy sample of CPU1 back by one period, release and running stamp together, so that its duration, the phase bounds and
the maximum's provenance are unchanged and only the period between it and the next sample is missing; the decoder
must refuse it for that reason."""
import argparse
import importlib.util
from pathlib import Path
import struct

import harness

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['apps/latency/host.py']
GATE_RUNS = [['--record', '{cache}/evidence/latency-periods-20261208/precise-wait.bin',
              '--record', '{cache}/evidence/latency-periods-20261208/tick-timeout.bin', '--output', '{output}']]
RAW_WAKES = 20848  # the raw wake samples of the latency result: 8 cores of 192 (ready, running, metric, flags)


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
        print('PASS %s: every core takes one wake sample per period, and a record that skips one is refused' % record.name)


if __name__ == '__main__':
    main()
