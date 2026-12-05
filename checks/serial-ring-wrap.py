#!/usr/bin/env python3
"""Check serial receive-ring counter wrap and manifest capacity admission."""
import argparse
import importlib.util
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
    spec = importlib.util.spec_from_file_location('manifest', ROOT / 'tools/sunstone-manifest.py')
    manifest = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(manifest)
    for size in (1, 2, 1024, 1 << 24):
        assert manifest.load_serial('wrap', [{'port': 'uart2', 'loopback': True,
                                             'max_baud': 1500000, 'rx_bytes': size}])[0]['rx_bytes'] == size
    for size in (0, 3, 7, 1023, (1 << 24) + 1):
        try:
            manifest.load_serial('wrap', [{'port': 'uart2', 'loopback': True,
                                          'max_baud': 1500000, 'rx_bytes': size}])
        except (ValueError, SystemExit):
            pass
        else:
            raise AssertionError(f'accepted invalid receive capacity {size}')
    compiler = shutil.which('clang-21') or shutil.which('clang')
    exe = args.output / 'serial-ring-wrap'
    subprocess.run([compiler, '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-g',
                    '-ffunction-sections', '-Wl,--gc-sections', '-Iinclude', 'checks/serial-ring-wrap.c',
                    '-o', str(exe)], cwd=ROOT, check=True)
    done = subprocess.run([str(exe)], check=True, text=True, capture_output=True)
    (args.output / 'check.log').write_text(done.stdout + 'PASS manifest power-of-two capacity admission\n')
    print((args.output / 'check.log').read_text(), end='')


if __name__ == '__main__':
    main()
