"""Validate the raw GPU context check's result."""
import struct


def decode(payload):
    if len(payload) not in (56, 72):
        raise ValueError('The raw GPU context result size differs.')
    magic, version, jobs, primary, secondary, recreated, overlap, stale, *values = struct.unpack(
        f'<{len(payload) // 4}I', payload)
    sizes = {1: 56, 2: 72, 3: 72}
    if (magic, sizes.get(version), jobs, overlap, stale) != (0x31584347, len(payload), 3 if version == 1 else 5, 1, 3):
        raise ValueError('Raw GPU context result or refusal codes differ.')
    if not 0 < primary < secondary < recreated:
        raise ValueError('Expected three independent context generations.')
    sums, kick_to_done_us = values[:jobs], values[jobs:]
    expected_sums = [8905, 9295, 9425, 9880, 3242057038 if version == 3 else 10335]
    if sums != expected_sums[:jobs] or any(t >= 200000 for t in kick_to_done_us):
        raise ValueError('Raw GPU sums or job deadline differ.')
    return {'jobs': jobs, 'total_gpu_jobs': jobs, 'verified_words': jobs * 65,
            'first_output_before_last_fence': version == 3,
            'generations': [primary, secondary, recreated], 'overlapping_job_busy': True,
            'stale_context_refused': True, 'sums': sums, 'kick_to_done_us': kick_to_done_us}
