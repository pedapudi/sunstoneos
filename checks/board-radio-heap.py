#!/usr/bin/env python3
"""Check standalone radio allocations against the linked write-back gap."""
import argparse
from pathlib import Path

from elftools.elf.elffile import ELFFile
from unicorn.arm64_const import UC_ARM64_REG_LR, UC_ARM64_REG_PC, UC_ARM64_REG_SP, UC_ARM64_REG_X0

import harness

CHECK_INPUTS = ['cmake/a733-board.cmake', 'cmake/sunstone-os-core.cmake',
                'network/allocator.c', 'network/include/FreeRTOSConfig.h']
GATE_RUNS = [['--board', '{build:a733-applications}/sunstone-a733-board.elf',
              '--os', '{elf:ret-radio-scan}']]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--board', type=Path, required=True)
    parser.add_argument('--os', type=Path, required=True)
    args = parser.parse_args()
    board = harness.Image(args.board, layout_names=())
    os = harness.Image(args.os, layout_names=())
    assert 'ucHeap' not in os.symbols
    assert {'pvPortMalloc', 'vPortFree'} <= os.symbols.keys(), 'the OS needs its ledger-backed shared heap'
    assert 'ucHeap' not in board.symbols

    uc = harness.machine()
    uc.mem_map(0x41000000, 0x01200000)
    for address, data in board.parts:
        if data:
            uc.mem_write(address, data)
    # The heap runs in a task. Model entry to the kernel's locks and scheduling
    # calls without creating a scheduler or any radio hardware.
    hooks = [board.address(name) for name in
             ('vTaskEnterCritical', 'vTaskExitCritical', 'vTaskSuspendAll', 'xTaskResumeAll')]

    def return_to_caller(cpu, address, size, unused):
        cpu.reg_write(UC_ARM64_REG_X0, 0)
        cpu.reg_write(UC_ARM64_REG_PC, cpu.reg_read(UC_ARM64_REG_LR))

    harness.hook_addresses(uc, hooks, return_to_caller)
    stop = board.address('__a733_smp_boot_stack_top') - 16

    def call(name, value):
        uc.reg_write(UC_ARM64_REG_X0, value)
        uc.reg_write(UC_ARM64_REG_SP, stop)
        uc.reg_write(UC_ARM64_REG_LR, stop)
        uc.emu_start(board.address(name), stop, count=10000)
        assert uc.reg_read(UC_ARM64_REG_PC) == stop
        return uc.reg_read(UC_ARM64_REG_X0)

    low, high = (board.address(name) for name in ('__device_pool_end', '__uncached_pool_start'))
    with args.board.open('rb') as source:
        for section in ELFFile(source).iter_sections():
            start, length = section['sh_addr'], section['sh_size']
            if section['sh_flags'] & 2 and length:
                assert start + length <= low or high <= start, section.name
    size = 257 * 1024
    first = call('sunstone_net_memory', size)
    assert low <= first < first + size <= high
    assert call('sunstone_net_memory', high - low) == 0
    call('sunstone_net_memory_release', first)
    assert call('sunstone_net_memory', size) == first
    print('PASS standalone radio heap: linked span, large allocation, exhaustion, reuse and OS heap symbols')


if __name__ == '__main__':
    main()
