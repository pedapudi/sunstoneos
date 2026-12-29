#!/usr/bin/env python3
"""Decode and judge the receipt of the NPU graph application (receipt.h); this module never opens a board."""
import argparse
import json
from pathlib import Path
import struct

MAGIC = 0x5048415247554e50
BYTES = 1728
STATUS = ('match', 'mismatch', 'refused', 'failed', 'timeout', 'not run', 'fault')
HEADER = 16
MARKS = ('captured', 'progress done', 'settle', 'finished', 'reply posted', 'cancel done', 'reinit', 'ready',
         'client waits', 'client woke', 'client read', 'recover failed')


def marks_named(value):
    return [name for bit, name in enumerate(MARKS) if value >> bit & 1]


def require(condition, message):
    if not condition:
        raise ValueError(message)


def decode(raw, names=None, sizes=None, faults=(), queue=False, sequence=False):
    """Decode the receipt. names and sizes (input and output bytes per graph) bind the listing the image was built from."""
    require(len(raw) == BYTES, 'The receipt must hold exactly 1728 bytes.')
    words = struct.unpack('<216Q', raw)
    magic, version, size, count, completed, matched, closed, start, stop = words[:9]
    require((magic, version, size) == (MAGIC, 1, BYTES), 'The receipt header differs (a failure record, or another image).')
    require(0 < count <= 16, 'The graph count is outside 1 to 16.')
    graphs = []
    for i in range(count):
        index, input_bytes, output_bytes, status, first, observed, expected, ticks = words[HEADER + 8 * i:HEADER + 8 * i + 8]
        require(index == i and status < len(STATUS), 'Graph record %d identity or status differs.' % i)
        row = {'index': i, 'name': names[i] if names else None, 'input_bytes': input_bytes, 'output_bytes': output_bytes,
               'status': STATUS[status], 'first_difference': first, 'observed': observed, 'expected': expected,
               'us': ticks / 24}
        if sizes:
            require((input_bytes, output_bytes) == tuple(sizes[i]), 'Graph %d sizes differ from the listing.' % i)
        row['differing_bytes'] = struct.unpack_from('<I', raw, 1152 + 4 * i)[0]
        row['max_error_16bit'] = struct.unpack_from('<I', raw, 1216 + 4 * i)[0]
        if row['status'] == 'fault':
            # The fault record: the address, the MMU status, the canary CRC, the service's marks and the wait window.
            row['fault'] = {'mmu_address': first, 'mmu_status': observed, 'canary_crc': expected,
                            'marks': row['differing_bytes'], 'marks_named': marks_named(row['differing_bytes']),
                            'window_ms': row['max_error_16bit']}
        graphs.append(row)
    result = {'count': count, 'completed': completed, 'matched': matched, 'sdk_closed': closed,
              'elapsed_us': (stop - start) / 24, 'graphs': graphs}
    require(completed <= count and matched <= completed, 'The receipt counts disagree.')
    if words[15] and not (queue or sequence):
        for i, row in enumerate(graphs):
            ticks, emitted = struct.unpack_from('<QQ', raw, 1280 + 16 * i)
            require(emitted <= words[15], 'Compiled graph exceeds the shared buffer.')
            row.update(compile_us=ticks / 24, compiled_bytes=emitted)
        result['compiler'] = {'buffer_bytes': words[15],
                              'largest_graph_bytes': max(g['compiled_bytes'] for g in graphs),
                              'total_us': sum(g['compile_us'] for g in graphs)}
    if sequence:
        result['sequence'] = sequence_of(result, raw)
        result['clock'] = clock_of(words[9:16])
    if queue:
        result['queue'] = queue_rows(result)
        if words[15]:
            result['pending_to_irq_us'] = words[15] / 24
        result['clock'] = clock_of(words[9:16])
        if latency_of(raw):
            result['latency'] = latency_of(raw)
        if idle_of(raw, start):
            result['idle'] = idle_of(raw, start)
        if gaps_of(raw):
            result['gaps'] = gaps_of(raw)
        result['clock'] = clock_of(words[9:16])
    result['passed'] = (matched == count - len(faults) and completed == matched and closed == 1 and
                        all(g['status'] == ('fault' if g['index'] in faults else 'match') for g in graphs))
    return result


