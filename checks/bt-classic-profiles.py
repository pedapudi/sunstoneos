#!/usr/bin/env python3
"""Verify Classic HID channel order, report framing, the SDP serial endpoint and
the resident HFP gateway's reconnection between connections."""
import argparse
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = [
    'checks/bt-classic-profiles.c',
    'checks/bt-classic-owner.c',
    'checks/bt-classic-reconnect.c',
    'checks/bt-hfp-service.c',
    'apps/os/bluetooth-classic-hfp.c',
    'apps/os/bluetooth-classic-hfp.h',
    'drivers/bluetooth/bt_hfp_ag.c',
    'include/bt_hfp_ag.h',
    'include/bt_sco.h',
    'apps/os/bluetooth-classic.c',
    'apps/os/bluetooth-classic.h',
    'apps/os/bluetooth-classic-audio.h',
    'drivers/bluetooth/security-source.py',
    'drivers/bluetooth/security-source.json',
    'include/sunstone_classic.h',
    'drivers/bluetooth/bt_hid_host.c',
    'drivers/bluetooth/bt_classic_inquiry.c',
    'drivers/bluetooth/bt_spp.c',
    'include/bt_hid_host.h',
    'include/bt_classic_inquiry.h',
    'include/bt_spp.h',
]
GATE_RUNS = [['--output', '{output}', '--security', '{cache}/sources/bluetooth-security-zephyr-v4.2.1']]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--security', type=Path,
                        default=Path.home()/'.cache/sunstoneos/sources/bluetooth-security-zephyr-v4.2.1')
    options = parser.parse_args()
    options.output.mkdir(parents=True, exist_ok=False)
    image = options.output.resolve() / 'classic-profiles'
    sources = [ROOT / name for name in CHECK_INPUTS
               if name == 'checks/bt-classic-profiles.c' or name in (
                   'drivers/bluetooth/bt_hid_host.c', 'drivers/bluetooth/bt_classic_inquiry.c',
                   'drivers/bluetooth/bt_spp.c')]
    subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-O1', '-g',
                    '-fsanitize=address,undefined', '-fno-pie', '-no-pie',
                    '-I', ROOT / 'include', *sources, '-o', image], check=True)
    subprocess.run([image], check=True)
    security = options.output.resolve() / 'security'
    subprocess.run([sys.executable, ROOT / 'drivers/bluetooth/security-source.py',
                    '--source', options.security, '--output', security], check=True)
    owner = options.output.resolve() / 'classic-owner'
    subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-O1', '-g',
                    '-fsanitize=address,undefined', '-fno-pie', '-no-pie',
                    '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
                    '-I', ROOT / 'checks/npu-startup-host', '-I', ROOT / 'include',
                    '-I', security, ROOT / 'checks/bt-classic-owner.c',
                    ROOT / 'drivers/bluetooth/bt_hid_host.c', '-o', owner], check=True)
    subprocess.run([owner], check=True)
    reconnect = options.output.resolve() / 'classic-reconnect'
    subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-O1', '-g',
                    '-fsanitize=address,undefined', '-fno-pie', '-no-pie',
                    '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
                    '-I', ROOT / 'checks/npu-startup-host', '-I', ROOT / 'include',
                    '-I', security, ROOT / 'checks/bt-classic-reconnect.c', '-o', reconnect], check=True)
    subprocess.run([reconnect], check=True)
    service = options.output.resolve() / 'hfp-service'
    subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-O1', '-g',
                    '-fsanitize=address,undefined', '-fno-pie', '-no-pie',
                    '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
                    '-I', ROOT / 'checks/npu-startup-host', '-I', ROOT / 'include',
                    '-Wno-misleading-indentation', '-Wno-array-parameter',
                    '-I', security, ROOT / 'checks/bt-hfp-service.c',
                    ROOT / 'drivers/bluetooth/bt_hfp_ag.c', '-o', service], check=True)
    subprocess.run([service], check=True)


if __name__ == '__main__':
    main()
