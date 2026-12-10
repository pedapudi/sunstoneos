"""Decode the Vulkan replay result and check the triangle's pixels against the
exact model of tools/gpu-vulkan.py (and its llvmpipe reference when present)."""
import importlib.util
from pathlib import Path
import struct

FRAMES = 100
HEADER = struct.Struct('<22I')
FRAME = struct.Struct('<6I')
FENCE = struct.Struct('<7I')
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
    image_start = HEADER.size + FRAME.size * FRAMES
    image_end = image_start + SIZE * SIZE * 4
    if len(payload) < HEADER.size:
        raise ValueError('Short Vulkan replay header.')
    (magic, version, result, detail, frame, geometry, fragment, width, height, row_pitch, partial_low, partial_high,
     package_bytes, frames, identical, release_result, release_us, release_busy, grow_requests,
     grown_pages, resets, reset_value) = HEADER.unpack_from(payload)
    if magic != 0x5052564b or version not in (5, 6):
        raise ValueError('Vulkan replay result identity differs.')
    if len(payload) != image_end + (FENCE.size if version == 6 else 0):
        raise ValueError('The Vulkan replay payload length differs from its version.')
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
        out.update(tool.compare_pixels(payload[image_start:image_end], tool.BUILD))
    if version == 6:
        control, test, released, pre_geom, pre_frag, resume, blocked = FENCE.unpack_from(payload, image_end)
        comparison = 'inconclusive'
        if (result == release_result == detail == resets == 0 and frames == identical == frame == 3 and
                (width, height) == (SIZE, SIZE) and row_pitch >= 4 * SIZE and
                (geometry, fragment) == (3, 6) and out['partial_renders'] == 0 and
                out.get('pixels_outside_model') == out.get('marked_words') == 0 and 0 < control <= 1000):
            if (released, pre_geom, pre_frag, resume, blocked) == (0, 0, 0, 0, 0) and 0 < test <= 1000:
                comparison = 'greater-or-equal'
            elif (50_000 <= released <= test <= 200_000 and blocked == 1 and (pre_geom, pre_frag) == (2, 4) and
                  0 < resume <= 1000 and abs(test - released - resume) <= 1):
                comparison = 'equal'
        out['fence'] = {'comparison': comparison, 'control_us': control, 'test_us': test,
                        'kick_to_release_us': released, 'geometry_before_release': pre_geom,
                        'fragment_before_release': pre_frag, 'release_to_done_us': resume,
                        'dependency_cursor_at_fence': bool(blocked)}
    return out


def failures(decoded):
    fence = decoded.get('fence')
    if fence and fence['comparison'] == 'inconclusive':
        return ['The control, wait, release, timelines or pixels did not establish the FENCE comparison.']
    return []
