"""Decode a single internal I2S0 playback and capture."""
import struct


def decode(payload):
    fields = ('ticks', 'copy_ticks', 'queued', 'done', 'leading', 'channels', 'mismatches', 'first_mismatch', 'silent', 'stream_periods', 'first', 'last',
              'queue_txcnt', 'queue_ista', 'queue_fsta', 'drain_txcnt', 'drain_ista', 'drain_fsta')
    record = dict(zip(fields, struct.unpack('<IIhhBBHHBBhh6I', payload)))
    for phase in ('queue', 'drain'):
        free = (record[phase + '_fsta'] >> 16) & 255
        record[phase + '_buffered_words'] = 128 - free
    return record


def failures(record):
    if record['queued'] != 1 or record['done'] != 1:
        return ['Playback and loopback capture did not complete.']
    errors = []
    if record['stream_periods']:
        channels = record['channels']
        if channels not in (1, 2):
            return ['Invalid stream channel count.']
        last, silent, frames = (4096, 0, 4104) if channels == 1 else (-4082, 14, 2048)
        if (record['stream_periods'] != 4 or record['mismatches'] or
                (record['first'], record['last'], record['silent']) != (1, last, silent)):
            errors.append('The stream differs from the four ordered periods and expected silence.')
        if not frames - (128 // channels + 1) <= record['queue_txcnt'] <= frames or record['queue_ista'] & 0x60:
            errors.append('Playback did not reach the final queue end cleanly.')
        if record['drain_txcnt'] < frames or record['drain_buffered_words'] or record['drain_ista'] & 0x20:
            errors.append('Playback did not drain the final period and silent burst.')
        return errors
    if record['channels'] == 2:
        # At least 199 frames at queue end, allowing one already in flight.
        if not 0 < record['copy_ticks'] < 198 * (24000000 // 16000):
            errors.append('The copy did not establish overlap with the stereo transfer.')
    endpoints = {1: (23093, -23736), 2: (1, -2048 - 29 * 256)}
    if record['mismatches'] or (record['first'], record['last']) != endpoints.get(record['channels']):
        errors.append('The received period differs from the transmitted samples.')
    if (not record['silent'] or record['leading'] + record['silent'] != (14 if record['channels'] == 2 else 8) or
            (record['channels'] == 2 and record['leading'])):
        errors.append('The capture did not end with the expected silence.')
    return errors
