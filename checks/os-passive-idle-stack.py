#!/usr/bin/env python3
"""Verify task sizes written into the native OS image."""

import argparse
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['apps/os/passive-idle-stack.S', 'cmake/sunstone-image.cmake', 'cmake/sunstone-os-core.cmake',
                'patches/freertos-partitioned-port-asm.patch', 'tools/os-passive-idle-stack.py',
                'tools/os-stack-scheduler-spec.py', 'tools/os-stack-ssh-spec.py', 'tools/os-stack-irq-spec.py',
                'tools/os-stack-gpu-spec.py', 'tools/os-stack-gpu-worker-spec.py', 'tools/os-stack-service-spec.py',
                'tools/os-stack-umem-spec.py', 'tools/os-stack-npu-spec.py', 'tools/os-stack-dma-spec.py',
                'tools/os-stack-iommu-spec.py', 'tools/os-stack-pmic-spec.py', 'tools/os-stack-typec-spec.py',
                'tools/os-stack-thermal-spec.py', 'tools/os-stack-usb0-spec.py', 'tools/os-stack-sd-spec.py',
                'tools/task-stack-depth.py',
                'sources.lock.json']
GATE_RUNS = [['--image', '{elf:sup}']]


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', type=Path, required=True)
    args = parser.parse_args()
    subprocess.run(
        [sys.executable, '-B', str(ROOT / 'tools/os-passive-idle-stack.py'), str(args.image), '--verify'],
        check=True,
    )