ANY = {'min': 0, 'max': 4294967295}
# CRC-32 of the canary pattern (apps/os/npu.c): word i is i * 0x9e3779b1 xor 0xc0ffee11, 1 MiB.
CANARY_CRC = 0x4696ca8e


def expectation(sizes, faults=None, compile_bytes=None):
    """Check each word except the measured times. For compile images, supply the authenticated graph lengths
    in list order as compile_bytes.

    faults maps the index of a graph that must fail with an NPU MMU exception to its expected faulting address: that
    record holds status 6, the address, any MMU status, the CRC-32 of the unchanged canary and any marks and window."""
    faults = faults or {}
    good = len(sizes) - len(faults)
    words64 = [MAGIC, 1, BYTES, len(sizes), good, good, 1, None, None] + [0] * 7
    for i, (inputs, outputs) in enumerate(sizes):
        if i in faults:
            words64 += [i, inputs, outputs, 6, faults[i], None, CANARY_CRC, None]
        else:
            words64 += [i, inputs, outputs, 0, 0, 0, 0, None]
    words64 += [0] * (BYTES // 8 - len(words64))
    words = []
    for value in words64:
        words += [ANY, ANY] if value is None else [value & 0xffffffff, value >> 32]
    if compile_bytes is not None:
        require(len(compile_bytes) == len(sizes), 'Expected one compiled length per graph.')
        words[30] = 2496 + 49472 + 136  # compile.c, 8 x 176 projection bound
        for i, length in enumerate(compile_bytes):
            pos = 1280 // 4 + 4 * i
            words[pos:pos+4] = [ANY, ANY, length, 0]
    for i in faults:  # the marks and the window are measured, not predicted
        words[1152 // 4 + i] = ANY
        words[1216 // 4 + i] = ANY
    return {'schema': 'sunstone-board-expect-u32-v1', 'words': words}


def clock_of(r):
    """The CPU clock record that the queue image read before and after the sweep (apps/npu-graphs/main.c clock_words):
    applied points of the little (Cortex-A55) and big clusters in MHz, their rails in mV, the DSU point, the transitions
    made and the core of the submitting task."""
    def one(a, b):
        return {'little_mhz': a & 0xffff, 'big_mhz': a >> 16 & 0xffff, 'core': a >> 32 & 0xff, 'transitions': a >> 40,
                'little_mv': b & 0xffff, 'big_mv': b >> 16 & 0xffff, 'dsu_mhz': b >> 32 & 0xffff}
    return {'before': one(r[0], r[1]), 'after': one(r[3], r[4])}


def sequence_of(result, raw):
    """The sequence study (NPU_GRAPHS_SEQUENCE): graphs per round, rounds, the time of a whole round and which outputs matched.

    Record 0 holds the graphs per round (input_bytes), the rounds (output_bytes), the ticks of all rounds (first_difference),
    the submit refusals (observed), the longest round (expected) and the shortest (ticks). Record 1 holds the bit mask of the
    graphs whose output equals the simulator's (input_bytes), the graph count (output_bytes) and the sum of wrong bytes
    (first_difference). differing_bytes[i] and then max_error[i] hold the wrong bytes of graph i."""
    a, b = result['graphs'][0], result['graphs'][1]
    n, rounds = a['input_bytes'], a['output_bytes']
    wrong = [struct.unpack_from('<I', raw, 1152 + 4 * i)[0] for i in range(min(n, 16))]
    wrong += [struct.unpack_from('<I', raw, 1216 + 4 * i)[0] for i in range(n - 16)] if n > 16 else []
    return {'graphs': n, 'rounds': rounds, 'round_us_mean': a['first_difference'] / 24 / rounds,
            'round_us_min': a['us'], 'round_us_max': a['expected'] / 24, 'refusals': a['observed'],
            'matched_mask': b['input_bytes'], 'all_match': b['input_bytes'] == (1 << n) - 1, 'wrong_bytes': wrong}


def sequence_expectation(n, rounds):
    """The sequence receipt as u32 words: counts and the outputs exact, the times and refusals measured."""
    words64 = [MAGIC, 1, BYTES, 2, 2, 2, 1, None, None] + [None] * 6 + [0]
    words64 += [0, n, rounds, 0, None, None, None, None]
    words64 += [1, (1 << n) - 1, n, 0, 0, 0, 0, None]
    words64 += [0] * (BYTES // 8 - len(words64))
    words = []
    for value in words64:
        words += [ANY, ANY] if value is None else [value & 0xffffffff, value >> 32]
    return {'schema': 'sunstone-board-expect-u32-v1', 'words': words}


def queue_rows(result):
    """The backpressure study (NPU_GRAPHS_QUEUE): record i holds the in-flight limit k in input_bytes, the jobs in
    output_bytes, the counter ticks of all jobs in first_difference and the submit refusals in observed. The rows give
    jobs per second, microseconds per job and refusals for each k; the receipt's differing_bytes is the wrong output
    bytes after the last job."""
    rows = []
    for g in result['graphs']:
        if g['input_bytes'] == 2 and rows and rows[-1].get('link'):
            # The joined row (NPU_GRAPHS_JOINED): the linked pair as one joined sequence of 2 parts. The first joined job ran
            # after a 20 ms idle gap, which lets the idle power owner gate the NPU, and with handle 2's input and output
            # zeroed, so both outputs equal the reference only if it ran both parts in order after the ungate; then
            # output_bytes control pairs and as many joined jobs. The two wrong-byte counts accumulate over
            # the first job and a final replay with both outputs cleared again.
            rounds = g['output_bytes']
            rows.append({'joined': True, 'first_joined_us': g['us'], 'joined_us': g['first_difference'] / 24 / rounds,
                         'pair_us': g['observed'] / 24 / rounds, 'rounds': rounds, 'wrong_first_output_bytes': g['expected'],
                         'wrong_output_bytes': g['differing_bytes'], 'status': g['status']})
            continue
        last = result['graphs'][-1]
        if g['input_bytes'] == 1 and g['output_bytes'] == 1 and (g is last or (last['input_bytes'] == 2 and g['index'] == last['index'] - 1)):
            # The link row: one link chosen at open, one pair of jobs; the output of the second handle is the reference
            # only if the first handle's output reached its input.
            rows.append({'link': True, 'pair_us': g['first_difference'] / 24, 'wrong_output_bytes': g['differing_bytes'],
                         'status': g['status']})
            continue
        total_us = g['first_difference'] / 24
        rows.append({'k': g['input_bytes'], 'jobs': g['output_bytes'], 'refusals': g['observed'], 'total_us': total_us,
                     'us_per_job': total_us / g['output_bytes'], 'jobs_per_s': g['output_bytes'] / (total_us / 1e6),
                     'wrong_output_bytes': g['differing_bytes'], 'status': g['status']})
    return rows


LATENCY_AT = 1280 // 4      # word of the latency count in the receipt's padding (NPU_GRAPHS_QUEUE_LAT); 100 tick words follow
DIFFER_AT, MAX_ERROR_AT = 1152 // 4, 1216 // 4


def latency_of(raw):
    """The single-job latencies of an image built with NPU_GRAPHS_QUEUE_LAT: percentiles in microseconds, or None."""
    count = struct.unpack_from('<I', raw, 4 * LATENCY_AT)[0]
    if not 0 < count <= 100:
        return None
    ticks = sorted(struct.unpack_from('<%dI' % count, raw, 4 * LATENCY_AT + 4))
    return {'count': count, 'min_us': ticks[0] / 24, 'p50_us': ticks[count // 2] / 24,
            'p99_us': ticks[min(count - 1, int(count * 0.99))] / 24, 'max_us': ticks[-1] / 24}


IDLE_MARKER, IDLE_GROUPS, IDLE_JOBS, IDLE_GAPS_US = 0x454c4449, 3, 32, (0, 5000, 20000)
GAPS_MARKER = 0x53504147


def gaps_of(raw):
    """The joined image (NPU_GRAPHS_JOINED): the times in microseconds of one job after a 20 ms idle gap before the sweep
    and of one after the sweep, or None."""
    if struct.unpack_from('<I', raw, 4 * LATENCY_AT + 4)[0] != GAPS_MARKER:
        return None
    before, after = struct.unpack_from('<2I', raw, 4 * LATENCY_AT + 8)
    return {'before_sweep_us': before / 24, 'after_sweep_us': after / 24}


def idle_of(raw, start):
    """The idle clock gate study (NPU_GRAPHS_IDLE): per gap group (0, 5 and 20 ms before each job) the job times in
    microseconds, and the four thermal phases (clocks gated, on, on, gated) as absolute counter microseconds, the time base
    of the OS thermal rows, with their job counts; or None."""
    if struct.unpack_from('<I', raw, 4 * LATENCY_AT + 4)[0] != IDLE_MARKER:
        return None
    words = struct.unpack_from('<%dI' % (IDLE_GROUPS * IDLE_JOBS + 9), raw, 4 * LATENCY_AT + 8)
    groups = []
    for g, gap in enumerate(IDLE_GAPS_US):
        us = sorted(t / 24 for t in words[g * IDLE_JOBS:(g + 1) * IDLE_JOBS])
        groups.append({'gap_us': gap, 'min_us': us[0], 'p50_us': us[IDLE_JOBS // 2], 'max_us': us[-1],
                       'mean_us': sum(us) / IDLE_JOBS})
    bounds = [start // 24 + b for b in words[IDLE_GROUPS * IDLE_JOBS:IDLE_GROUPS * IDLE_JOBS + 5]]
    jobs = words[IDLE_GROUPS * IDLE_JOBS + 5:]
    phases = [{'clocks': ('gated', 'on', 'on', 'gated')[p], 'begin_us': bounds[p], 'end_us': bounds[p + 1], 'jobs': jobs[p]}
              for p in range(4)]
    return {'groups': groups, 'gated_minus_ungated_p50_us': groups[2]['p50_us'] - groups[1]['p50_us'], 'phases': phases}


def queue_expectation(depths, jobs, link=True, latency=0, engine_tolerance=None, joined=0, drain=False):
    """The queue-mode receipt as u32 words: the counts and the output check are exact; the times and the refusals,
    which the study measures, are not.

    latency is the NPU_GRAPHS_QUEUE_LAT job count of the image: the receipt's padding then holds that count and as many
    measured ticks, which are not predicted. engine_tolerance is for graphs with half-precision tensors, whose engine
    results differ from the SDK simulator's by rounding (at most this many 16-bit steps, the same on every run): the match
    counts and statuses may read mismatch, the number of differing bytes is measured and the largest error must not exceed
    the tolerance. Without it the outputs must equal the simulator's byte for byte."""
    # joined is the JOINED_ROUNDS of an image built with NPU_GRAPHS_JOINED: its row follows the link row, and both its
    # outputs must equal the reference.
    n = len(depths) + (1 if link else 0) + (1 if joined else 0)
    words64 = [MAGIC, 1, BYTES, n, n, n, 1, None, None] + [None] * 6 + [0]   # the clock words are measured
    for i, k in enumerate(depths):
        words64 += [i, k, jobs, 0, None, None, 0, None]
    if link:  # one link, one pair; the pair's time is measured, its output must equal the reference
        words64 += [len(depths), 1, 1, 0, None, 0, 0, None]
    if joined:  # two parts, the rounds; the times are measured, the wrong bytes of the first output are zero
        words64 += [len(depths) + 1, 2, joined, 0, None, None, 0, None]
    words64 += [0] * (BYTES // 8 - len(words64))
    words = []
    for value in words64:
        words += [ANY, ANY] if value is None else [value & 0xffffffff, value >> 32]
    if drain:
        require(joined, 'Drain requires the joined pair and IRQ wake timing.')
        words[30] = {'min': 1, 'max': 24000000}  # pending through IRQ, within the job's one second
    if joined:  # the gap words: the marker and two measured job times
        words[LATENCY_AT + 1:LATENCY_AT + 4] = [GAPS_MARKER, ANY, ANY]
    if latency:
        words[LATENCY_AT] = latency
        words[LATENCY_AT + 1:LATENCY_AT + 1 + latency] = [ANY] * latency
    if engine_tolerance is not None:
        words[10] = {'min': 0, 'max': n}                           # graphs matched
        for i in range(n):
            words[2 * (HEADER + 8 * i + 3)] = {'min': 0, 'max': 1}   # status: match or mismatch
            words[DIFFER_AT + i] = ANY
            words[MAX_ERROR_AT + i] = {'min': 0, 'max': engine_tolerance}
    return {'schema': 'sunstone-board-expect-u32-v1', 'words': words}


def freeze_decoder(destination, names, sizes, faults=(), queue=False, sequence=False):
    """Bind a standalone decode(payload) to the model list and tensor sizes the image was built from."""
    source = Path(__file__).read_text()
    source += '\nNAMES = %r\nSIZES = %r\nFAULTS = %r\nQUEUE = %r\nSEQUENCE = %r\n_bound_decode = decode\n' % (names, sizes, tuple(faults), queue, sequence)
    source += 'def decode(payload):\n    return _bound_decode(payload, NAMES, SIZES, FAULTS, QUEUE, SEQUENCE)\n'
    Path(destination).write_text(source)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('payload', type=Path)
    args = parser.parse_args()
    print(json.dumps(decode(args.payload.read_bytes()), sort_keys=True, indent=1))


if __name__ == '__main__':
    main()


# The chain study (apps/npu-graphs/chain.h, NPU_GRAPHS_CHAIN): its result is not the graph receipt.
CHAIN_MAGIC = 0x5453455248435053
CHAIN_MAX_GRAPHS, CHAIN_MAX_RECORDS, CHAIN_MAX_STAT_RECORDS, CHAIN_MAX_ROWS = 24, 64, 16, 128
CHAIN_HEAD = struct.Struct('<8Q3Q3Q')
CHAIN_BYTES = 33904


def chain_decode(raw):
    """Decode the result of the chain application: times in microseconds, the statistics of every graph against its float
    reference, and the greedy token of every frame of every record."""
    require(len(raw) == CHAIN_BYTES, 'The chain result must hold exactly %d bytes.' % CHAIN_BYTES)
    magic, version, graphs, records, reference_records, rows, start, stop = struct.unpack_from('<8Q', raw, 0)
    require((magic, version) == (CHAIN_MAGIC, 1), 'The chain result header differs.')
    before, after = struct.unpack_from('<3Q', raw, 64), struct.unpack_from('<3Q', raw, 88)
    offset = 112
    series = {}
    for name in ('record', 'wait', 'rescale', 'decode'):
        series[name] = [t / 24 for t in struct.unpack_from('<%dQ' % CHAIN_MAX_RECORDS, raw, offset)[:records]]
        offset += 8 * CHAIN_MAX_RECORDS
    stats = []
    for r in range(reference_records):
        row = []
        for g in range(graphs):
            dot, aa, bb, worst, fl = struct.unpack_from('<5q', raw, offset + 40 * (r * CHAIN_MAX_GRAPHS + g))
            row.append({'cosine': dot / ((aa * bb) ** 0.5) if aa > 0 and bb > 0 else None, 'max_abs': worst / 2.0 ** fl,
                        'rms_ref': ((bb * 65536.0 / (1 << 0)) ** 0.5) / 2.0 ** fl})
        stats.append(row)
    offset += 40 * CHAIN_MAX_STAT_RECORDS * CHAIN_MAX_GRAPHS
    tokens = [list(struct.unpack_from('<%dH' % rows, raw, offset + 2 * CHAIN_MAX_ROWS * r)) for r in range(records)]
    return {'graphs': graphs, 'records': records, 'reference_records': reference_records, 'rows': rows,
            'clock': {'before': clock_of([before[0], before[1], 0, before[0], before[1], 0, 0]),
                      'after': clock_of([after[0], after[1], 0, after[0], after[1], 0, 0])},
            'elapsed_us': (stop - start) / 24, 'us': series, 'stats': stats, 'tokens': tokens}


def chain_expectation():
    """Every word of the chain result is measured except the header's magic and version."""
    words = [{'min': 0, 'max': 4294967295}] * (CHAIN_BYTES // 4)
    words[0:4] = [CHAIN_MAGIC & 0xffffffff, CHAIN_MAGIC >> 32, 1, 0]
    return {'schema': 'sunstone-board-expect-u32-v1', 'words': words}


def freeze_chain_decoder(destination):
    source = Path(__file__).read_text()
    source += '\ndef decode(payload):\n    return chain_decode(payload)\n'
    Path(destination).write_text(source)
