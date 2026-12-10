#!/usr/bin/env python3
"""Exercise the native typed registry with concurrent publishers, readers and retirement."""
import argparse
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    binary = args.output / 'obs-registry'
    subprocess.run(['clang-21', '-std=c11', '-D_XOPEN_SOURCE=700', '-Wall', '-Wextra', '-Werror',
                    '-g', '-O1', '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-pthread',
                    '-I', str(ROOT / 'include'), str(ROOT / 'runtime/obs.c'), str(ROOT / 'checks/obs-registry.c'),
                    '-o', str(binary)], check=True)
    subprocess.run([binary], check=True)

if __name__ == '__main__':
    main()
