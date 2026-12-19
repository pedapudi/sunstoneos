#!/usr/bin/env python3
"""Check that closing an interrupt line (os_owner_gic_disable over gicv3_spi_masked) waits for a handler that is still
active, on a modelled distributor, using the unchanged functions."""
import argparse
import re
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['apps/os/device-owner.c', 'drivers/gpu/gicv3_spi.c', 'include/gicv3_spi.h', 'checks/gic-teardown.c']
GATE_RUNS = [['--output', '{output}']]
BARRIER = re.compile(r'__asm__ volatile\("dsb sy"\s*:::\s*"memory"\);')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    out = args.output.resolve()
    # The distributor's barrier is an AArch64 instruction; the host build uses its own full barrier in its place.
    spi = (ROOT / 'drivers/gpu/gicv3_spi.c').read_text()
    host, barriers = BARRIER.subn('__sync_synchronize();', spi)
    assert barriers == 4
    (out / 'spi.inc').write_text(host.replace('#include "gicv3_spi.h"\n', ''))
    source = (ROOT / 'apps/os/device-owner.c').read_text()
    begin, end = source.index('int os_owner_gic_disable('), source.index('/* Power domains (device-owner.h)')
    (out / 'disable.inc').write_text(source[begin:end])
    exe = out / 'gic-teardown'
    subprocess.run(['clang-21', '-std=c11', '-Wall', '-Wextra', '-Werror', '-g', '-O1', f'-I{out}', '-Iinclude',
                    'checks/gic-teardown.c', '-o', str(exe)], cwd=ROOT, check=True)
    subprocess.run([str(exe)], check=True)


if __name__ == '__main__':
    main()
