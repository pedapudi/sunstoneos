#!/usr/bin/env python3
"""Host-side reading of the SunstoneOS application ABI: the numbers the SDK and OS headers define, the areas where the host
places a run's inputs and outputs, the large-region record, and what an image's linked symbols say it uses.

The numbers stay written once, in the headers; this module reads them. It holds no per-application data: an application is
code (include/sunstone_app.h), and the session states its run (tools/session.py).
"""
import importlib.util
from pathlib import Path
import re
import struct

SOURCE = Path(__file__).resolve().parents[1]
# The layout record of this tree, whatever another tool of the process imported under the same name: the board runner
# runs the tools of its own tree and loads a host tree's tools beside them.
_spec = importlib.util.spec_from_file_location('memory_layout_of_' + Path(__file__).resolve().parent.name,
                                               Path(__file__).resolve().parent / 'memory_layout.py')
memory_layout = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(memory_layout)


def abi_enum(header, prefix):
    """The constants PREFIX_NAME = value of an enum in an SDK header, as {NAME: value}. A value is a number or 1u << n."""
    values = {}
    for name, value in re.findall(r'\b%s([A-Z0-9_]+)\s*=\s*([^,/}\n]+)' % prefix, (SOURCE / header).read_text()):
        shift = re.fullmatch(r'\(?\s*1u?\s*<<\s*(\d+)\s*\)?', value.strip())
        number = re.fullmatch(r'(0x[0-9a-fA-F]+|\d+)u?', value.strip())
        if shift:
            values[name] = 1 << int(shift.group(1))
        elif number:
            values[name] = int(number.group(1), 0)
    return values


def os_service_rows(name):
    """The rows of one list of apps/os/os-services.h (OS_GRANT_ROWS, OS_RECORD_ROWS, ...): each X(...) as its arguments."""
    text = (SOURCE / 'apps/os/os-services.h').read_text()
    body = re.search(r'#define %s\(X\)((?:[^\n]*\\\n)*[^\n]*)' % name, text).group(1)
    return [[a.strip() for a in row.split(',')] for row in re.findall(r'\bX\(([^()]*(?:\([^()]*\)[^()]*)*)\)', body)]


def c_constant(name, headers=('apps/os/os.h', 'apps/os/npu-session.h', 'include/a733_cpu_clock.h')):
    """The value of a #define of a number in the OS headers, or a number written as such."""
    literal = re.fullmatch(r'(0x[0-9a-fA-F]+|\d+)u?', name)
    if literal:
        return int(literal.group(1), 0)
    for header in headers:
        found = re.search(r'^#define %s\s+(?:UINT64_C\()?(0x[0-9a-fA-F]+|\d+)u?\)?\s*$' % re.escape(name),
                          (SOURCE / header).read_text(), re.M)
        if found:
            return int(found.group(1), 0)
    raise SystemExit('%s: no numeric #define in %s' % (name, ', '.join(headers)))


# The device bits of include/sunstone_app.h (SS_DEVICE_USB_STORAGE is 'usb-storage').
DEVICES = {name.lower().replace('_', '-'): value for name, value in abi_enum('include/sunstone_app.h', 'SS_DEVICE_').items()
           if name != 'ALL'}

# Where the host places a run's inputs and outputs (apps/os/session.c run_placed): the application window, the slot 1 area
# and the upper memory. The last 2 MiB block of the map is the DRAM decode probe's (include/a733_device_memory_layout.h).
WINDOW = tuple(memory_layout.record()['window'])
SLOT1 = tuple(memory_layout.record()['slot1_area'])
UPPER = tuple(memory_layout.record()['upper_area'])
UPPER = (UPPER[0], UPPER[1] - 0x200000)
AREAS = (WINDOW, SLOT1, UPPER)
PAGE = 0x1000
BLOCK = 0x200000


