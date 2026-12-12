#!/usr/bin/env python3
"""Check Wi-Fi shell aliases and the on-board WPA2 credential format."""

import argparse
from pathlib import Path
import subprocess

import host_rtos

ROOT = host_rtos.ROOT
CHECK_INPUTS = ['checks/wifi-shell-format.c', 'apps/os/wifi-card-format.c', 'apps/os/wifi-card.h',
                'include/sunstone_wifi_credential.h', 'cmake/radio-security.cmake', 'sources.lock.json']
GATE_RUNS = [['--output', '{output}']]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    out = parser.parse_args().output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    wpa = host_rtos.CACHE / 'sources/radio/stacks/wpa_supplicant-2.12/src'
    executable = out / 'wifi-format'
    subprocess.run(['cc', '-O2', '-DCONFIG_CRYPTO_INTERNAL', '-I', ROOT / 'apps/os',
                    '-I', ROOT / 'include', '-I', wpa / 'utils', '-I', wpa,
                    ROOT / 'checks/wifi-shell-format.c', ROOT / 'apps/os/wifi-card-format.c',
                    *(wpa / 'crypto' / name for name in ('sha1.c', 'sha1-internal.c', 'sha1-pbkdf2.c')),
                    '-o', executable], check=True)
    subprocess.run([executable], check=True)
    print('Wi-Fi alias validation, credential record and WPA2 derivation passed.')


if __name__ == '__main__':
    main()
