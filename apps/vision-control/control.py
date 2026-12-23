"""Decode the 1 kHz controller report and replay commands in release order."""
import struct

# The frozen decoder embeds the same replay function with the application.
if 'replay_pi' not in globals():
    import runpy
    from pathlib import Path
    replay_pi = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'accel-overlap' / 'host.py'))['replay_pi']

CONTROL_HEADER = struct.Struct('<12I')
CONTROL_BYTES = CONTROL_HEADER.size + 60000 * 4


def decode_control(raw):
    if len(raw) != CONTROL_BYTES:
        raise ValueError('wrong control report size')
    (core, opened, closed, sleep_failed, read_failures, samples, skipped, late,
     low, high, wake, store) = CONTROL_HEADER.unpack_from(raw)
    errors = []
    if core != 7:
        errors.append('control task outside CPU7')
    if opened != 1:
        errors.append('ADC did not open')
    elif closed != 1:
        errors.append('ADC did not close')
    if sleep_failed:
        errors.append('control sleep failed')
    if read_failures:
        errors.append('fresh ADC read failed')
    remaining = 60000 - samples - skipped - read_failures - sleep_failed
    if remaining < 0 or (remaining and not errors) or late > samples:
        errors.append('invalid control release counts')
    if bool(late) != (store >= 24000) or bool(skipped) != (wake >= 24000):
        errors.append('control deadline counts disagree with maximum times')
    pi = replay_pi(raw[CONTROL_HEADER.size:], samples, low, high if samples else -1, errors)
    return dict(core=core, samples=samples, skipped=skipped, late=late, unattempted=remaining,
                read_failures=read_failures, sleep_failed=sleep_failed, opened=opened, closed=closed,
                min_code=low if samples else None, max_code=high if samples else None,
                wake_max_us=wake / 24, store_max_us=store / 24, pi=pi, errors=errors, ok=not errors,
                deadlines_met=not (errors or late or skipped))
