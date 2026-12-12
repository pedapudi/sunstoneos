#!/usr/bin/env python3
"""Check real serial-service lifecycle with modeled RTOS, providers and MMIO."""
import argparse
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    compiler = shutil.which('clang-21') or shutil.which('clang')
    logs = []
    for name, extra in (('lifecycle', []), ('invalid-ring', ['-DSERIAL_SERVICE_RX_BYTES=3'])):
        exe = args.output / name
        subprocess.run([compiler, '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-g',
                        '-ffunction-sections', '-Wl,--gc-sections', '-Iinclude', '-Ichecks/usb-diagnostic-protocol/include', *extra,
                        'checks/serial-service.c', 'drivers/uart/a733_uart.c', 'drivers/uart/a733_uart_stream.c',
                        'drivers/uart/a733_uart_bus.c', 'drivers/board/orangepi_zero3w.c', '-o', str(exe)],
                       cwd=ROOT, check=True)
        done = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
        logs.append(done.stdout)
    (args.output / 'check.log').write_text(''.join(logs))
    print(''.join(logs), end='')


if __name__ == '__main__':
    main()
