"""Decode HFP capture and retirement without a peer identity or samples."""

import struct

RESULT = struct.Struct('<11I4xQ')
FIELDS = ('status', 'failure_detail', 'encrypted', 'bonded', 'connected', 'disconnected',
          'packets', 'loss_packets', 'samples', 'mean_absolute', 'tone_per_mille', 'elapsed_us')


def decode(payload):
    return dict(zip(FIELDS, RESULT.unpack(payload)))


def failures(result):
    if result['status']:
        return [f"HFP fixture status {result['status']} with detail {result['failure_detail']}."]
    expected = dict(encrypted=1, bonded=1, connected=1, disconnected=1, samples=512)
    failures = [f'{field} was {result[field]}, expected {value}.'
                for field, value in expected.items() if result[field] != value]
    if not result['packets'] or result['mean_absolute'] < 16 or result['tone_per_mille'] < 700:
        failures.append('Captured PCM does not match the peer tone.')
    return failures
