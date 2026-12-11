#!/usr/bin/env python3
"""Host side of storage-fs-test: the mode input, the independent computation of what the files must hold, and the decoder of
the application's 2,048-byte result (struct sfq_result in qualify.h).

Modes: 1 the functional pass and the three throughput steps; 2 the power-loss writer (no result: the session is cut); 3 the power-loss
check after the cut; 4 the SD and FAT32 limits check; 5 paced writes and odd-sized reads."""
import hashlib
import struct

TAG = 0x5346515445535421
COUNTER_HZ = 24_000_000
RESULT_BYTES = 2048
SEED_FUNC, SEED_REPL, SEED_CUT = 0x46, 0x52, 0x43
FIRST_PIECES = (1, 511, 512, 513, 4096, 65536, 100003, 1048576, 1048583)
SECOND_PIECES = (777, 3, 262144, 1000003)
FUNC_BYTES = sum(FIRST_PIECES) + sum(SECOND_PIECES)
REPL_BYTES = 100000
CUT_STATUS = {0x10: 'no data file', 0x11: 'no marker records', 0x12: 'data file shorter than a marker', 0x13: 'content mismatch',
              0x14: 'marker file corrupt', 0x15: 'write after recovery failed'}
STATUS = {1: 'bounds refused', 2: 'flush region refused', 3: 'no block device', 4: 'no single FAT32 partition in the MBR', 5: 'mount failed',
          7: 'unmount failed', 8: 'file error before the cut', 9: 'unknown mode', 10: 'no room for the cut window', 0x20: 'functional step failed',
          0x21: 'throughput step failed', 0x22: 'limits operation failed', 0x23: 'card did not close', **CUT_STATUS}
RATE = 'request_bytes total_bytes requests write_ticks fsync_ticks close_ticks p50 p99 p999 max mismatches status period_ticks overruns slow_calls slow_at0 slow_at1 slow_at2 slow_at3 slow_ticks0 slow_ticks1 slow_ticks2 slow_ticks3'.split()
RAW = 'raw_start_sector raw_run_bytes raw_run_ticks raw_run_max_ticks raw_run_status raw_piece_bytes raw_piece_ticks raw_piece_status'.split()
HEAD = 'tag mode status detail counter_hz au_sectors buffer_bytes partition_base func_step func_errno func_bytes func_repl_bytes func_remounts'.split()
CUT = ('cut_marker cut_size cut_records cut_bad_records cut_mismatches cut_first_mismatch cut_post_write cut_recoveries cut_recovered_clusters '
       'wear_bytes wear_data_bytes wear_metadata_bytes wear_syncs wear_flushes').split()
TAIL = 'cpu_hz app_core'.split()
LIMITS = ('card_sectors partition_sectors path_bytes writers readers written_bytes read_bytes error_operation error_file error_errno '
          'enable_ticks mbr_ticks mount_ticks unmount_ticks retire_ticks').split()
LIMIT_OPERATIONS = 'mkdir open write fsync close remount reopen read eof read_close unlink'.split()


def mode_input(mode, param=0):
    """The mode input: the mode (u32), a zero word and, for mode 2, the bytes between fsyncs (u32 at byte 8; 0 selects 1 MiB)."""
    return struct.pack('<III', mode, 0, param).ljust(4096, b'\0')


def _mix(x):
    x &= (1 << 64) - 1
    x ^= x >> 30; x = x * 0xbf58476d1ce4e5b9 & (1 << 64) - 1; x ^= x >> 27; x = x * 0x94d049bb133111eb & (1 << 64) - 1; x ^= x >> 31
    return x


def stream_bytes(seed, offset, n):
    """Byte i of stream `seed` is byte (i mod 8) of mix(i // 8 + seed * 0x9e3779b97f4a7c15), little-endian (qualify.c:sfq_fill)."""
    first, last = offset >> 3, (offset + n - 1) >> 3
    words = b''.join(struct.pack('<Q', _mix(w + seed * 0x9e3779b97f4a7c15)) for w in range(first, last + 1))
    return words[offset & 7:(offset & 7) + n]


def expected_functional():
    return {'func_hash': hashlib.sha256(stream_bytes(SEED_FUNC, 0, FUNC_BYTES)).hexdigest(),
            'func_repl_hash': hashlib.sha256(stream_bytes(SEED_REPL, 0, REPL_BYTES)).hexdigest()}


