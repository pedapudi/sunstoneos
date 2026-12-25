#!/usr/bin/env python3
"""Decode the large-region-test result (apps/large-region-test/main.c): the read of /input/read-test into acquired memory,
the bandwidth passes over that memory and, in a card boot, the SD owner's wait snapshots."""
import hashlib
import struct

TAG_DONE = 0x4C52544F4E45
STEPS = {1: 'stat', 2: 'acquire', 3: 'open', 4: 'read', 5: 'size'}
# The XOR of the 64-bit words of the 512 MiB file (tools/region_test_file.py fold, EXPECTED_FOLD). The memory beyond the file is
# acquired zeroed, and three full passes fold to one, so the full passes' fold equals it; the ten control passes fold to zero.
FILE_FOLD = 0xdb08bd2169fa9ae6
SD_MAGIC = 0x53444F57414B4531
STATS = struct.Struct('<3Q15I4xQ16H')
COUNTER_HZ = 24000000
WAKE_BIN_TICKS = 12      # SS_STORAGE_WAKE_BIN_TICKS: 0.5 us bins, the last open-ended


def wake_quantile(bins, count, fraction):
    """The upper edge, in us, of the bin that holds the given fraction of the timed wakes (None for the open last bin)."""
    need, seen = fraction * count, 0
    for index, value in enumerate(bins):
        seen += value
        if seen >= need:
            return None if index == len(bins) - 1 else (index + 1) * WAKE_BIN_TICKS * 1e6 / COUNTER_HZ
    return None


def stats(payload, offset):
    words = STATS.unpack_from(payload, offset)
    count, bins = words[16], list(words[19:35])
    return dict(elapsed_us=words[0], asleep_us=words[1], wakes=words[2],
                irq_cores=words[3], owner_cores=words[4], caller_cores=words[5],
                irq_entries=list(words[6:14]), irq_stray=words[14], irq_recheck=words[15],
                wake_count=count, wake_bins=bins,
                wake_max_us=words[17] * 1e6 / COUNTER_HZ,
                wake_mean_us=words[18] * 1e6 / COUNTER_HZ / count if count else None,
                wake_p50_us=wake_quantile(bins, count, 0.5) if count else None,
                wake_p99_us=wake_quantile(bins, count, 0.99) if count else None)


SD_TAG = 0x5344524541443031
SD_STEPS = ('ok', 'input', 'memory', 'open', 'card', 'limit', 'stats', 'read', 'data', 'recovery')
SD_SECTORS = 16384
SD_BYTES = SD_SECTORS * 512
SD_HEADER = struct.Struct("<2Q4I")


def sd_reference(summary, backup):
    """Build /input/sd-read from a trusted sd-backup-probe decode summary and its sector records."""
    if (summary['reason'] or summary['captured'] != SD_SECTORS or len(backup) != SD_SECTORS * 520 or
            hashlib.sha256(backup).hexdigest() != summary['backup_sha256']):
        raise ValueError('Expected a verified 8 MiB SD capture.')
    capacity = summary['card_sectors']
    first, = struct.unpack_from('<Q', backup)
    if first + SD_SECTORS > capacity:
        raise ValueError('SD capture exceeds card capacity.')
    cid = struct.unpack('>4I', bytes.fromhex(summary['cid']))
    data = bytearray(SD_HEADER.pack(capacity, first, *cid))
    for index, (sector, block) in enumerate(struct.iter_unpack('<Q512s', backup)):
        if sector != first + index:
            raise ValueError('SD capture must be contiguous.')
        data.extend(block)
    return bytes(data)


