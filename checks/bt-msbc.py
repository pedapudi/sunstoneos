#!/usr/bin/env python3
"""Decode libsbc-encoded mSBC frames through the HFP wideband receive path (checks/bt-msbc.c)."""
import argparse
import json
from pathlib import Path
import hashlib
import subprocess

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['checks/bt-msbc.c', 'drivers/bluetooth/bt_msbc.c', 'include/bt_msbc.h', 'drivers/bluetooth/msbc-source.json']
GATE_RUNS = [['--sbc', '{cache}/sources/bluetooth-msbc', '--output', '{output}']]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sbc', type=Path, required=True, help='the pinned libsbc source directory')
    parser.add_argument('--output', type=Path, required=True)
    options = parser.parse_args()
    options.output.mkdir(parents=True, exist_ok=False)
    # The codec under test is the pinned one: every manifest file must match before it is compiled.
    for source in json.loads((ROOT / 'drivers/bluetooth/msbc-source.json').read_text())['sources']:
        digest = hashlib.sha256((options.sbc / source['path']).read_bytes()).hexdigest()
        if digest != source['sha256']:
            raise SystemExit('pinned libsbc input differs: ' + source['path'])
    binary = options.output.resolve() / 'bt-msbc'
    subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-O1', '-g', '-fsanitize=address,undefined',
                    '-DSBC_HIGH_PRECISION=1', '-I', ROOT / 'include', '-I', options.sbc,
                    ROOT / 'checks/bt-msbc.c', ROOT / 'drivers/bluetooth/bt_msbc.c',
                    options.sbc / 'sbc/sbc.c', options.sbc / 'sbc/sbc_primitives.c', '-lm', '-o', binary], check=True)
    # The codec state lives for the owner's lifetime by design (no destroy), so leak detection is off.
    subprocess.run([binary], check=True, env={'ASAN_OPTIONS': 'detect_leaks=0'})


if __name__ == '__main__':
    main()