def decode(payload):
    if len(payload) != RESULT_BYTES:
        raise ValueError(f'storage-fs result is {len(payload)} bytes, not {RESULT_BYTES}.')
    at = 0
    out = {}

    def take(names):
        nonlocal at
        out.update(zip(names, struct.unpack_from('<%dQ' % len(names), payload, at)))
        at += 8 * len(names)
    take(HEAD)
    out['func_hash'] = payload[at:at + 32].hex(); at += 32
    out['func_repl_hash'] = payload[at:at + 32].hex(); at += 32
    for group in ('rate', 'paced'):
        out[group] = []
        for _ in range(3):
            out[group].append(dict(zip(RATE, struct.unpack_from('<%dQ' % len(RATE), payload, at))))
            at += 8 * len(RATE)
    take(RAW)
    take(CUT)
    out['sdmode'] = list(struct.unpack_from('<5Q', payload, at)); at += 40
    out['diag'] = list(struct.unpack_from('<4Q', payload, at)); at += 32
    take(TAIL)
    if out['tag'] != TAG:
        raise ValueError('storage-fs result has the wrong tag.')
    if out['mode'] == 4:
        at += 6 * 8  # odd_read_ticks and the reserved words in struct sfq_result
        out['limits'] = limits = dict(zip(LIMITS, struct.unpack_from('<15Q', payload, at)))
        at += len(LIMITS) * 8
        limits['operations'] = ops = {}
        for name in LIMIT_OPERATIONS:
            calls, ticks, max_ticks = struct.unpack_from('<3Q', payload, at)
            at += 3 * 8
            ops[name] = {'calls': calls, 'total_us': ticks / 24, 'max_us': max_ticks / 24}
        for key in LIMITS[-5:]:
            limits[key.removesuffix('_ticks') + '_us'] = limits[key] / 24
    sec = lambda t: t / COUNTER_HZ
    if out['mode'] == 5:
        take(('odd_read_ticks',))
        if out['odd_read_ticks']:
            out['odd_read_mb_s'] = out['rate'][0]['total_bytes'] / sec(out['odd_read_ticks']) / 1e6
    for rate in out['rate'] + out['paced']:
        if rate['write_ticks']:
            rate['write_mb_s'] = rate['total_bytes'] / sec(rate['write_ticks']) / 1e6
            rate['with_fsync_close_mb_s'] = rate['total_bytes'] / sec(rate['write_ticks'] + rate['fsync_ticks'] + rate['close_ticks']) / 1e6
            for k in ('p50', 'p99', 'p999', 'max'):
                rate[k + '_ms'] = sec(rate[k]) * 1e3
            rate['fsync_ms'] = sec(rate['fsync_ticks']) * 1e3
            rate['close_ms'] = sec(rate['close_ticks']) * 1e3
    if out['raw_run_ticks']:
        out['raw_run_mb_s'] = out['raw_run_bytes'] / sec(out['raw_run_ticks']) / 1e6
    if out['raw_piece_ticks']:
        out['raw_piece_mb_s'] = out['raw_piece_bytes'] / sec(out['raw_piece_ticks']) / 1e6
    out['cpu_mhz'] = out['cpu_hz'] / 1e6
    return out


def functional_failures(d):
    want = expected_functional()
    bad = []
    if d['func_step']:
        bad.append(f"functional step {d['func_step']} failed, errno {d['func_errno']}")
    if d['func_bytes'] != FUNC_BYTES:
        bad.append(f"file size {d['func_bytes']}, expected {FUNC_BYTES}")
    for k in want:
        if d[k] != want[k]:
            bad.append(f'{k} {d[k]} differs from the independent computation {want[k]}')
    return bad


def failures(d):
    """Return failures for a mode that returns a result."""
    if d['mode'] == 1:
        bad = [] if d['status'] in (0, 0x20, 0x21) else [f"status {d['status']} ({STATUS.get(d['status'])}) detail {d['detail']}"]
        bad += functional_failures(d)
        for i, r in enumerate(d['rate'] + d['paced']):
            if r['status'] or r['mismatches'] or r['requests'] * r['request_bytes'] != r['total_bytes']:
                bad.append(f"rate step {i}: status {r['status']} mismatches {r['mismatches']} requests {r['requests']}")
        return bad
    if d['mode'] == 3:
        if d['status']:
            return [f"status {d['status']} ({STATUS.get(d['status'])}) marker {d['cut_marker']} size {d['cut_size']} mismatches {d['cut_mismatches']}"]
        return [] if d['cut_post_write'] and d['cut_size'] >= d['cut_marker'] > 0 else ['the check passed without a marker or a later write']
    if d['mode'] == 4:
        limits = d['limits']
        if d['status']:
            step = limits['error_operation']
            operation = LIMIT_OPERATIONS[step - 1] if 0 < step <= len(LIMIT_OPERATIONS) else d['detail']
            return [f"status {d['status']} ({STATUS.get(d['status'])}), operation {operation}, "
                    f"file index {limits['error_file']}, errno {limits['error_errno']}"]
        bad = []
        expected = {'path_bytes': 278, 'writers': 9, 'readers': 9, 'written_bytes': 528384, 'read_bytes': 528384}
        for name, want in expected.items():
            if limits[name] != want:
                bad.append(f'{name} is {limits[name]}, expected {want}')
        calls = (2, 9, 9, 9, 9, 1, 9, 9, 9, 9, 11)
        for name, want in zip(LIMIT_OPERATIONS, calls):
            if limits['operations'][name]['calls'] != want:
                bad.append(f"{name} ran {limits['operations'][name]['calls']} times, expected {want}")
        if not d['sdmode'][0] & 1 or not d['sdmode'][1]:
            bad.append('card identification did not report a valid negotiated clock')
        if not (d['partition_base'] > 0 and 0 < limits['partition_sectors'] <= limits['card_sectors'] - d['partition_base']):
            bad.append('reported FAT32 partition lies outside the reported card capacity')
        return bad
    if d['mode'] == 5:
        bad = [] if not d['status'] else [f"status {d['status']} ({STATUS.get(d['status'])}) detail {d['detail']}"]
        for r, request, total in zip(d['paced'] + [d['rate'][0]], (4096, 65536, 1048576, 1003), (24 << 20,) * 3 + (1003 * 8192,)):
            if (r['status'] or r['mismatches'] or r['request_bytes'] != request or r['total_bytes'] != total or
                    r['requests'] != total // request or not r['period_ticks']):
                bad.append(f"paced {request}-byte step: status {r['status']} mismatches {r['mismatches']} requests {r['requests']}")
        if not d['odd_read_ticks']:
            bad.append('odd-sized read-back reported no measured time')
        return bad
    return [f"mode {d['mode']} returns no checked result"]
