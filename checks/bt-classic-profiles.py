#!/usr/bin/env python3
"""Verify Classic HID channel order, report framing and the SDP serial endpoint."""
import argparse
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = [
    'checks/bt-classic-profiles.c',
    'drivers/bluetooth/bt_hid_host.c',
    'drivers/bluetooth/bt_classic_inquiry.c',
    'drivers/bluetooth/bt_spp.c',
    'include/bt_hid_host.h',
    'include/bt_classic_inquiry.h',
    'include/bt_spp.h',
]
GATE_RUNS = [['--output', '{output}']]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    options = parser.parse_args()
    options.output.mkdir(parents=True, exist_ok=False)
    image = options.output.resolve() / 'classic-profiles'
    sources = [ROOT / name for name in CHECK_INPUTS if name.endswith('.c')]
    subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-O1', '-g',
                    '-fsanitize=address,undefined', '-fno-pie', '-no-pie',
                    '-I', ROOT / 'include', *sources, '-o', image], check=True)
    subprocess.run([image], check=True)


if __name__ == '__main__':
    main()
