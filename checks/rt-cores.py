#!/usr/bin/env python3
"""Check declared real-time cores, DSU L3 partition derivation, EL3 programming, placement and registry output."""
import argparse
import json
from pathlib import Path
import subprocess
import sys

import harness
import host_rtos

ROOT = Path(__file__).resolve().parents[1]
OBJDUMP = '/usr/lib/llvm-21/bin/llvm-objdump'
CHECK_INPUTS = (
    'include/sunstone_rt.h',
    'include/a733_rt_partition.h',
    'include/os_space.h',
    'apps/os/application.c',
    'apps/os/obs-devices.c',
    'apps/os/obs-view.c',
    'platform/a733-smp-cached/continue.c',
    'platform/a733-smp-cached/continue.S',
)
GATE_RUNS = [['--output', '{output}']]


def check_el3_dsu_programming(out: Path):
    """Cross-compile the A733 EL3 startup/exit objects and verify DSU L3 partition MSRs and cleanup."""
    # The lock names the pinned tree; the cache also holds its .sha256 stamp
    # and may hold an earlier tree that tools/fetch-sources.py kept aside.
    lock = json.loads((Path(__file__).resolve().parents[1] / 'sources.lock.json').read_text())
    freertos = harness.CACHE / 'sources' / lock['freertos']['directory']
    assert freertos.is_dir(), 'FreeRTOS kernel source missing from cache'
    port_dir = out / 'port'
    port_dir.mkdir(parents=True, exist_ok=True)
    patched_macro = port_dir / 'portmacro.h'
    subprocess.run(
        ['patch', '--fuzz=0', '--silent', '-o', str(patched_macro),
         str(freertos / 'portable/GCC/ARM_CR82/portmacro.h'),
         str(ROOT / 'patches/freertos-smp-macro.patch')],
        check=True)
    cflags = [
        harness.CLANG, '--target=aarch64-none-elf', '-march=armv8-a', '-mstrict-align',
        '-mgeneral-regs-only', '-ffreestanding', '-O2', '-Wall', '-Wextra',
        '-DSUNSTONE_A733_SMP_DIAGNOSTIC=1', '-DSUNSTONE_SECURE_MONITOR=1',
        '-I' + str(port_dir),
        '-I' + str(ROOT / 'platform/a733-smp-cached'),
        '-I' + str(ROOT / 'platform/a733'),
        '-I' + str(ROOT / 'include'),
        '-I' + str(freertos / 'include'),
    ]
    cont_c = out / 'continue.c.o'
    cont_s = out / 'continue.S.o'
    subprocess.run([*cflags, '-c', str(ROOT / 'platform/a733-smp-cached/continue.c'), '-o', str(cont_c)],
                   check=True, env=harness.environment())
    subprocess.run([*cflags, '-c', str(ROOT / 'platform/a733-smp-cached/continue.S'), '-o', str(cont_s)],
                   check=True, env=harness.environment())

    dis_c = subprocess.check_output(
        [OBJDUMP, '-d', '-r', '--no-show-raw-insn', str(cont_c)], text=True, env=harness.environment())
    dis_s = subprocess.check_output(
        [OBJDUMP, '-d', '-r', '--no-show-raw-insn', str(cont_s)], text=True, env=harness.environment())

    # local_boot checks reset state, writes CLUSTERTHREADSID_EL1 (S3_0_C15_C4_0) and
    # CLUSTERPARTCR_EL1 (S3_0_C15_C4_3), verifies CLUSTERCFR_EL1 (S3_0_C15_C3_0) and
    # CLUSTERPWRSTAT_EL1 (S3_0_C15_C3_7), and references weak ss_rt_cores.
    for token in ('ss_rt_cores', 'S3_0_C15_C4_0', 'S3_0_C15_C4_3', 'S3_0_C15_C3_0', 'S3_0_C15_C3_7'):
        assert token in dis_c, f'missing {token} in continue.c disassembly'
    assert 'msr\tS3_0_C15_C4_0' in dis_c and 'msr\tS3_0_C15_C4_3' in dis_c, \
        'continue.c does not program CLUSTERTHREADSID_EL1 and CLUSTERPARTCR_EL1'
    assert 'mrs\t' in dis_c and 'S3_0_C15_C3_7' in dis_c, 'continue.c does not read CLUSTERPWRSTAT_EL1'

    # a733_cached_el3_fault clears both partition registers guarded by a733_l3_partition_active.
    for token in ('a733_l3_partition_active', 'S3_0_C15_C4_3', 'S3_0_C15_C4_0'):
        assert token in dis_s, f'missing {token} in continue.S disassembly'
    assert 'msr\tS3_0_C15_C4_3, xzr' in dis_s and 'msr\tS3_0_C15_C4_0, xzr' in dis_s, \
        'continue.S does not clear CLUSTERPARTCR_EL1 and CLUSTERTHREADSID_EL1 on EL3 entry'
    print('PASS rt-cores EL3 DSU programming and exit cleanup')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)

    sources = ['checks/rt-cores.c', 'apps/os/obs-devices.c', 'apps/os/obs-view.c',
               'runtime/obs.c', 'drivers/usb/host/serial.c']
    includes = [ROOT / 'apps/os', ROOT / 'apps/os/config', ROOT / 'platform/a733-smp-cached',
                ROOT / 'drivers/usb', ROOT / 'network/include']
    base_defines = ['SUNSTONE_COUNTER_MODEL=1', 'SUNSTONE_SYSINFO=1']

    undeclared = host_rtos.build(
        args.output / 'undeclared', sources, 'rt-cores-undeclared',
        defines=base_defines, includes=includes, flags=['-pthread'], shim=False)
    host_rtos.run(undeclared).check_returncode()

    declared = host_rtos.build(
        args.output / 'declared', sources, 'rt-cores-declared',
        defines=[*base_defines, 'TEST_DECLARE_RT_CORES=1'], includes=includes, flags=['-pthread'], shim=False)
    host_rtos.run(declared).check_returncode()

    check_el3_dsu_programming(args.output)


if __name__ == '__main__':
    main()
