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
    ['--image', '{elf:ret-latency}', '--kcfi-image', '{elf:ret-latency-kcfi}', '--kcfi-objects',
     '{build:ret-latency-kcfi}/os-image/sunstone-a733-os-latency/stack-kcfi-objects.txt'],
    ['--image', '{elf:ret-vdec}', '--kcfi-image', '{elf:ret-vdec-kcfi}', '--kcfi-objects',
     '{build:ret-vdec-kcfi}/os-image/sunstone-a733-os-vdec-check/stack-kcfi-objects.txt'],
    ['--image', '{elf:ret-h264-decode}', '--kcfi-image', '{elf:ret-h264-decode-kcfi}', '--kcfi-objects',
     '{build:ret-h264-decode-kcfi}/os-image/sunstone-a733-os-h264-decode/stack-kcfi-objects.txt'],
    ['--image', '{elf:ret-hevc-decode}', '--kcfi-image', '{elf:ret-hevc-decode-kcfi}', '--kcfi-objects',
     '{build:ret-hevc-decode-kcfi}/os-image/sunstone-a733-os-hevc-decode/stack-kcfi-objects.txt'],
    ['--image', '{elf:ret-venc}', '--kcfi-image', '{elf:ret-venc-kcfi}', '--kcfi-objects',
     '{build:ret-venc-kcfi}/os-image/sunstone-a733-os-venc-check/stack-kcfi-objects.txt'],
    ['--image', '{elf:ret-audio}', '--kcfi-image', '{elf:ret-audio-kcfi}', '--kcfi-objects',
     '{build:ret-audio-kcfi}/os-image/stack-kcfi-objects.txt'],
    ['--image', '{elf:os-usb-ledger}', '--kcfi-image', '{elf:os-usb-ledger-kcfi}', '--kcfi-objects',
     '{build:os-usb-ledger-kcfi}/os-image/sunstone-a733-os-hello/stack-kcfi-objects.txt'],
    ['--image', '{elf:os-deadline-owners}', '--kcfi-image', '{elf:os-deadline-owners-kcfi}', '--kcfi-objects',
     '{build:os-deadline-owners-kcfi}/os-image/sunstone-a733-os-storage-write-test/stack-kcfi-objects.txt'],
    ['--image', '{elf:ret-bluetooth-hid-check}', '--kcfi-image', '{elf:ret-bluetooth-hid-check-kcfi}', '--kcfi-objects',
     '{build:ret-bluetooth-hid-check-kcfi}/os-image/sunstone-a733-os-bluetooth-hid-check/stack-kcfi-objects.txt'],
    ['--image', '{elf:ret-bluetooth-classic-audio}', '--kcfi-image', '{elf:ret-bluetooth-classic-audio-kcfi}',
     '--kcfi-objects', '{build:ret-bluetooth-classic-audio-kcfi}/os-image/sunstone-a733-os-bluetooth-classic-audio-check/stack-kcfi-objects.txt'],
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