def decode_sd(payload):
    tag, capacity, first, sectors, *words = struct.unpack_from('<4Q8I', payload)
    cid = ''.join(f'{word:08x}' for word in words[:4])
    limit, step, completed, mismatch = words[4:]
    flags, hz, tune, log, faults, *diagnostic = struct.unpack_from('<9Q', payload, 64)
    ticks = struct.unpack_from('<22I4Q', payload, 136 + 2 * STATS.size)
    passes = []
    at = 0
    for index, size in enumerate((2040, 8192, 8192, 2040)):
        lengths = [size] * (SD_SECTORS // size)
        if SD_SECTORS % size:
            lengths.append(SD_SECTORS % size)
        elapsed = ticks[22 + index] / 24
        # read_attempt_us at four-bit SDR104. Request times also include
        # scheduling and copying, outside the controller's deadline.
        budgets = [101032 + (n * 1042 * 1000000 + hz - 1) // hz for n in lengths] if hz else []
        passes.append(dict(limit=size, sectors=lengths, attempt_budget_us=budgets,
                           request_us=[t / 24 for t in ticks[at:at + len(lengths)]],
                           elapsed_us=elapsed, mb_s=SD_BYTES / elapsed if elapsed else None))
        at += len(lengths)
    return dict(tag=tag, capacity=capacity, first=first, sectors=sectors, cid=cid, limit=limit,
                step=SD_STEPS[step] if step < len(SD_STEPS) else step, completed=completed,
                mismatch=mismatch if step == 8 else None, mode=flags, hz=hz, tune=tune, log=log,
                restarts=flags >> 40 & 255, faults=faults, diagnostic=diagnostic,
                before=stats(payload, 136), after=stats(payload, 136 + STATS.size), passes=passes)


def sd_failures(d, reference):
    errors = []
    if d['step'] != 'ok' or d['completed'] != 22:
        errors.append(f"SD comparison stopped at {d['step']} after {d['completed']} requests.")
    actual = SD_HEADER.pack(d['capacity'], d['first'], *struct.unpack('>4I', bytes.fromhex(d['cid'])))
    if (not reference or actual != reference[:SD_HEADER.size] or
            d['sectors'] != SD_SECTORS or d['limit'] != 8192):
        errors.append('Missing SD reference or mismatched card, extent or command limit.')
    if d['mode'] & 0x1f1 != 0x131 or d['hz'] != 200000000 or d['restarts'] or d['faults'] or d['diagnostic'][0]:
        errors.append('The card did not sustain 200 MHz SDR104 without recovery.')
    before, after = d['before'], d['after']
    if (after['irq_cores'] != 1 or sum(after['irq_entries']) <= sum(before['irq_entries']) or
            after['irq_stray'] or after['irq_recheck']):
        errors.append('SD interrupts were missing, misrouted, stray or late.')
    for run in d['passes']:
        if not all(run['request_us']) or sum(run['request_us']) > run['elapsed_us'] + 1 / 24:
            errors.append('Incomplete SD timing observations.')
            break
    return errors


def decode(payload):
    if len(payload) != 512:
        raise ValueError('The region result must contain 512 bytes.')
    if struct.unpack_from('<Q', payload)[0] == SD_TAG:
        return decode_sd(payload)
    words = struct.unpack_from('<27Q', payload)
    magic, idle_us = struct.unpack_from('<2Q', payload, 216)
    if words[0] != TAG_DONE:
        return dict(tag=words[0], state=words[1], error=words[2], file_bytes=words[3], load_us=words[4],
                    step=STEPS.get(words[25], words[25]))
    common = dict(tag=words[0], state=words[1], error=words[2], file_bytes=words[3], load_us=words[4],
                  load_rate_mb_s=words[3] / words[4] if words[4] else 0,
                  switch_rounds=words[5], switch_same_ticks=words[6], switch_different_ticks=words[7],
                  control_ticks=list(words[8:18]), control_bytes=words[18],
                  full_ticks=list(words[19:22]), full_bytes=words[22], fold_control=words[23], fold_full=words[24])
    if magic != SD_MAGIC:
        return common   # a bench boot's build without the SD counters
    if not idle_us:
        raise ValueError('The result lacks the SD wait observations.')
    before, after = stats(payload, 232), stats(payload, 232 + STATS.size)
    if after['wakes'] < before['wakes'] or after['elapsed_us'] < before['elapsed_us']:
        raise ValueError('The SD observations move backward.')
    wakes = after['wakes'] - before['wakes']
    flags, hz, tune = struct.unpack_from('<3Q', payload, len(payload) - 24)
    card = dict(hz=hz, timing=flags >> 4 & 15, signal_1v8=bool(flags & 256), outcome=flags >> 12 & 15,
                steps=flags >> 20 & 15, restarts=flags >> 40 & 255, sample_delay=tune & 255,
                window_start=tune >> 8 & 255, window_width=tune >> 16 & 255, group1_support=tune >> 24 & 255,
                sdr104_200_window={'start': tune >> 48 & 255, 'width': tune >> 56 & 127} if tune >> 63 else None)
    return dict(common, card=card, sd_before=before, sd_after=after, retired_idle_us=idle_us, retired_idle_wakes=wakes,
                retired_idle_wakes_per_second=wakes * 1e6 / idle_us)


def failures(decoded, reference=None):
    if decoded['tag'] == SD_TAG:
        return sd_failures(decoded, reference)
    errors = []
    if decoded['tag'] != TAG_DONE or decoded['state'] != 2 or decoded['error'] or not decoded['file_bytes']:
        return ['/input/read-test did not read (step %s, status %s).' % (decoded.get('step'), decoded['error'])]
    if decoded['fold_full'] != FILE_FOLD or decoded['fold_control']:
        errors.append('The memory read back differs from the file (fold %#x, expected %#x).' % (decoded['fold_full'], FILE_FOLD))
    if 'sd_after' not in decoded:
        return errors
    if decoded['retired_idle_us'] < 1000000 or decoded['retired_idle_wakes']:
        errors.append('The SD owner wakes during its one-second idle observation.')
    after = decoded['sd_after']
    if after['irq_cores'] != 1 or not sum(after['irq_entries']):
        errors.append('The SD completion interrupt count or routing differs.')
    # The SD owner runs on one core of the service mask (A55 cores 0-5); INTID 193 stays routed to CPU0.
    owner = after['owner_cores']
    if (not owner or owner & (owner - 1) or owner & ~0x3F or after['caller_cores'] != owner or
            after['irq_stray'] or after['irq_recheck']):
        errors.append('SD owner placement, stray interrupts or completion deadlines differ.')
    if after['asleep_us'] > after['elapsed_us']:
        errors.append('The SD sleep duration exceeds the observation.')
    return errors
