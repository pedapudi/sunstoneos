#!/usr/bin/env python3
"""Run the A733 render worker against a MIPS table walker and modeled firmware queues."""
import argparse
from pathlib import Path
import re
import runpy
import shlex
import subprocess
from elftools.elf.elffile import ELFFile
from unicorn import UcError
from unicorn.arm64_const import UC_ARM64_REG_LR, UC_ARM64_REG_PC, UC_ARM64_REG_SP, UC_ARM64_REG_X0

import harness

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--build', '{build:ret-gpu}', '--output', '{output}']]
CHECK_INPUTS = ['platform/a733/gpu_render.c', 'include/a733_gpu_render.h', 'include/sunstone_accel_obs.h', 'checks/gpu-render-replay.py']
SOURCES = ('checks/gpu-render-objects.c', 'drivers/gpu/pvr_cccb.c', 'drivers/gpu/pvr_fw_heap.c',
           'drivers/gpu/pvr_replay.c', 'drivers/gpu/pvr_gpu_events.c', 'drivers/gpu/pvr_gpu_vm.c',
           'drivers/gpu/pvr_job_stream.c', 'drivers/gpu/pvr_job_submit.c', 'drivers/gpu/pvr_job_sync.c',
           'drivers/gpu/pvr_render_context.c', 'platform/a733/gpu_vm_memory.c', 'kernel/umem/umem.c', 'runtime/memory.c')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', required=True, type=Path, help='configured A733 OS build')
    parser.add_argument('--package', type=Path, help='triangle replay package')
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    build = args.build.resolve()
    old_root = re.search(r'^CMAKE_HOME_DIRECTORY:INTERNAL=(.*)$', (build/'CMakeCache.txt').read_text(), re.M)[1]
    flags = (build/'CMakeFiles/sunstone-a733-os-core.dir/flags.make').read_text().replace(old_root, str(ROOT))
    options = []
    for name in ('C_DEFINES', 'C_INCLUDES', 'C_FLAGS'):
        options += shlex.split(re.search(rf'^{name} = (.*)$', flags, re.M)[1])
    objects = []
    for unit in SOURCES:
        obj = args.output/(Path(unit).stem + '.o')
        subprocess.run([harness.CLANG, '--target=aarch64-none-elf', *options, '-DSUNSTONE_SYSINFO=1', '-USUNSTONE_CRUMBS', '-Werror',
                        '-c', str(ROOT/unit), '-o', obj], check=True)
        objects.append(obj)
    image = args.output/'render-targets.elf'
    subprocess.run([harness.LLD, '--gc-sections', '-Ttext=0x41010000', '-e', 'exercise', *objects, '-o', image], check=True)
    u = harness.machine()
    u.mem_map(0x200000, 65536)  # ELF headers
    u.mem_map(0x41000000, 4 << 20)
    u.mem_map(0x50000000, 32 << 20)
    u.mem_map(0x61000000, 32 << 20)
    with image.open('rb') as obj:
        elf = ELFFile(obj)
        for seg in elf.iter_segments():
            if seg['p_type'] == 'PT_LOAD' and seg['p_filesz']:
                u.mem_write(seg['p_vaddr'], seg.data())
        entry = elf.header.e_entry
    if args.package:
        package = args.package.read_bytes()
    else:
        producer = runpy.run_path(str(ROOT/'checks/gpu-render-replay.py'))
        package = producer['synthetic'](producer['vulkan_tool'](), 2)
    u.mem_write(0x61000000, package)
    u.reg_write(UC_ARM64_REG_SP, 0x413fff00)
    u.reg_write(UC_ARM64_REG_LR, 0x413ffff0)
    u.reg_write(UC_ARM64_REG_X0, len(package))
    try:
        u.emu_start(entry, 0x413ffff0, count=100000000)
    except UcError as error:
        raise RuntimeError(f'{error} at {u.reg_read(UC_ARM64_REG_PC):#x}') from error
    assert u.reg_read(UC_ARM64_REG_PC) == 0x413ffff0, 'worker did not finish'
    line = u.reg_read(UC_ARM64_REG_X0)
    assert not line, f'FAIL gpu-render-objects.c line {line}'
    print('PASS render targets, growth, reset routing, both modeled FENCE comparisons and binary UPDATE retirement')


if __name__ == '__main__':
    main()
