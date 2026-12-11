"""Decode the USB serial probe's timed SYNC result."""
import struct

SAMPLE = struct.Struct('<18Q2I')
SAMPLES = 32
REPLIES = 8
TICKS_PER_US = 24


def summary(ticks):
    ordered = sorted(ticks)
    count = len(ordered)

    def at(percent):
        return round(ordered[(count * percent + 99) // 100 - 1] / TICKS_PER_US, 3)

    return {'count': count, 'p50_us': at(50), 'p95_us': at(95), 'max_us': at(100)}


def decode(payload):
    if len(payload) != SAMPLES * SAMPLE.size:
        raise ValueError('USB serial timing result has the wrong size')

    writes, first_replies, final_replies, receive_gaps = [], [], [], []
    packets_total = 0
    previous = 0
    for row in SAMPLE.iter_unpack(payload):
        submitted, written, *tail = row
        packets, replies = tail[-2:]
        received = tail[:packets]
        if (not 1 <= packets <= 16 or replies != REPLIES or submitted < previous or
                written < submitted or received[0] < written or
                any(next_tick < tick for tick, next_tick in zip(received, received[1:])) or
                any(tail[packets:-2])):
            raise ValueError('Invalid USB serial completion timings')
        packets_total += packets
        previous = received[-1]
        writes.append(written - submitted)
        first_replies.append(received[0] - submitted)
        final_replies.append(received[-1] - submitted)
        receive_gaps.extend(next_tick - tick for tick, next_tick in zip(received, received[1:]))

    return {
        'sync_commands': SAMPLES,
        'sync_replies': SAMPLES * REPLIES,
        'receive_completions': packets_total,
        'submit_to_write_completion': summary(writes),
        'submit_to_first_receive_completion': summary(first_replies),
        'submit_to_last_receive_completion': summary(final_replies),
        'receive_completion_gap': summary(receive_gaps) if receive_gaps else None,
    }
