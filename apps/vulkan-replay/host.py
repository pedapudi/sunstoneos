"""Decode the Vulkan replay result and check the triangle's pixels against the
exact model of tools/gpu-vulkan.py (and its llvmpipe reference when present)."""
import importlib.util
from pathlib import Path
import struct

HEADER = struct.Struct('<17I')
SIZE = 64
RESULTS = ('OK', 'BUSY', 'PARKED', 'REFUSED', 'FAULT', 'TIMEOUT')


def _tool():
    path = Path(__file__).resolve().parents[2] / 'tools/gpu-vulkan.py'
    spec = importlib.util.spec_from_file_location('gpu_vulkan', path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def decode(payload):
    if len(payload) != HEADER.size + SIZE * SIZE * 4:
        raise ValueError('The Vulkan replay result holds a 68-byte header and a 64 x 64 RGBA image.')
    (magic, version, result, detail, geometry, fragment, kick_to_done_us, width, height, row_pitch,
     partial_low, partial_high, elapsed_us, package_bytes, kick_to_irq_us, irq_to_read_us, interrupts) = HEADER.unpack_from(payload)
    if magic != 0x5052564b or version != 3:
        raise ValueError('Vulkan replay result identity differs.')
    out = {'result': RESULTS[result] if result < len(RESULTS) else result, 'detail': detail,
           'geometry_timeline': geometry, 'fragment_timeline': fragment, 'kick_to_done_us': kick_to_done_us, 'kick_to_irq_us': kick_to_irq_us,
           'irq_to_read_us': irq_to_read_us, 'interrupts': interrupts,
           'replay_us': elapsed_us, 'partial_renders': partial_low | partial_high << 32,
           'package_bytes': package_bytes, 'width': width, 'height': height, 'row_pitch': row_pitch}
    if result == 0:
        tool = _tool()
        out.update(tool.compare_pixels(payload[HEADER.size:], tool.BUILD))
    return out
