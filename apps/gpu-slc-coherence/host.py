"""Decode repeated GPU read and write checks with separate SLC policies."""
import struct

CASES = ('bypass', 'cached_input', 'cached_output', 'cached_both')
ELEMENTS = 256
JOBS_PER_CASE = 64
MASK = (1 << 32) - 1


def expected_word(sequence, index):
    return (0x9E3779B9 * sequence + 0x85EBCA6B + 8 * sequence + 4 * index) & MASK


def decode(payload):
    if len(payload) != 128:
        raise ValueError('GPU SLC coherence needs its complete result')
    magic, version, elements, per_case, *words = struct.unpack('<32I', payload)
    if (magic, version, elements, per_case) != (0x31434C53, 1, ELEMENTS, JOBS_PER_CASE):
        raise ValueError('GPU SLC coherence result identity differs')
    total_jobs = 0
    cases = {}
    for index, name in enumerate(CASES):
        jobs, wrong, first, actual, total_us, low, high = words[index * 7:(index + 1) * 7]
        if jobs != per_case or wrong > jobs * elements or not (
            0 < low <= high < 10000 and low * jobs <= total_us <= high * jobs
        ):
            raise ValueError(f'{name} did not complete every GPU job')
        mismatch = None
        if wrong:
            if first >= jobs * elements:
                raise ValueError(f'{name} has an invalid mismatch position')
            iteration, word = divmod(first, elements)
            sequence = 1 + index * jobs + iteration
            expected = expected_word(sequence, word)
            if actual == expected:
                raise ValueError(f'{name} records a mismatch with the correct value')
            mismatch = {'sequence': sequence, 'word': word, 'expected': expected, 'actual': actual,
                        'from_sequence': next((prior for prior in range(1, sequence)
                                               if expected_word(prior, word) == actual), None)}
        elif first != MASK or actual:
            raise ValueError(f'{name} records mismatch details without a mismatch')
        cases[name] = {
            'jobs': jobs, 'checked_words': jobs * elements, 'wrong_words': wrong,
            'first_mismatch': mismatch, 'kick_to_done_mean_us': round(total_us / jobs, 3),
            'kick_to_done_min_us': low, 'kick_to_done_max_us': high,
        }
        total_jobs += jobs
    if cases['bypass']['wrong_words']:
        raise ValueError('GPU SLC bypass control produced incorrect data')
    return {'total_gpu_jobs': total_jobs, 'cases': cases}
