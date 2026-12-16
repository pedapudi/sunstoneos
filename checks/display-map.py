#!/usr/bin/env python3
"""Compile and run checks/display-map.c: the display's IOMMU mappings of the application's extents (apps/os/display-power.c)."""
import argparse
from pathlib import Path
import sys

sys.dont_write_bytecode = True
import host_rtos
ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]
CHECK_INPUTS = ['apps/os/display-power.c', 'apps/os/display-power.h', 'apps/os/iommu.h', 'apps/os/iommu-space.h']
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--output', type=Path, required=True)
args = parser.parse_args()
args.output.mkdir(parents=True, exist_ok=True)
exe = host_rtos.build(args.output / 'check', ['checks/display-map.c'], 'display-map', includes=[ROOT / d for d in ('apps/os', 'kernel/umem', 'kernel/scheduler', 'platform/a733', 'platform/a733-smp-cached', 'boot/a733')],
                      defines=['SUNSTONE_A733_OS=1'], flags=['-Wno-error', '-w', '-ffunction-sections', '-fdata-sections'],
                      link=['-Wl,--gc-sections'])
done = host_rtos.run(exe)
assert done.returncode == 0, done.stdout + done.stderr
print(done.stdout.strip())
