"""Decode a single internal I2S0 playback and capture."""
import struct


def decode(payload):
    fields = ('ticks', 'queued', 'done', 'leading', 'mismatches', 'first_mismatch', 'silent', 'first', 'last',
              'queue_txcnt', 'queue_ista', 'queue_fsta', 'drain_txcnt', 'drain_ista', 'drain_fsta')
    return dict(zip(fields, struct.unpack('<QhhHHHHhh6I', payload)))


def failures(record):
    if record['queued'] != 1 or record['done'] != 1:
        return ['Playback and loopback capture did not complete.']
    errors = []
    if record['mismatches'] or record['first'] != 23093 or record['last'] != -32400:
        errors.append('The received period differs from the 2048 transmitted samples.')
    if not record['silent'] or record['leading'] + record['silent'] != 8:
        errors.append('The capture did not end with the expected silence.')
    return errors
