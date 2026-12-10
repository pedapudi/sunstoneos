"""Decode the Vulkan replay result and check the triangle's pixels against the
exact model of tools/gpu-vulkan.py (and its llvmpipe reference when present)."""
import importlib.util
from pathlib import Path
import struct

FRAMES = 100
HEADER = struct.Struct('<22I')
FRAME = struct.Struct('<6I')
SIZE = 64
RESULTS = ('OK', 'BUSY', 'PARKED', 'REFUSED', 'FAULT', 'TIMEOUT')


def _tool():
    path = Path(__file__).resolve().parents[2] / 'tools/gpu-vulkan.py'
    spec = importlib.util.spec_from_file_location('gpu_vulkan', path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def _distribution(values):
    values = sorted(values)
    if not values:
        return {}
    at = lambda q: values[min(len(values) - 1, int(q * len(values)))]
    return {'min': values[0], 'median': at(0.5), 'p90': at(0.9), 'p99': at(0.99), 'max': values[-1]}


def decode(payload):
    if len(payload) != HEADER.size + FRAME.size * FRAMES + SIZE * SIZE * 4:
        raise ValueError('The Vulkan replay result holds an 88-byte header, 100 frame records and a 64 x 64 RGBA image.')
    (magic, version, result, detail, frame, geometry, fragment, width, height, row_pitch, partial_low, partial_high,
     package_bytes, frames, identical, release_result, release_us, release_busy, grow_requests,
     grown_pages, resets, reset_value) = HEADER.unpack_from(payload)
    if magic != 0x5052564b or version != 5:
        raise ValueError('Vulkan replay result identity differs.')
    names = ('call_us', 'submit_us', 'kick_to_irq_us', 'irq_to_read_us', 'interrupts', 'resets')
    records = [dict(zip(names, FRAME.unpack_from(payload, HEADER.size + FRAME.size * i))) for i in range(FRAMES)]
    done = records[:frames]
    later = done[1:]
    out = {'result': RESULTS[result] if result < len(RESULTS) else result, 'detail': detail, 'frame': frame,
           'geometry_timeline': geometry, 'fragment_timeline': fragment, 'frames': frames,
           'identical_frames': identical, 'first_frame': done[0] if done else records[0],
           'release': {'result': RESULTS[release_result] if release_result < len(RESULTS) else release_result,
                       'us': release_us, 'busy': release_busy},
           'grow_requests': grow_requests, 'grown_pages': grown_pages,
           'resets': resets, 'reset_value': f'{reset_value:#010x}',
           'frames_with_resets': [i + 1 for i, r in enumerate(done) if r['resets']][:12],
           'partial_renders': partial_low | partial_high << 32,
           'package_bytes': package_bytes, 'width': width, 'height': height, 'row_pitch': row_pitch}
    for name in names:
        out[f'frames_2_on_{name}'] = _distribution([r[name] for r in later])
    out['frames_2_on_kick_to_done_us'] = _distribution([r['kick_to_irq_us'] + r['irq_to_read_us'] for r in later])
    if result == 0:
        tool = _tool()
        out.update(tool.compare_pixels(payload[HEADER.size + FRAME.size * FRAMES:], tool.BUILD))
    return out
