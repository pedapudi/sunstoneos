#!/usr/bin/env python3
"""Exercise the native typed registry with concurrent publishers, readers and retirement."""
import argparse
import subprocess
from pathlib import Path

from host_rtos import HOST, KERNEL

ROOT = Path(__file__).resolve().parents[1]

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    for name, extra in [
        ('libc', []),
        ('port', ['-DSS_OBS_TEST_PORT_HEAP', '-I', str(HOST), '-I', str(KERNEL / 'include'),
                  str(KERNEL / 'portable/MemMang/heap_4.c')]),
    ]:
        binary = args.output / ('obs-registry-' + name)
        subprocess.run(['clang-21', '-std=c11', '-D_XOPEN_SOURCE=700', '-Wall', '-Wextra', '-Werror',
                        '-g', '-O1', '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-pthread',
                        *extra, '-I', str(ROOT / 'include'), str(ROOT / 'runtime/obs.c'),
                        str(ROOT / 'checks/obs-registry.c'), '-o', str(binary)], check=True)
        subprocess.run([binary], check=True)

if __name__ == '__main__':
    main()
