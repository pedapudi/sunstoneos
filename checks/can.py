#!/usr/bin/env python3
"""Exercise frame codecs and the SPI controller with modeled peripherals."""
import argparse
from pathlib import Path
import subprocess
from harness import CLANG, SANITIZE, environment, save

CHECK_INPUTS = ['include/sunstone_can.h', 'include/sunstone_slcan.h', 'include/sunstone_mcp2515.h',
                'include/sunstone_app.h', 'include/sunstone_gpio.h', 'include/sunstone_spi.h',
                'drivers/can', 'drivers/usb/host/gs-wire.c', 'drivers/usb/host/gs-wire.h',
                'checks/can-mcp2515.c', 'checks/can-slcan.c', 'checks/can-gs-wire.c']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    out = parser.parse_args().output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    root = Path(__file__).resolve().parents[1]
    flags = [CLANG, '-std=c11', '-Wall', '-Wextra', '-Werror', '-O1', *SANITIZE,
             '-Iinclude', '-Idrivers/usb/host']
    for name in ('mcp2515', 'slcan', 'gs-wire'):
        source = 'drivers/usb/host' if name == 'gs-wire' else 'drivers/can'
        subprocess.run([*flags, f'checks/can-{name}.c', f'{source}/{name}.c', '-o', out/name],
                       cwd=root, check=True)
        subprocess.run([out/name], check=True, env=environment())
    save(out/'result.json', {'result': 'PASS', 'hardware_access': False})


if __name__ == '__main__':
    main()
