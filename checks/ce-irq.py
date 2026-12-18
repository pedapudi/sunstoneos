#!/usr/bin/env python3
"""Verify the CE device owner (apps/os/ce.c) and INTID 200 completion path on real FreeRTOS."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import host_rtos
from harness import environment

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = [
    'checks/ce-irq.py', 'checks/ce-irq.c',
    'apps/os/ce.c', 'apps/os/device-owner.h', 'apps/os/quiesce.c',
    'drivers/crypto/a733_ce.c', 'include/a733_ce.h', 'include/sunstone_ce.h',
    'drivers/clock/a733_clock_leases.c', 'include/a733_clock_leases.h',
    'runtime/deadline.c', 'include/sunstone_deadline.h',
]
GATE_RUNS = [['--output', '{output}']]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    units = [
        'checks/ce-irq.c',
        'drivers/crypto/a733_ce.c',
        'drivers/clock/a733_clock_leases.c',
        'apps/os/quiesce.c',
        'runtime/deadline.c',
    ]
    defines = [
        'SUNSTONE_A733_FAULT_PAGE=1', 'SUNSTONE_A733_OS=1',
        'SUNSTONE_BOARD_APPLICATION=1', 'SUNSTONE_BOARD_USB2_DUAL=1',
    ]
    includes = [
        ROOT / 'apps/os', ROOT / 'apps/os/config', ROOT / 'platform/a733-smp-cached',
        ROOT / 'drivers/usb', ROOT / 'network/include',
    ]
    exe = host_rtos.build(args.output / 'real', units, 'ce-irq', defines=defines, includes=includes)
    r = subprocess.run([str(exe)], text=True, capture_output=True, env=environment(), timeout=30)
    (args.output / 'real.log').write_text(r.stdout + r.stderr)
    assert r.returncode == 0, r.stdout + r.stderr

    record = {
        'passed': True,
        'physical_access': False,
        'source_sha256': {p: hashlib.sha256((ROOT / p).read_bytes()).hexdigest() for p in CHECK_INPUTS},
    }
    (args.output / 'result.json').write_text(json.dumps(record, indent=2) + '\n')
    print(r.stdout.strip())


if __name__ == '__main__':
    main()
