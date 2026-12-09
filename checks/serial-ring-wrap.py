#!/usr/bin/env python3
"""Check serial receive-ring counter wrap, the capacities an open accepts, and that the manifest has no serial section."""
import argparse
import importlib.util
import json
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
    # The ring's capacity is a parameter of ss_serial_open now; a manifest that still declares a serial section is refused.
    path = args.output / 'serial-manifest.json'
    path.write_text(json.dumps({'name': 'wrap', 'cpu': {'cluster': 'a55', 'priority': 2, 'stack_bytes': 4096},
                                'deadlines': {'return_reserve_us': 5000000, 'progress_window_us': 1000000},
                                'output_limit': 64, 'serial': [{'port': 'uart2', 'loopback': True, 'rx_bytes': 1024}]}))
    try:
        manifest.load(path)
    except SystemExit as refusal:
        assert 'serial is gone' in str(refusal), refusal
    else:
        raise AssertionError('accepted a serial section')
    compiler = shutil.which('clang-21') or shutil.which('clang')
    exe = args.output / 'serial-ring-wrap'
    subprocess.run([compiler, '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-g',
                    '-ffunction-sections', '-Wl,--gc-sections', '-Iinclude', 'checks/serial-ring-wrap.c',
                    '-o', str(exe)], cwd=ROOT, check=True)
    done = subprocess.run([str(exe)], check=True, text=True, capture_output=True)
    (args.output / 'check.log').write_text(done.stdout + 'PASS manifest serial section refused\n')
    print((args.output / 'check.log').read_text(), end='')


if __name__ == '__main__':
    main()
