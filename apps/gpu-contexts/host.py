"""Validate the raw GPU context check's result."""
import struct


def competition(times, span, priorities):
    # A kick can fall anywhere in the submission window. Its completion
    # therefore falls between duration and duration + span from the start.
    if not 0 < span < min(times):
        raise ValueError(f'GPU overlap unproven for {priorities}: submit {span} us, durations {times} us.')
    ranked = sorted(zip(times, priorities))
    separated = all(b[0] - a[0] > span for a, b in zip(ranked, ranked[1:]))
    order = [priority for _, priority in ranked] if separated else None
    return {'submitted': priorities, 'submit_us': span, 'completion_order': order}


def decode(payload):
    layouts = {1: (56, 3), 2: (72, 5), 3: (72, 5), 4: (128, 11)}
    if len(payload) not in (56, 72, 128):
        raise ValueError('The raw GPU context result size differs.')
    magic, version, jobs, primary, secondary, recreated, overlap, stale, *values = struct.unpack(
        f'<{len(payload) // 4}I', payload)
    if (magic, overlap, stale) != (0x31584347, 1, 3) or layouts.get(version) != (len(payload), jobs):
        raise ValueError('Raw GPU context result or refusal codes differ.')
    if not 0 < primary < secondary < recreated:
        raise ValueError('Expected three independent context generations.')
    sums, kick_to_done_us = values[:jobs], values[jobs:2 * jobs]
    expected_sums = [8905, 9295, 9425, 9880, 3242057038 if version == 3 else 10335]
    expected_sums.extend(65 * (136 + sequence) for sequence in range(24, 30))
    if sums != expected_sums[:jobs] or any(t >= 200000 for t in kick_to_done_us):
        raise ValueError('Raw GPU sums or job deadline differ.')
    result = {'jobs': jobs, 'total_gpu_jobs': jobs, 'verified_words': jobs * 65,
              'first_output_before_last_fence': version == 3,
              'generations': [primary, secondary, recreated], 'overlapping_job_busy': True,
              'stale_context_refused': True, 'sums': sums, 'kick_to_done_us': kick_to_done_us}
    if version == 4:
        result['competition'] = [
            competition(kick_to_done_us[5:8], values[-2], ['normal', 'low', 'high']),
            competition(kick_to_done_us[8:11], values[-1], ['normal', 'high', 'low']),
        ]
    return result
