"""Decode the Vulkan replay result and check the triangle's pixels against the
exact model of tools/gpu-vulkan.py (and its llvmpipe reference when present)."""
import importlib.util
from pathlib import Path
import struct

FRAMES = 3
HEADER = struct.Struct('<14I')
FRAME = struct.Struct('<7I')
SIZE = 64
RESULTS = ('OK', 'BUSY', 'PARKED', 'REFUSED', 'FAULT', 'TIMEOUT')


def _tool():
    path = Path(__file__).resolve().parents[2] / 'tools/gpu-vulkan.py'
    spec = importlib.util.spec_from_file_location('gpu_vulkan', path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def decode(payload):
    if len(payload) != HEADER.size + FRAME.size * FRAMES + SIZE * SIZE * 4:
        raise ValueError('The Vulkan replay result holds a 56-byte header, three frame records and a 64 x 64 RGBA image.')
    (magic, version, result, detail, geometry, fragment, width, height, row_pitch, partial_low, partial_high,
     package_bytes, frames, identical) = HEADER.unpack_from(payload)
    if magic != 0x5052564b or version != 4:
        raise ValueError('Vulkan replay result identity differs.')
    names = ('call_us', 'kick_to_done_us', 'kick_to_irq_us', 'irq_to_read_us', 'release_us', 'release_busy', 'interrupts')
    records = [dict(zip(names, FRAME.unpack_from(payload, HEADER.size + FRAME.size * i))) for i in range(FRAMES)]
    out = {'result': RESULTS[result] if result < len(RESULTS) else result, 'detail': detail,
           'geometry_timeline': geometry, 'fragment_timeline': fragment, 'frames': frames,
           'identical_frames': identical, 'frame': records[:max(frames, 1)],
           'partial_renders': partial_low | partial_high << 32,
           'package_bytes': package_bytes, 'width': width, 'height': height, 'row_pitch': row_pitch}
    if result == 0:
        tool = _tool()
        out.update(tool.compare_pixels(payload[HEADER.size + FRAME.size * FRAMES:], tool.BUILD))
    return out