def span(address, size):
    """The memory a span of size bytes at address takes: whole pages in the window, whole 2 MiB blocks above it."""
    alignment = BLOCK if address >= SLOT1[0] else PAGE
    return address, address + -(-max(1, size) // alignment) * alignment


def place(sizes, taken=()):
    """Addresses for spans of the given sizes: each at the lowest free 2 MiB boundary of the window, then of the slot 1 area
    and of the upper memory, clear of the spans in taken ((address, size) pairs) and of each other."""
    used = [span(a, n) for a, n in taken]
    out = []
    for size in sizes:
        address = WINDOW[0]
        while True:
            low, high = span(address, size)
            if high > WINDOW[1] and low < SLOT1[0]:
                address = SLOT1[0]
                continue
            if high > SLOT1[1] and low < UPPER[0]:
                address = UPPER[0]
                continue
            if high > UPPER[1]:
                raise ValueError('the run needs memory up to %#x and %d MiB is installed above %#x' % (
                    high, (UPPER[1] - UPPER[0]) >> 20, UPPER[0]))
            clash = [b for a, b in used if not (high <= a or b <= low)]
            if not clash:
                break
            address = -(-max(clash) // BLOCK) * BLOCK
        used.append(span(address, size))
        out.append(address)
    return out


# The large-region record (include/sunstone_large.h): index, flags, bytes, source_bytes, first_sector, sha256, path.
LARGE = struct.Struct('<IIQQQ32s256s')
assert LARGE.size == 320
LARGE_WRITE, LARGE_EXTENT, LARGE_UNFILLED = 1, 2, 4
LARGE_PATH = re.compile(r'/[A-Za-z0-9._-]+(/[A-Za-z0-9._-]+)*')


def large_records(items):
    """The SS_EXTENT_LARGE payload for a list of regions, each {'bytes', 'access': ['read'] or ['read', 'write'],
    'source_bytes', 'file' or 'first_sector', 'sha256'}; a region without a source is memory that is ready at once."""
    if not isinstance(items, list):
        raise ValueError('large regions: a list')
    out = bytearray()
    for i, r in enumerate(items):
        where = 'large region %d' % i
        unknown = set(r) - {'name', 'bytes', 'source_bytes', 'access', 'file', 'first_sector', 'sha256'}
        if unknown:
            raise ValueError('%s: unknown keys %s' % (where, sorted(unknown)))
        size = int(r['bytes'])
        if size <= 0 or size % BLOCK:
            raise ValueError(where + ': bytes is a positive multiple of 2 MiB')
        access = r.get('access', ['read'])
        if access not in (['read'], ['read', 'write']):
            raise ValueError(where + ': access is [read] or [read, write]')
        flags = LARGE_WRITE if 'write' in access else 0
        source, sector, digest, path = 0, 0, '0' * 64, ''
        if not ({'source_bytes', 'file', 'first_sector', 'sha256'} & set(r)):
            flags |= LARGE_UNFILLED
        else:
            source = int(r['source_bytes'])
            if not 0 < source <= size:
                raise ValueError(where + ': source_bytes is 1 to bytes')
            digest = r.get('sha256', '0' * 64)
            if re.fullmatch(r'[0-9a-f]{64}', digest) is None:
                raise ValueError(where + ': sha256 is 64 lowercase hex digits')
            if ('file' in r) == ('first_sector' in r):
                raise ValueError(where + ': name a file or a first_sector, not both')
            if 'file' in r:
                path = r['file']
                if len(path) > 255 or LARGE_PATH.fullmatch(path) is None:
                    raise ValueError(where + ': file is an absolute path of at most 255 characters [A-Za-z0-9._/-]')
            else:
                flags |= LARGE_EXTENT
                sector = int(r['first_sector'])
        out += LARGE.pack(i, flags, size, source, sector, bytes.fromhex(digest), path.encode())
    return bytes(out)


# The SDK entry points through which an application reaches the NPU (include/sunstone_app.h, include/sunstone_npu_queue.h):
# ss_npu_queue_open calls ss_npu_queue_open_linked. The image links one of them exactly when its application uses the NPU,
# because the linker drops every unreferenced function; the session must then state the NPU's bounds (tools/session.py --npu).
NPU_ENTRY_POINTS = ('ss_npu_run', 'ss_npu_register_graph', 'ss_npu_queue_open_linked')


def uses_npu(symbols):
    """Whether an image whose defined symbols are symbols (names) uses the NPU."""
    return any(name in symbols for name in NPU_ENTRY_POINTS)
