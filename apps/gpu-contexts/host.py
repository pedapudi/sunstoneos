"""Validate the raw GPU context check's result."""
import struct


def decode(payload):
    if len(payload) != 56:
        raise ValueError('The raw GPU context result must contain 56 bytes.')
    magic, version, jobs, primary, secondary, recreated, overlap, stale, *values = struct.unpack('<14I', payload)
    sums, kick_to_done_us = values[:3], values[3:]
    if (magic, version, jobs, overlap, stale) != (0x31584347, 1, 3, 1, 3):
        raise ValueError('Raw GPU context result or refusal codes differ.')
    if not 0 < primary < secondary < recreated:
        raise ValueError('Expected three independent context generations.')
    if sums != [8905, 9295, 9425] or any(t >= 200000 for t in kick_to_done_us):
        raise ValueError('Raw GPU sums or job deadline differ.')
    return {'jobs': jobs, 'generations': [primary, secondary, recreated], 'overlapping_job_busy': True,
            'stale_context_refused': True, 'sums': sums, 'kick_to_done_us': kick_to_done_us}
