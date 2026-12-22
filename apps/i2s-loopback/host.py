"""Decode a single internal I2S0 playback and capture."""
import struct


def decode(payload):
    fields = ('ticks', 'queued', 'done', 'leading', 'channels', 'mismatches', 'first_mismatch', 'silent', 'first', 'last',
              'queue_txcnt', 'queue_ista', 'queue_fsta', 'drain_txcnt', 'drain_ista', 'drain_fsta')
    record = dict(zip(fields, struct.unpack('<QhhBBHHHhh6I', payload)))
    for phase in ('queue', 'drain'):
        free = (record[phase + '_fsta'] >> 16) & 255
        record[phase + '_buffered_words'] = 128 - free
    return record


def failures(record):
    if record['queued'] != 1 or record['done'] != 1:
        return ['Playback and loopback capture did not complete.']
    errors = []
    endpoints = {1: (23093, -32400), 2: (1, -2048 - 29 * 256)}
    if record['mismatches'] or (record['first'], record['last']) != endpoints.get(record['channels']):
        errors.append('The received period differs from the transmitted samples.')
    if (not record['silent'] or record['leading'] + record['silent'] != (14 if record['channels'] == 2 else 8) or
            (record['channels'] == 2 and record['leading'])):
        errors.append('The capture did not end with the expected silence.')
    return errors
