#!/usr/bin/env python3
"""Validate the complete GPU lifecycle result copied by the returning runner."""
import struct


def decode_rates(payload, middle):
    names = ('owner_us', 'wall_us', 'mhz', 'mv', 'number', 'stopped', 'mode', 'read_ok')
    samples = [dict(zip(names, values)) for values in struct.iter_unpack('<IIHH4B', payload)]
    if len(samples) != 5:
        raise ValueError('Incomplete GPU clock observations.')
    high = (1008, 960)
    point = high if middle == 1 else (600, 800)
    for i, (sample, mode, expected) in enumerate(zip(samples, (0, middle, 0, 1, 0),
                                                       (high, point, point, high, high)), 1):
        if (sample['number'] != i or sample['mode'] != mode or sample['read_ok'] != 31 or
                sample['stopped'] != 16 or (sample['mhz'], sample['mv']) != expected or
                not 0 < sample['owner_us'] <= sample['wall_us'] < 5000000):
            raise ValueError('GPU clock command %d differs from the requested sequence.' % i)
    return samples


def decode(payload):
    if len(payload) not in (88, 168):
        raise ValueError('GPU lifecycle result size differs.')
    magic, mode, opens, closes, jobs, sequence, checksum, fault, detail, recoveries, peer_jobs, elements, *times = struct.unpack_from('<22I', payload)
    if magic != 0x314c5047 or elements != 65 or checksum != 8840:
        raise ValueError('GPU lifecycle format, elements or checksum differs.')
    rates = {}
    if len(payload) == 168:
        if mode not in (5, 6) or (opens, closes, jobs, sequence, fault, detail, recoveries, peer_jobs) != (1, 1, 10, 10, 0, 0, 0, 1):
            raise ValueError('GPU clock run needs ten owner jobs and one peer in a single open.')
        if not all(times):
            raise ValueError('Missing GPU completion timing.')
        rates = {'middle_mode': 'high' if mode == 5 else 'low', 'rate_commands': decode_rates(payload[88:], mode - 4),
                 'warmup_us': times[0], 'solo_kick_to_done_us': [times[1:4], times[4:7], times[7:10]]}
    elif mode == 1:
        if (opens, closes, jobs, sequence, fault, detail, recoveries, peer_jobs) != (10, 10, 10, 10, 0, 0, 0, 1):
            raise ValueError('GPU lifecycle cycle counts or peer completion differs.')
    elif mode in (2, 3, 4):
        if (opens, closes, jobs, sequence, fault, detail, recoveries, peer_jobs) != (2, 1, 1, 2, 4, 11, 1, 1):
            raise ValueError('GPU lifecycle fault, recovery or new-job result differs.')
    else:
        raise ValueError('GPU lifecycle mode differs.')
    count = jobs + (mode in (3, 4))
    if any(value >= 200000 for value in times[:count]) or any(times[count:]):
        raise ValueError('GPU lifecycle timing exceeds the job budget or unused timing is nonzero.')
    return {'mode': mode, 'opens': opens, 'closes': closes, 'jobs': jobs,
            'sequence': sequence, 'checksum': checksum, 'recoveries': recoveries,
            'peer_jobs': peer_jobs, 'elements': elements,
            **rates,
            **({'peer_update_after_seal': True} if mode == 4 else {}),
            **({'pending_peer_us': times[1]} if mode in (3, 4) else {})}
