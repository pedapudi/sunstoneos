#!/usr/bin/env python3
"""Build the native queue with a 12 KiB program, five leases and a declared five-binding job."""
import argparse
from pathlib import Path
import re
import shlex
import subprocess
from elftools.elf.elffile import ELFFile
from unicorn import UcError
from unicorn.arm64_const import UC_ARM64_REG_LR, UC_ARM64_REG_PC, UC_ARM64_REG_SP, UC_ARM64_REG_X0

import harness

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--build', '{build:ret-gpu}', '--output', '{output}']]
SOURCES = ('checks/gpu-queue-storage.c', 'drivers/gpu/pvr_compute_queue.c', 'drivers/gpu/pvr_compute_job.c',
           'drivers/gpu/pvr_gpu_events.c', 'drivers/gpu/pvr_compute_context.c', 'drivers/gpu/pvr_compute_programs.c', 'drivers/gpu/pvr_gpu_vm.c',
           'platform/a733/gpu_queue.c', 'drivers/gpu/pvr_fw_heap.c', 'platform/a733/gpu_vm_memory.c', 'runtime/device_memory_pool.c',
           'kernel/umem/umem.c', 'runtime/memory.c')
CHECK_INPUTS = ['include/a733_gpu_queue.h', 'include/gpu_queue.h']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', required=True, type=Path, help='configured A733 OS build')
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
        subprocess.run([harness.CLANG, '--target=aarch64-none-elf', *options, '-DDEVICE_MEMORY_POOL_SINGLE_THREAD', '-USUNSTONE_CRUMBS', '-Werror',
                        '-c', str(ROOT/unit), '-o', obj], check=True)
        objects.append(obj)
    image = args.output/'compute-storage.elf'
    subprocess.run([harness.LLD, '--gc-sections', '-Ttext=0x41010000', '-e', 'exercise', '--defsym=__device_pool_start=0x41400000', *objects, '-o', image], check=True)
    u = harness.machine()
    u.mem_map(0x200000, 65536)  # ELF headers
    u.mem_map(0x41000000, 4 << 20)
    u.mem_map(0x50000000, 8 << 20)
    u.mem_map(0x54000000, 2 << 20)
    with image.open('rb') as obj:
        elf = ELFFile(obj)
        for seg in elf.iter_segments():
            if seg['p_type'] == 'PT_LOAD' and seg['p_filesz']:
                u.mem_write(seg['p_vaddr'], seg.data())
        entry = elf.header.e_entry
    u.reg_write(UC_ARM64_REG_SP, 0x413fff00)
    u.reg_write(UC_ARM64_REG_LR, 0x413ffff0)
    try:
        u.emu_start(entry, 0x413ffff0, count=100000000)
    except UcError as error:
        raise RuntimeError(f'{error} at {u.reg_read(UC_ARM64_REG_PC):#x}') from error
    assert u.reg_read(UC_ARM64_REG_PC) == 0x413ffff0, 'worker did not finish'
    line = u.reg_read(UC_ARM64_REG_X0)
    assert not line, f'FAIL gpu-queue-storage.c line {line}'
    print('PASS native compute maps five leases including a 64 MiB span, admits five bindings and 96 argument bytes, publishes all 12 KiB of USC, retries allocation, and constructs two independent live-context records')


if __name__ == '__main__':
    main()
