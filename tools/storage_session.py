#!/usr/bin/env python3
"""Worst-case storage-write test duration from measured flush and card startup.

The test's declared file size determines the number of measured 4 MiB flushes;
the owner's recovery ladder and the application's supervision window are added.
A session carries no run time: this is the longest run an application in the
tree bounds for itself, which the runner's default limit (tools/board.py
RUN_SECONDS) covers, and the interruption mode's run window (INT_RUN_US,
apps/storage-write-test/main.c) is derived the same way.
"""
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SD_HW = ROOT / 'apps/os/sd_hw.h'
# application name -> its source, which defines PROGRESS_WINDOW_US
APPLICATIONS = {'storage-write': ROOT / 'apps/storage-write-test/main.c'}


class StorageSessionError(ValueError):
    pass


def integer_macros(text, prefix, values=None):
    values = {} if values is None else values
    text = re.sub(r'/\*.*?\*/', '', text, flags=re.S).replace('\\\n', ' ')
    for name, expression in re.findall(r'^#define\s+(' + prefix + r'\w*)[ \t]+(.+)$', text, flags=re.M):
        python = re.sub(r'UINT64_C\((\d+)\)', r'\1', expression)
        python = re.sub(r'\b(\d+)u\b', r'\1', python).replace('/', '//')
        try:
            values[name] = int(eval(python, {'__builtins__': {}}, values))
        except (NameError, SyntaxError, TypeError):
            continue
    return values


def constants(text=None):
    """Evaluate the owner's budget and the hardware/protocol constants it uses."""
    values = {}
    for name, prefix in (('device_memory_pool.h', 'DEVICE_MEMORY_'),
                         ('sunxi_smhc.h', 'SUNXI_SMHC_'), ('sunxi_mmc.h', 'SUNXI_')):
        integer_macros((ROOT / 'include' / name).read_text(), prefix, values)
    integer_macros(text if text is not None else SD_HW.read_text(), 'OS_SD_', values)
    return values


def progress_window_us(application):
    """The application's supervision window, from its source."""
    window = re.search(r'#define PROGRESS_WINDOW_US UINT64_C\((\d+)\)', APPLICATIONS[application].read_text())
    if not window:
        raise StorageSessionError('%s defines no PROGRESS_WINDOW_US' % APPLICATIONS[application])
    return int(window.group(1))


def required_run_us(application):
    """Measured test work plus recovery allowance and the supervision window."""
    source = APPLICATIONS[application]
    file_bytes = integer_macros(source.read_text(), '(?:MIB|FILE_BYTES)').get('FILE_BYTES')
    if not file_bytes:
        raise StorageSessionError(f'{source} defines no file size')
    timing = constants()
    units = (file_bytes + timing['OS_SD_MEASURED_FLUSH_BYTES'] - 1) // timing['OS_SD_MEASURED_FLUSH_BYTES']
    work = units * timing['OS_SD_MEASURED_FLUSH_US'] + timing['OS_SD_MEASURED_IDENTIFY_US'] + timing['SUNXI_SD_INIT_US']
    ladder, window = timing['OS_SD_SESSION_LADDER_US'], progress_window_us(application)
    return work + ladder + window, {'own_work_us': work, 'ladder_us': ladder, 'progress_window_us': window}
