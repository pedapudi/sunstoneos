#!/usr/bin/env python3
"""Run LE Secure Connections vectors and two-role Security Manager traces."""
import argparse
import json
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['include/bt_smp.h', 'drivers/bluetooth/bt_smp.c', 'drivers/bluetooth/bt_smp_crypto.c',
                'drivers/bluetooth/bt_smp_crypto.h', 'checks/bt-smp.c', 'sources.lock.json']
GATE_RUNS = [['--output', '{output}', '--source-cache', '{cache}/sources']]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--source-cache', type=Path, default=Path.home() / '.cache/sunstoneos/sources')
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    executable = args.output.resolve() / 'bt-smp'
    native = [ROOT / name for name in CHECK_INPUTS if name.endswith('.c')]
    pinned = json.loads((ROOT / 'sources.lock.json').read_text())['bluetooth-tinycrypt']
    tinycrypt = args.source_cache / pinned['directory']
    aes = [tinycrypt / name for name in pinned['files'] if name.endswith('.c')]
    subprocess.run(['cc', '-O2', '-std=c11',
                    '-Wall', '-Wextra', '-Werror', '-I', ROOT / 'include', '-I', ROOT / 'drivers/bluetooth',
                    '-isystem', tinycrypt / 'lib/include', *native, *aes, '-o', executable], check=True)
    subprocess.run([executable], check=True)


if __name__ == '__main__':
    main()
