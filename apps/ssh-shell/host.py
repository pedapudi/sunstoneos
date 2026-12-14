#!/usr/bin/env python3
"""Host side of ssh-shell: the 44-byte result that ss_finish returns (apps/ssh-shell/main.c).

A test run supplies its authorized_keys as /input/authorized_keys (tools/board.py run --input authorized_keys=FILE);
without it the service reads its identity and login keys from the volume's /sunstone/ssh. The application finishes when
the OS stops (reboot, reboot usb or halt)."""
import struct

RESULT = struct.Struct('<8IiiI')
RELAY = ('runs', 'ended', 'interrupted', 'gone')


def decode(payload):
    """{'stage', 'failed', 'done', 'serving'}, the relay's run counts, ss_ssh_serve's answer, the storage service's mount
    (2 writable, 1 read-only, negative step and status without a volume, 0 in an image without it) and ss_ssh_stop's
    answer from the result payload; ValueError if malformed."""
    if len(payload) != RESULT.size:
        raise ValueError(f'ssh-shell result is {len(payload)} bytes, not {RESULT.size}.')
    stage, failed, done, serving, *rest = RESULT.unpack(payload)
    relay, (answer, storage, stopped) = rest[:4], rest[4:]
    if failed > 1 or done != 1 or serving > 1 or sum(relay[1:]) > relay[0] or serving != (answer == 1) or \
            storage > 2 or stopped != 1:
        raise ValueError('ssh-shell result has an invalid field.')
    def step(code):
        return {'step': (-code) >> 8, 'status': -((-code) & 0xff)} if code < 0 else None
    return {'stage': stage, 'failed': bool(failed), 'done': bool(done), 'serving': bool(serving),
            'relay': dict(zip(RELAY, relay)), 'answer': answer, 'files_failure': step(answer),
            'storage': storage, 'storage_failure': step(storage), 'stopped': bool(stopped)}


def expected(values):
    return {'done': True, 'failed': False, 'serving': True, 'stopped': True}
