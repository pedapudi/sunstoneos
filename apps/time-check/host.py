#!/usr/bin/env python3
"""Host side of time-check: the 784-byte result that ss_finish returns (apps/time-check/main.c).

The result is the radio station's status, CLOCK_REALTIME and CLOCK_MONOTONIC before the first synchronization and at the
first step the application saw (with time() and gettimeofday() just after), and the wall clock's status
(include/sunstone_time.h struct ss_time_status) at each of up to eight samples the time client took. It holds no
address."""
import struct

RADIO = struct.Struct('<4I')
HEAD = struct.Struct('<6q4I')
SAMPLE = struct.Struct('<3q6Q4I')
SAMPLES = 8
SOURCES = ('none', 'dhcp', 'declared')


def inputs():
    return []


def decode(payload):
    """The radio status, the clocks around the step and the samples; ValueError if malformed."""
    size = RADIO.size + HEAD.size + SAMPLES * SAMPLE.size
    if len(payload) != size:
        raise ValueError(f'time-check result is {len(payload)} bytes, not {size}.')
    stage, failed, done, reserved = RADIO.unpack_from(payload)
    (before_real, before_mono, step_real, step_mono, step_time, step_timeofday, taken, missed, waits,
     reserved2) = HEAD.unpack_from(payload, RADIO.size)
    if reserved or reserved2 or failed > 1 or taken > SAMPLES:
        raise ValueError('time-check result has an invalid field.')
    samples = []
    for i in range(taken):
        (last_offset, offset, frequency, last_delay, est_error, max_error, seen, count, steps, synchronized, source,
         stratum, reserved3) = SAMPLE.unpack_from(payload, RADIO.size + HEAD.size + i * SAMPLE.size)
        if reserved3 or source >= len(SOURCES):
            raise ValueError('time-check sample has an invalid field.')
        samples.append({'last_offset_ns': last_offset, 'last_delay_ns': last_delay, 'offset_ns': offset,
                        'frequency_ppb': frequency, 'est_error_ns': est_error, 'max_error_ns': max_error,
                        'seen_monotonic_ns': seen, 'samples': count, 'steps': steps,
                        'synchronized': bool(synchronized), 'source': SOURCES[source], 'stratum': stratum})
    return {'radio': {'stage': stage, 'failed': bool(failed), 'done': bool(done)},
            'before': {'realtime_ns': before_real, 'monotonic_ns': before_mono},
            'step': {'realtime_ns': step_real, 'monotonic_ns': step_mono, 'time_s': step_time,
                     'timeofday_us': step_timeofday},
            'taken': taken, 'missed': missed, 'waits': waits, 'samples': samples}


def expected(values):
    return {'taken': SAMPLES, 'missed': 0}
