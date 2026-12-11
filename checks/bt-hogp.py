#!/usr/bin/env python3
"""Exercise the Bluetooth HID SDK with the native GATT request and response engine."""
import argparse
from pathlib import Path
import shutil
import subprocess

GATE_RUNS = [['--output', '{output}']]

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--output', type=Path, required=True)
args = parser.parse_args()
root = Path(__file__).resolve().parents[1]
output = args.output.resolve()
output.mkdir(parents=True, exist_ok=False)
cc = shutil.which('clang-21')
assert cc
flags = [cc, '-std=c11', '-Wall', '-Wextra', '-Werror', '-Iinclude']
client = 'drivers/bluetooth/sunstone_hogp.c'
model = output / 'bt-hogp-model'
subprocess.run([*flags, '-fsanitize=address,undefined', '-g', client, 'drivers/bluetooth/bt_gatt.c',
                'checks/bt-hogp.c', '-o', model], cwd=root, check=True)
subprocess.run([model], cwd=root, check=True)
subprocess.run([*flags, '--target=aarch64-none-elf', '-ffreestanding', '-fno-builtin', '-O2',
                '-c', client, '-o', output / 'sunstone_hogp.o'], cwd=root, check=True)
