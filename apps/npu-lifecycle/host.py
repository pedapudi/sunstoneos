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


def decode_rates(payload):
    names = ('owner_us', 'wall_us', 'mhz', 'mv', 'number', 'stopped', 'mode', 'read_ok')
    samples = [dict(zip(names, values)) for values in struct.iter_unpack('<IIHH4B', payload)]
    require(len(samples) == 5, 'Incomplete performance readbacks.')
    middle = samples[1]['mode']
    require(middle in (1, 2), 'Missing high or low request.')
    mhz = 852 if middle == 1 else 492
    for number, (sample, mode, rate) in enumerate(zip(samples, (0, middle, 0, 1, 0), (852, mhz, mhz, 852, 852)), 1):
        require(sample['number'] == number and sample['mode'] == mode and sample['read_ok'] == 31,
                'Wrong command or incomplete readback at command %d.' % number)
        require(sample['mhz'] == rate and sample['mv'] == 800 and sample['stopped'] == (24 if mode else 8),
                'Wrong NPU point or clock gate at command %d.' % number)
        require(0 < sample['owner_us'] <= sample['wall_us'] < 5000000, 'Invalid timing at command %d.' % number)
    return samples


def decode(payload):
    require(len(payload) == BYTES, 'The receipt must hold exactly %d bytes.' % BYTES)
    w = struct.unpack_from('<%dQ' % HEAD, payload)
    magic, version, size, cycles, runs, matched = w[:6]
    require((magic, size) == (MAGIC, BYTES) and version in (1, 2), 'The receipt header differs (a failure record, or another image).')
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
        if version == 2:
            require(first == i % 2, 'Unexpected graph order in cycle %d.' % (i + 1))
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
    if version == 2:
        samples = decode_rates(payload[HEAD * 8 + 32 * CYCLES:])
        result['rate_commands'] = samples
        result['middle_mode'] = 'high' if samples[1]['mode'] == 1 else 'low'
        # Compare like jobs. Cycle 1 opens from cold, so its first job has no restart.
        result['intervals'] = []
        for begin, end, slot in ((0, 6, 0), (6, 14, 2), (14, 20, 4)):
            times = {g: {'restart': [], 'load': []} for g in GRAPHS}
            for i in range(begin, end):
                first, second = GRAPHS[i % 2], GRAPHS[1 - i % 2]
                if i:
                    times[first]['restart'].append(rows[i]['run_us'][first])
                times[second]['load'].append(rows[i]['run_us'][second])
            result['intervals'].append({'cycles': [begin + 1, end], 'mhz': samples[slot]['mhz'], 'run_us': times})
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
    if 'rate_commands' in result:
        if tuple(result['clock_before'][k] for k in ('cpu_l_mhz', 'cpu_b_mhz', 'dsu_mhz')) != (1794, 2002, 1274):
            found.append('CPU or DSU away from the high point')
        if any(min(r['run_us'].values()) <= 0 or not r['close_us'] for r in result['cycle']):
            found.append('missing job or close time')
    return found


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('payload', type=Path)
    args = parser.parse_args()
    result = decode(args.payload.read_bytes())
    print(json.dumps({**result, 'failures': failures(result)}, sort_keys=True, indent=1))


if __name__ == '__main__':
    main()
