#!/usr/bin/env python3
"""Pause the first IOMMU caller before owner initialization and run a second caller on the same memory."""

import argparse
import struct
from pathlib import Path

from unicorn.arm64_const import (UC_ARM64_REG_LR, UC_ARM64_REG_PC, UC_ARM64_REG_SP,
                                 UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2,
                                 UC_ARM64_REG_X3, UC_ARM64_REG_X4, UC_ARM64_REG_X5)

from elf_image import Image
from harness import hook_addresses, machine, map_segments, save

GATE_RUNS = [['--image', '{elf:ret-g2d}', '--output', '{output}']]
CHECK_INPUTS = ['apps/os/iommu.c', 'apps/os/iommu-space.c', 'drivers/iommu/a733_iommu_owner.c']


def check(image):
    uc = machine()
    scratch, mutex, sentinel = 0x60000000, 0x60000100, 0x60000200
    stacks = [scratch + 0x2000, scratch + 0x3000]
    outputs = [scratch, scratch + 8]
    ranges = [scratch + 0x300, scratch + 0x400]
    masters = [1 << 10, 1 << 6]
    attached = image.layouts['a733_iommu_owner']['attached']
    map_segments(uc, image.segments, [(scratch, 0x3000)])
    critical, paused, blocked = None, False, False
    core = 0
    symbols = ('a733_iommu_owner_init', 'vTaskEnterCritical', 'vTaskExitCritical', 'os_space_lock_count',
               'xQueueCreateMutexStatic', 'xQueueSemaphoreTake', 'xQueueGenericSend', 'a733_iommu_owner_attach', 'a733_iommu_owner_detach')
    hooks = {image.address(name): name for name in symbols}

    def intercept(uc, address, size, _):
        nonlocal critical, paused, blocked
        name = hooks[address]
        if name == 'a733_iommu_owner_init':
            if not paused:
                assert core == critical == 0
                paused = True
                uc.emu_stop()
            return
        if name == 'vTaskEnterCritical':
            if critical is not None:
                assert core == 1 and critical == 0 and not blocked
                blocked = True
                uc.emu_stop()
                return
            critical = core
        elif name == 'vTaskExitCritical':
            assert critical == core
            critical = None
        elif name == 'os_space_lock_count':
            assert core == critical == 0         # the mutex it surrounds is the OS's, whoever calls first
        elif name == 'xQueueCreateMutexStatic':
            assert core == critical == 0
            uc.reg_write(UC_ARM64_REG_X0, mutex)
        elif name in ('a733_iommu_owner_attach', 'a733_iommu_owner_detach'):
            owner, mask = (uc.reg_read(reg) for reg in (UC_ARM64_REG_X0, UC_ARM64_REG_X1))
            current = int.from_bytes(uc.mem_read(owner + attached, 2), 'little')
            if name == 'a733_iommu_owner_attach':
                assert not current and mask in masters
                uc.mem_write(owner + attached, mask.to_bytes(2, 'little'))
            else:
                assert current == mask == masters[0]
                uc.mem_write(owner + attached, bytes(2))
            uc.reg_write(UC_ARM64_REG_X0, 1)
        else:
            assert uc.reg_read(UC_ARM64_REG_X0) == mutex
            uc.reg_write(UC_ARM64_REG_X0, 1)
        uc.reg_write(UC_ARM64_REG_PC, uc.reg_read(UC_ARM64_REG_LR))

    def run():
        uc.emu_start(uc.reg_read(UC_ARM64_REG_PC), sentinel, count=10000)
        if uc.reg_read(UC_ARM64_REG_PC) == sentinel:
            return uc.reg_read(UC_ARM64_REG_X0) & 0xffffffff
        return None

    def start(index):
        uc.reg_write(UC_ARM64_REG_SP, stacks[index])
        uc.reg_write(UC_ARM64_REG_LR, sentinel)
        uc.reg_write(UC_ARM64_REG_PC, image.address('os_iommu_iova'))
        uc.reg_write(UC_ARM64_REG_X0, 4096)
        uc.reg_write(UC_ARM64_REG_X1, 4096)
        uc.reg_write(UC_ARM64_REG_X2, outputs[index])
        uc.reg_write(UC_ARM64_REG_X3, ranges[index])
        uc.reg_write(UC_ARM64_REG_X4, masters[index])
        uc.reg_write(UC_ARM64_REG_X5, 0)
        return run()

    def attach(index, address):
        span = scratch + 0x500
        uc.mem_write(span, struct.pack('<QQQI4x', address, 0x80000000, 4096, 1))
        uc.reg_write(UC_ARM64_REG_LR, sentinel)
        uc.reg_write(UC_ARM64_REG_PC, image.address('os_iommu_attach'))
        uc.reg_write(UC_ARM64_REG_X0, masters[index])
        uc.reg_write(UC_ARM64_REG_X1, span)
        uc.reg_write(UC_ARM64_REG_X2, 1)
        return run()

    hook_addresses(uc, hooks, intercept)
    assert start(0) is None and paused
    first = uc.context_save()
    core = 1
    early = start(1)
    assert blocked and early is None, f'concurrent allocation reached {early!r} before owner initialization'
    second = uc.context_save()
    core = 0
    uc.context_restore(first)
    assert run() == 1 and critical is None
    core = 1
    uc.context_restore(second)
    assert run() == 1 and critical is None
    addresses = [int.from_bytes(uc.mem_read(out, 8), 'little') for out in outputs]
    assert addresses == [0x10000000, 0x10001000], addresses
    assert attach(0, addresses[0]) == 1
    uc.reg_write(UC_ARM64_REG_LR, sentinel)
    uc.reg_write(UC_ARM64_REG_X0, masters[0])
    uc.reg_write(UC_ARM64_REG_PC, image.address('os_iommu_detach'))
    assert run() == 1
    assert start(0) == 1
    after_detach = int.from_bytes(uc.mem_read(outputs[0], 8), 'little')
    assert after_detach == addresses[0], f'last detach did not recycle the retired IOVA: {after_detach:#x}'
    assert attach(1, addresses[1]) == 1, 'the other pending reservation must survive last detach'
    addresses.append(after_detach)
    return addresses


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    addresses = check(Image(args.image, layout_names={'a733_iommu_owner'}))
    args.output.mkdir(parents=True, exist_ok=True)
    save(args.output / 'iommu-mutex.json', {'iovas': addresses})
    print('PASS IOMMU allocations wait for initialization and stay distinct across the last detach')
