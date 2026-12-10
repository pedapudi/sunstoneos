#!/usr/bin/env python3
"""Run LE Secure Connections vectors and two-role Security Manager traces."""
import argparse
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
RADIO_SOURCE = Path.home() / '.cache/sunstoneos/sources/radio/stacks/wpa_supplicant-2.12/src'
CHECK_INPUTS = ['include/bt_smp.h', 'drivers/bluetooth/bt_smp.c', 'drivers/bluetooth/bt_smp_crypto.c',
                'drivers/bluetooth/bt_smp_crypto.h', 'checks/bt-smp.c']
GATE_RUNS = [['--output', '{output}']]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    executable = args.output.resolve() / 'bt-smp'
    native = [ROOT / name for name in CHECK_INPUTS if name.endswith('.c')]
    aes = [RADIO_SOURCE / 'crypto' / name for name in ('aes-omac1.c', 'aes-internal.c', 'aes-internal-enc.c')]
    subprocess.run(['cc', '-O2', '-std=c11', '-D_DEFAULT_SOURCE', '-DCONFIG_CRYPTO_INTERNAL',
                    '-Wall', '-Wextra', '-Werror', '-I', ROOT / 'include', '-I', ROOT / 'drivers/bluetooth',
                    '-isystem', RADIO_SOURCE / 'utils', '-isystem', RADIO_SOURCE, *native, *aes, '-o', executable], check=True)
    subprocess.run([executable], check=True)


if __name__ == '__main__':
    main()
