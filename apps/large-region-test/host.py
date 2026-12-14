#!/usr/bin/env python3
"""Decode the large-region-test result (apps/large-region-test/main.c): the read of /input/read-test into acquired memory,
the bandwidth passes over that memory and, in a card boot, the SD owner's wait snapshots."""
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


def decode(payload):
    if len(payload) != 512:
        raise ValueError('The region result must contain 512 bytes.')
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


def failures(decoded):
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
