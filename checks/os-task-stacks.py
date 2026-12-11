#!/usr/bin/env python3
"""Verify native task sizes and compare linked callback types with KCFI builds."""

import argparse
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['apps/os/passive-idle-stack.S', 'cmake/sunstone-image.cmake', 'cmake/sunstone-os-core.cmake',
                'patches/freertos-partitioned-port-asm.patch', 'include/sunstone_stack_callbacks.h',
                'tools/gate_images.py', 'tools/task-stack-depth.py']
GATE_RUNS = [
    ['--image', '{elf:sup}'],
    ['--image', '{elf:ret-gpu}', '--kcfi-image', '{elf:ret-gpu-kcfi}', '--kcfi-objects',
     '{build:ret-gpu-kcfi}/os-image/sunstone-a733-os-gpu-lifecycle/stack-kcfi-objects.txt'],
    ['--image', '{elf:ret-ssh-shell}', '--kcfi-image', '{elf:ret-ssh-shell-kcfi}', '--kcfi-objects',
     '{build:ret-ssh-shell-kcfi}/os-image/sunstone-a733-os-ssh-shell/stack-kcfi-objects.txt'],
]


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', type=Path, required=True)
    parser.add_argument('--kcfi-image', type=Path)
    parser.add_argument('--kcfi-objects', type=Path)
    args = parser.parse_args()
    if bool(args.kcfi_image) != bool(args.kcfi_objects):
        parser.error('--kcfi-image and --kcfi-objects must be supplied together')
    command = [sys.executable, '-B', str(ROOT / 'tools/task-stack-depth.py'), str(args.image), '--native', '--verify']
    if args.kcfi_image:
        command.extend(('--require-complete', '--kcfi-image', str(args.kcfi_image),
                        '--kcfi-objects', str(args.kcfi_objects)))
    subprocess.run(command, check=True)
