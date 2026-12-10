#!/usr/bin/env python3
"""Decode and judge the receipt of the NPU lifecycle diagnostic (receipt.h); this module never opens a board."""
import argparse
import json
from pathlib import Path
import struct

MAGIC = 0x454c435946494c4e
BYTES = 1024
CYCLES = 20
HEAD = 38
GRAPHS = ('shufflenet-v2-published', 'conv8')   # models.json, in registration order
SIZES = ((150528, 2), (192, 72))                 # their input and output bytes (checks/data and tools/npu-fixtures.json)
CORE = 6                                         # the main task's core


def require(condition, message):
    if not condition:
        raise ValueError(message)


def unit_digest(core):
    """What one checked product adds to a core's digest (apps/cpu-npu-concurrency/gemm.h): sum of (1 + 16r + s) * c[r][s]."""
    return sum((1 + 16 * r + s) * ((r + core + 2) * (120 - 16 * s) + 1240 - 120 * s) for r in range(16) for s in range(16))


def clock(words):
    return {'cpu_l_mhz': words[0] & 0xffff, 'cpu_b_mhz': words[0] >> 16 & 0xffff, 'dsu_mhz': words[0] >> 32, 'transitions': words[1]}


def decode(payload):
    require(len(payload) == BYTES, 'The receipt must hold exactly %d bytes.' % BYTES)
    w = struct.unpack_from('<%dQ' % HEAD, payload)
    magic, version, size, cycles, runs, matched = w[:6]
    require((magic, version, size) == (MAGIC, 1, BYTES), 'The receipt header differs (a failure record, or another image).')
    model, inputs, outputs = w[6:8], w[8:10], w[10:12]
    start, stop = w[12:14]
    before, after = clock(w[14:16]), clock(w[16:18])
    throttled, ack_mask = w[18:20]
    units, digests = w[20:28], w[28:36]
    gemm_failures, gemm_first = w[36:38]
    require(tuple(zip(inputs, outputs)) == SIZES, 'The graphs\' tensor sizes differ from models.json.')
    rows = []
    for i in range(CYCLES):
        first, run0, run1, close, wrong0, wrong1, main_units, _ = struct.unpack_from('<8I', payload, HEAD * 8 + 32 * i)
        rows.append({'first': GRAPHS[first], 'run_us': {GRAPHS[0]: run0 / 24, GRAPHS[1]: run1 / 24},
                     'close_us': close / 24, 'wrong_bytes': {GRAPHS[0]: wrong0, GRAPHS[1]: wrong1}, 'main_units': main_units})
    # The first run of every cycle after the first includes the restart and runs the graph the slot kept.
    restart_first = [r['run_us'][r['first']] for r in rows[1:]]
    digests_ok = [digests[c] == units[c] * unit_digest(c) % 2 ** 64 for c in range(8)]   # the C sum wraps at 64 bits
    result = {'cycles': cycles, 'runs': runs, 'matched': matched, 'models': list(model), 'elapsed_us': (stop - start) / 24,
              'clock_before': before, 'clock_after': after, 'throttled': throttled, 'ack_mask': ack_mask,
              'units': list(units), 'digests_match': digests_ok, 'gemm_failures': gemm_failures,
              'gemm_first': {'core': gemm_first >> 32 & 0xff, 'cell': gemm_first & 0xffffffff} if gemm_failures else None,
              'restart_and_first_run_us': {'min': min(restart_first), 'max': max(restart_first)},
              'close_and_stop_us': {'min': min(r['close_us'] for r in rows), 'max': max(r['close_us'] for r in rows)},
              'cycle': rows}
    return result


def failures(result):
    """What the run must show: every cycle ran both graphs with every output byte equal to the reference, every core ran checked
    products throughout and stopped, and the CPU clocks stayed at the granted points."""
    found = []
    if result['cycles'] != CYCLES or result['runs'] != 2 * CYCLES or result['matched'] != 2 * CYCLES:
        found.append('cycles %d, runs %d, matched %d' % (result['cycles'], result['runs'], result['matched']))
    if any(sum(r['wrong_bytes'].values()) for r in result['cycle']):
        found.append('wrong output bytes')
    if result['ack_mask'] != 0xff or not all(result['units']) or not all(result['digests_match']) or result['gemm_failures']:
        found.append('CPU load: acks %#x, units %s, digests %s, failures %d' % (
            result['ack_mask'], result['units'], result['digests_match'], result['gemm_failures']))
    if any(r['main_units'] == 0 for r in result['cycle']):
        found.append('the main core idled through a cycle')
    if result['clock_before'] != result['clock_after'] or result['throttled']:
        found.append('clock changed or throttled')
    return found


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('payload', type=Path)
    args = parser.parse_args()
    result = decode(args.payload.read_bytes())
    print(json.dumps({**result, 'failures': failures(result)}, sort_keys=True, indent=1))


if __name__ == '__main__':
    main()
