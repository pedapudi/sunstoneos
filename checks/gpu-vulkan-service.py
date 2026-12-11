#!/usr/bin/env python3
"""Run the live Mesa GPU service ingress and A733 worker against modeled firmware queues."""
import argparse
from pathlib import Path
import re
import runpy
import shlex
import struct
import subprocess
from elftools.elf.elffile import ELFFile
from unicorn import UcError
from unicorn.arm64_const import UC_ARM64_REG_LR, UC_ARM64_REG_PC, UC_ARM64_REG_SP, UC_ARM64_REG_X0

import harness

if not __debug__:
    raise SystemExit('checks require Python assertions')

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--build', '{build:ret-gpu}', '--output', '{output}']]
CHECK_INPUTS = ['platform/a733/gpu_render.c', 'include/a733_gpu_render.h',
                'checks/gpu-render-objects.c', 'tools/gpu-vulkan.py']
SOURCES = ('checks/gpu-vulkan-service.c', 'platform/a733/gpu_vulkan.c', 'platform/a733/gpu_vulkan_space.c',
           'platform/a733/gpu_vulkan_engine.c', 'platform/a733/gpu_vulkan_target.c', 'platform/a733/gpu_space.c',
           'drivers/gpu/pvr_cccb.c', 'drivers/gpu/pvr_fw_heap.c', 'drivers/gpu/pvr_gpu_vm_space.c',
           'drivers/gpu/pvr_replay.c', 'drivers/gpu/pvr_gpu_events.c', 'drivers/gpu/pvr_gpu_vm.c',
           'drivers/gpu/pvr_job_stream.c', 'drivers/gpu/pvr_job_submit.c', 'drivers/gpu/pvr_job_sync.c',
           'drivers/gpu/pvr_compute_context.c', 'drivers/gpu/pvr_render_context.c', 'drivers/gpu/pvr_render_target.c', 'drivers/gpu/pvr_vk_sync.c',
           'platform/a733/gpu_vm_memory.c', 'kernel/umem/umem.c', 'runtime/memory.c')


def streams(path):
    if path:
        calls = runpy.run_path(str(ROOT/'tools/gpu-vulkan.py'))['calls']
        jobs = []
        for kind, args in calls(path):
            if kind == 'job':
                job, raw = args
                dm, _, flags, size = struct.unpack_from('<4I', job)
                if dm <= 1:
                    assert size == len(raw)
                    jobs.append((dm, flags, raw))
                    if len(jobs) == 3:
                        break
        assert [dm for dm, _, _ in jobs] == [0, 1, 1]
    else:
        jobs = [(dm, flags, struct.pack('<IIQ', size, 0, value) + bytes(size-16))
                for dm, flags, size, value in ((0, 3, 40, 11), (1, 64, 384, 22), (1, 0, 384, 33))]
    assert [len(raw) for _, _, raw in jobs] == [40, 384, 384]
    return struct.pack('<III', *(flags for _, flags, _ in jobs)) + b''.join(raw for _, _, raw in jobs)



def dispatch_streams(path):
    if path:
        calls = runpy.run_path(str(ROOT/'tools/gpu-vulkan.py'))['calls']
        jobs = {}
        state = None
        context_type = None
        for kind, args in calls(path):
            if kind == 7:
                context_type = struct.unpack_from('<I', args[1])[0]
            elif kind == 'state' and context_type == 1:
                size, extension = struct.unpack_from('<II', args[0])
                assert size == 64 and len(args[0]) == size and not extension
                if state is None:
                    state = args[0][8:]
            elif kind == 'job' and len(args) == 2:
                job, raw = args
                dm, _, flags, size = struct.unpack_from('<4I', job)
                if dm in (2, 3):
                    assert size == len(raw)
                    jobs.setdefault(dm, (flags, raw))
        assert state is not None and len(jobs) == 2
        compute, transfer = jobs[2], jobs[3]
    else:
        face = (0x40 << 32) | 0x80
        state = struct.pack('<7Q', face, 2, face, 2, face, face, face)
        compute = 0, struct.pack('<IIQ', 44, 0, 44) + bytes(28)
        transfer = 1, struct.pack('<IIQ', 176, 0, 55) + bytes(160)
    assert len(compute[1]) == 44 and len(transfer[1]) == 176
    return state + struct.pack('<II', compute[0], transfer[0]) + compute[1] + transfer[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', required=True, type=Path, help='configured A733 OS build')
    parser.add_argument('--calls', type=Path, help='use the geometry, partial and final streams from a Mesa calls.txt')
    parser.add_argument('--dispatch-calls', type=Path, help='use Mesa compute context and compute/transfer streams')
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
        subprocess.run([harness.CLANG, '--target=aarch64-none-elf', *options, '-USUNSTONE_CRUMBS', '-DSUNSTONE_GPU_VULKAN=1', '-DSUNSTONE_SYSINFO=1', '-Werror',
                        '-c', str(ROOT/unit), '-o', obj], check=True)
        objects.append(obj)
    image = args.output/'vulkan-service.elf'
    subprocess.run([harness.LLD, '--gc-sections', '-Ttext=0x41010000', '-e', 'exercise', *objects, '-o', image], check=True)
    u = harness.machine()
    u.mem_map(0x200000, 65536)  # ELF headers
    u.mem_map(0x41000000, 4 << 20)
    u.mem_map(0x50000000, 32 << 20)
    u.mem_map(0x61000000, 4096)
    with image.open('rb') as obj:
        elf = ELFFile(obj)
        for seg in elf.iter_segments():
            if seg['p_type'] == 'PT_LOAD' and seg['p_filesz']:
                u.mem_write(seg['p_vaddr'], seg.data())
        entry = elf.header.e_entry
    u.mem_write(0x61000000, streams(args.calls) + bytes(4) + dispatch_streams(args.dispatch_calls))
    u.reg_write(UC_ARM64_REG_SP, 0x413fff00)
    u.reg_write(UC_ARM64_REG_LR, 0x413ffff0)
    u.reg_write(UC_ARM64_REG_X0, 0x61000000)
    try:
        u.emu_start(entry, 0x413ffff0, count=100000000)
    except UcError as error:
        raise RuntimeError(f'{error} at {u.reg_read(UC_ARM64_REG_PC):#x}') from error
    assert u.reg_read(UC_ARM64_REG_PC) == 0x413ffff0, 'worker did not finish'
    line = u.reg_read(UC_ARM64_REG_X0)
    assert not line, f'FAIL gpu-vulkan-service.c line {line}'
    print('PASS native Vulkan worker, private BO mappings, shared lists, deferred render and dispatch work, batched compute, transactional transfer, 64-bit join and retirement')


if __name__ == '__main__':
    main()
