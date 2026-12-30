"""Write the paged resident graph index read by apps/os/npu-graph-index.c."""
from io import BytesIO
import hashlib
import os
from pathlib import Path
import struct
import subprocess
import sys

PAGE = 4096


def native_compiler(override=None):
    """Honor a pinned executable, or incrementally build the source toolkit."""
    if override is not None:
        return override
    import fcntl
    cache = Path(os.environ.get('SUNSTONE_CACHE', '~/.cache/sunstoneos')).expanduser()
    # Make compares timestamps. An older checkout must never silently use
    # newer objects from another source tree. Reuse one slot per checkout.
    source = Path(__file__).resolve().parent
    key = hashlib.sha256(os.fsencode(source)).hexdigest()[:16]
    build = cache.resolve() / 'build' / f'npu-toolkit-{key}'
    build.mkdir(parents=True, exist_ok=True)
    with (build / '.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        # A single-graph importer writes its binary to stdout.
        subprocess.run(['make', '-s', '-C', source, f'BUILD={build}'], stdout=sys.stderr, check=True)
    return build / 'npucc'


def sections_of(graph):
    count, = struct.unpack_from('<I', graph, 56)
    return {kind: graph[start:start + size] for kind, start, _, size, *_ in
            struct.iter_unpack('<11I', graph[60:60 + 44 * count])}


def pack(count, payloads):
    buffer = BytesIO()
    write_pack(buffer, count, payloads)
    return buffer.getvalue()


def write_pack(stream, count, payloads):
    """Stream each graph once. Fill the page-aligned directory when sizes are known."""
    region = bytearray(16 + 16 * count)
    region.extend(bytes(-len(region) % PAGE))
    struct.pack_into('<4sIQ', region, 0, b'NMDL', 2, count)
    stream.seek(len(region))
    for slot, payload in zip(range(count), payloads, strict=True):
        if isinstance(payload, int):
            if not 0 <= payload < slot or not struct.unpack_from('<Q', region, 24 + 16 * payload)[0]:
                raise ValueError('a graph alias must reference a previous slot')
            struct.pack_into('<QQ', region, 16 + 16 * slot, payload, 0)
        else:
            if not payload:
                raise ValueError(f'empty graph at slot {slot}')
            struct.pack_into('<QQ', region, 16 + 16 * slot, stream.tell(), len(payload))
            stream.write(payload)
            stream.write(bytes(-len(payload) % PAGE))
    stream.seek(0)
    stream.write(region)


def inspect(compiler, path):
    report = subprocess.check_output([compiler, 'inspect', path], text=True)
    return {k: int(v) for k, v in (field.split('=') for field in report.split())}
