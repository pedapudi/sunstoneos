#!/usr/bin/env python3
"""Host-side reading of the SunstoneOS application ABI: the numbers the SDK and OS headers define, the memory areas where
large data may be placed, and what an image's linked symbols say it uses.

The numbers stay written once, in the headers; this module reads them. It holds no per-application data: an application is
code (include/sunstone_app.h), and its inputs are files of its volume (docs/application-guide.md).
"""
import importlib.util
from pathlib import Path
import re

SOURCE = Path(__file__).resolve().parents[1]
# The layout record of this tree, whatever another tool of the process imported under the same name: the board runner
# runs the tools of its own tree and loads a host tree's tools beside them.
_spec = importlib.util.spec_from_file_location('memory_layout_of_' + Path(__file__).resolve().parent.name,
                                               Path(__file__).resolve().parent / 'memory_layout.py')
memory_layout = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(memory_layout)


def os_service_rows(name):
    """The rows of one list of apps/os/os-services.h (OS_SERVICE_ROWS, ...): each X(...) as its arguments."""
    text = (SOURCE / 'apps/os/os-services.h').read_text()
    body = re.search(r'#define %s\(X\)((?:[^\n]*\\\n)*[^\n]*)' % name, text).group(1)
    return [[a.strip() for a in row.split(',')] for row in re.findall(r'\bX\(([^()]*(?:\([^()]*\)[^()]*)*)\)', body)]


# Where large data may be placed in memory, first fit: the application window, the slot 1 area and the upper memory
# (tools/memory_layout.py). The last 2 MiB block of the map is the DRAM decode probe's (include/a733_device_memory_layout.h).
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


# The SDK entry points through which an application reaches the NPU (include/sunstone_app.h, include/sunstone_npu_queue.h):
# ss_npu_queue_open calls ss_npu_queue_open_linked. The image links one of them exactly when its application uses the NPU,
# because the linker drops every unreferenced function; the runner then requires the NPU on before launch
# (tools/board_images.py validate_npu_on).
NPU_ENTRY_POINTS = ('ss_npu_run', 'ss_npu_register_graph', 'ss_npu_queue_open_linked')


def uses_npu(symbols):
    """Whether an image whose defined symbols are symbols (names) uses the NPU."""
    return any(name in symbols for name in NPU_ENTRY_POINTS)
