#!/usr/bin/env python3
"""Run the A733 scheduler accounting timeline against the native registry."""
import argparse
import os
from pathlib import Path
import subprocess

from host_rtos import HOST, KERNEL

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--build-dir', '{output}']]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path,
                        default=Path.home() / '.cache/sunstoneos/build/obs-account')
    parser.add_argument('--cc', default='clang-21')
    args = parser.parse_args()
    build = args.build_dir.resolve()
    build.mkdir(parents=True, exist_ok=True)
    for name, flags in [
        ('all-cores', []),
        ('fallback', ['-DSUNSTONE_SYSINFO_NO_RT_TASK_TIME=1']),
        ('original-irq', ['-DSUNSTONE_ACCOUNT_IRQ_COMPARE', '-DSS_ACCOUNT_TEST_ORIGINAL']),
        ('shared-heap', ['-DSS_OBS_TEST_PORT_HEAP', '-I', str(HOST), '-I', str(KERNEL / 'include'),
                         str(KERNEL / 'portable/MemMang/heap_4.c')]),
    ]:
        binary = build / name
        subprocess.run([args.cc, '-std=c11', '-Wall', '-Wextra', '-Werror', '-O1',
                        '-fsanitize=address,undefined', '-DSS_ACCOUNT_HOST=1', '-DSUNSTONE_SYSINFO_ACCOUNT=1', *flags,
                        '-Iinclude', '-Iplatform/a733-smp-cached', 'runtime/obs.c',
                        'runtime/obs-account.c', 'apps/os/core_load.c', 'checks/obs-account.c', '-Wl,--wrap=malloc',
                        '-Wl,--wrap=calloc', '-Wl,--wrap=free', '-o', str(binary)],
                       cwd=ROOT, env=dict(os.environ, TMPDIR=str(build)), check=True)
        subprocess.run([binary], check=True)


if __name__ == '__main__':
    main()
