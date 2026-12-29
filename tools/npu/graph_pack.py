"""Write the paged resident graph index read by apps/os/npu-graph-index.c."""
import struct
import subprocess

PAGE = 4096


def sections_of(graph):
    count, = struct.unpack_from('<I', graph, 56)
    return {kind: graph[start:start + size] for kind, start, _, size, *_ in
            struct.iter_unpack('<11I', graph[60:60 + 44 * count])}


def pack(count, payloads):
    region = bytearray(16 + 16 * count)
    region.extend(bytes(-len(region) % PAGE))
    struct.pack_into('<4sIQ', region, 0, b'NMDL', 2, count)
    for slot, payload in zip(range(count), payloads, strict=True):
        if isinstance(payload, int):
            if not 0 <= payload < slot or not struct.unpack_from('<Q', region, 24 + 16 * payload)[0]:
                raise ValueError('a graph alias must reference a previous slot')
            struct.pack_into('<QQ', region, 16 + 16 * slot, payload, 0)
        else:
            if not payload:
                raise ValueError(f'empty graph at slot {slot}')
            struct.pack_into('<QQ', region, 16 + 16 * slot, len(region), len(payload))
            region.extend(payload)
            region.extend(bytes(-len(payload) % PAGE))
    return region


def inspect(compiler, path):
    report = subprocess.check_output([compiler, 'inspect', path], text=True)
    return {k: int(v) for k, v in (field.split('=') for field in report.split())}
