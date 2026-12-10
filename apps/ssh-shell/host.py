#!/usr/bin/env python3
"""Host side of ssh-shell: the 32-byte result that ss_finish returns (apps/ssh-shell/main.c).

The session's one input is the authorized_keys text that the SSH service reads. The radio's full record is read after
the return from the descriptor at the image symbol os_radio_result_descriptor (tools/radio_result_channel.py)."""
import struct

RESULT = struct.Struct('<8I')
RELAY = ('runs', 'ended', 'interrupted', 'gone')


def decode(payload):
    """{'stage', 'failed', 'done', 'serving'} and the relay's run counts from the result payload; ValueError if
    malformed."""
    if len(payload) != RESULT.size:
        raise ValueError(f'ssh-shell result is {len(payload)} bytes, not {RESULT.size}.')
    stage, failed, done, serving, *relay = RESULT.unpack(payload)
    if failed > 1 or done != 1 or serving > 1 or sum(relay[1:]) > relay[0]:
        raise ValueError('ssh-shell result has an invalid field.')
    return {'stage': stage, 'failed': bool(failed), 'done': bool(done), 'serving': bool(serving),
            'relay': dict(zip(RELAY, relay))}


def expected(values):
    return {'done': True, 'failed': False, 'serving': True}
