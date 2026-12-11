"""Decode the returning OS I2S capture result."""
import struct

RESULT = struct.Struct('<2Q4I')


def decode(payload):
    if len(payload) != RESULT.size:
        raise ValueError('I2S capture result length differs.')
    open_ticks, capture_ticks, rate, frames, nonzero, wakes = RESULT.unpack(payload)
    if rate != 16000 or frames != 8192 or nonzero > frames or not wakes:
        raise ValueError('I2S capture result geometry differs.')
    if nonzero:
        raise ValueError(f'I2S biased input delivered {nonzero} nonzero samples.')
    return {'rate_hz': rate, 'capture_frames': frames, 'period_frames': 2048,
            'expected_wire_us': frames * 1000000 // rate, 'nonzero_samples': nonzero,
            'open_us': open_ticks / 24, 'capture_and_stop_us': capture_ticks / 24,
            'capture_wakes': wakes}
