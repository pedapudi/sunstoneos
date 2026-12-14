#!/usr/bin/env python3
"""Check Wi-Fi shell aliases, the on-board WPA2 credential format and `wifi save`.

`wifi save NAME` (checks/wifi-save-shell.c) runs the shell's own source over a fake run and card. For two fixture
networks, the runner's records (tools/wifi-credential.py board_record, with the password and without it) are saved to
the card. Each saved file must equal `wifi join`'s for the same SSID and passphrase or PSK, and card init's
(tools/sunstone_card.py: the record and a zero priority). The command prints nothing, and it refuses with one fixed
line and no file when the session holds no delivered record. No fixture byte appears in the harness's output."""

import argparse
import base64
import importlib
from pathlib import Path
import subprocess
import sys

import host_rtos

ROOT = host_rtos.ROOT
CHECK_INPUTS = ['checks/wifi-shell-format.c', 'apps/os/wifi-card-format.c', 'apps/os/wifi-card.h',
                'include/sunstone_wifi_credential.h', 'cmake/radio-security.cmake', 'sources.lock.json',
                'checks/wifi-save-shell.c', 'apps/os/ssh-wifi-settings.c', 'apps/os/wifi_credential.c',
                'apps/os/storage.h', 'tools/wifi-credential.py', 'tools/sunstone_card.py', 'checks/host_rtos.py']
# Fixture networks only: the IEEE 802.11i test vector's and one at the length limits (32-byte SSID, 63-byte passphrase).
NETWORKS = [('IEEE', 'password'), ('S' * 31 + 'z', 'p' * 62 + '~')]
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
                    ROOT / 'checks/wifi-shell-format.c', ROOT / 'apps/os/wifi-card-format.c', ROOT / 'apps/os/wifi_credential.c',
                    *(wpa / 'crypto' / name for name in ('sha1.c', 'sha1-internal.c', 'sha1-pbkdf2.c')),
                    '-o', executable], check=True)
    subprocess.run([executable], check=True)
    save_cases(out, wpa)
    print('Wi-Fi alias validation, credential record, WPA2 derivation and wifi save passed.')


def save_cases(out, wpa):
    sys.path.insert(0, str(ROOT / 'tools'))
    wifi = importlib.import_module('wifi-credential')
    # card init's network file is the runner's record and a zero priority (tools/sunstone_card.py configuration).
    assert "wifi.board_record(wifi.load(profile)) + struct.pack('<i', 0)" in (ROOT / 'tools/sunstone_card.py').read_text()
    arguments, secrets = [], []
    for index, (ssid, password) in enumerate(NETWORKS):
        key = wifi.pmk(password, ssid)
        records = out / ('runner-%d.bin' % index)
        records.write_bytes(wifi.board_record({'ssid': ssid, 'pmk': key, 'password': password}) +
                            wifi.board_record({'ssid': ssid, 'pmk': key}))
        arguments += [str(records), ssid, password, key.hex()]
        for value in (password.encode(), key, ssid.encode()):
            secrets += [value, value.hex().encode(), value.hex().upper().encode(), base64.b64encode(value)]
    harness = host_rtos.build(out, ['checks/wifi-save-shell.c', 'apps/os/wifi-card-format.c',
                                    *(wpa / 'crypto' / name for name in ('sha1.c', 'sha1-internal.c', 'sha1-pbkdf2.c'))],
                              'wifi-save', defines=['CONFIG_CRYPTO_INTERNAL'],
                              includes=[ROOT / 'apps/os', ROOT / 'network/ssh', ROOT / 'network', wpa / 'utils', wpa])
    run = subprocess.run([str(harness), *arguments], capture_output=True, timeout=120, env=host_rtos.environment())
    assert run.returncode == 0 and run.stdout.strip() == b'PASS', run.stdout[-200:]
    for value in secrets:
        assert value not in run.stdout + run.stderr


if __name__ == '__main__':
    main()
