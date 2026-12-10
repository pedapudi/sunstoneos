#!/usr/bin/env python3
"""Exercise native boot and runtime log retention, concurrent readers and follow notifications."""
import argparse
from pathlib import Path
from host_rtos import build, run

CHECK_INPUTS = ['runtime/obs-log.c', 'apps/os/obs-log.c', 'include/sunstone_log.h', 'include/sunstone_log_owner.h',
                'apps/os/start.c', 'apps/os/image-tables.c', 'apps/os/radio_scan.c', 'checks/system-log.c']
GATE_RUNS = [['--output', '{output}']]

if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    binary = build(args.output, ['runtime/obs-log.c', 'apps/os/obs-log.c', 'checks/system-log.c'],
                   'system-log', defines=['SUNSTONE_A733_OS_SSH'], link=['-pthread'])
    result = run(binary)
    print(result.stdout, end='')
    if result.returncode:
        raise SystemExit(result.stderr or result.returncode)
