#!/usr/bin/env python3
"""Host side of ssh-shell: the 48-byte result that ss_finish returns (apps/ssh-shell/main.c).

A shell-only session supplies authorized_keys. A file-service session supplies the card's write bounds followed by
an optional authorized_keys test input. With bounds alone, the service reads its identity and login keys from the card. The radio's full record is read after the return from the
descriptor at the image symbol os_radio_result_descriptor (tools/radio_result_channel.py)."""
import struct

RESULT = struct.Struct('<8Ii3I')
RELAY = ('runs', 'ended', 'interrupted', 'gone')


def decode(payload):
    """{'stage', 'failed', 'done', 'serving'}, the relay's run counts, ss_ssh_serve's answer and the card's steps
    (enabled, stopped, closed; 2 for enabled and closed in an image without the card's files) from the result payload;
    ValueError if malformed."""
    if len(payload) != RESULT.size:
        raise ValueError(f'ssh-shell result is {len(payload)} bytes, not {RESULT.size}.')
    stage, failed, done, serving, *rest = RESULT.unpack(payload)
    relay, (answer, enabled, stopped, closed) = rest[:4], rest[4:]
    if failed > 1 or done != 1 or serving > 1 or sum(relay[1:]) > relay[0] or serving != (answer == 1) or \
            enabled > 2 or stopped > 1 or closed > 2:
        raise ValueError('ssh-shell result has an invalid field.')
    files = None
    if answer < 0:
        files = {'step': (-answer) >> 8, 'status': -((-answer) & 0xff)}
    return {'stage': stage, 'failed': bool(failed), 'done': bool(done), 'serving': bool(serving),
            'relay': dict(zip(RELAY, relay)), 'answer': answer, 'files_failure': files,
            'card': {'enabled': enabled, 'stopped': stopped, 'closed': closed},
            'resources_released': stopped == 1 and closed == (2 if enabled == 2 else 1)}


def expected(values):
    return {'done': True, 'failed': False, 'serving': True, 'resources_released': True}
