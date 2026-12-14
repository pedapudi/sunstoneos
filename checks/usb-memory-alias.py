#!/usr/bin/env python3
"""Check the refusals and the table sequence of the USB payload alias binding, os_usb_memory_alias.

platform/a733-smp-cached/memory.c is compiled for AArch64 as the OS compiles it (SUNSTONE_A733_OS, the generic USB
host with ledger memory, 127 devices) and linked with checks/usb-memory-alias.c, which supplies the ledger lookup,
the application space, the address translation and the CPU table operations, and logs every operation. The binding
runs in Unicorn with no hooks. Every refusal must return 0 before any table store, barrier or TLBI, and must leave the
binding unlatched; the binding that follows must clear the three alias tables, invalidate every payload page, and make
the payload pages read-only at EL0 and EL1, execute-never and non-cacheable, in break-before-make order; once bound,
only the same binding is accepted. checks/usb-ledger-alias.py executes the linked image's own constructor binding
with the real translation instructions; docs/designs/ledger-nc.md, "Validation".
"""
import argparse
from pathlib import Path
import struct
import subprocess
import sys

from unicorn.arm64_const import UC_ARM64_REG_LR, UC_ARM64_REG_PC, UC_ARM64_REG_SP, UC_ARM64_REG_X0

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'checks'))
import harness

SOURCES = (ROOT / 'platform/a733-smp-cached/memory.c', ROOT / 'checks/usb-memory-alias.c')
PAGE, BLOCK = 4096, 0x200000
TABLES = 0x79e00000 + 2 * PAGE                 # OS_KERNEL_TABLE_ALIAS_BASE + 2 pages: the alias's level-3 tables
ALIAS_TABLES = 3
USB_ALIAS, DATA_OFFSET, DATA_BYTES = 0x7a000000, 0x40000, 0x400000
PAYLOAD = range(DATA_OFFSET, DATA_OFFSET + DATA_BYTES, PAGE)
# UXN and PXN, AF, Inner Shareable, AP=11 (read-only at EL0 and EL1), AttrIndx 2 (NC), page descriptor.
LEAF_FLAGS = (3 << 53) | (1 << 10) | (3 << 8) | (3 << 6) | 8 | 3
STORE, DSB, ISB, TLBI, TRANSLATE = 1, 2, 3, 4, 5
BASE, EXTENT = 0x48200000, 0xe00000           # a chunk-aligned NC extent below 4 GiB, as the ledger returns
OWNER_KERNEL, NC, WB = 0xffff, 1, 0
STACK, RETURN = 0x41700000, 0x417ff000


def build(out):
    out.mkdir(parents=True, exist_ok=True)
    (out / 'FreeRTOS.h').write_text('#include <stdint.h>\n#include <stddef.h>\n')
    (out / 'task.h').write_text('#define taskSCHEDULER_NOT_STARTED 0\ntypedef struct tskTaskControlBlock *TaskHandle_t;\n'
                                'int xTaskGetSchedulerState(void);\n')
    (out / 'link.ld').write_text('ENTRY(os_usb_memory_alias)\nSECTIONS { . = 0x41000000; .text : { *(.text*) } '
                                 '.rodata : { KEEP(*(.rodata.fixture_*)) *(.rodata*) } . = 0x41200000; .data : { *(.data*) } '
                                 '.bss : { KEEP(*(.bss.fixture_*)) *(.bss*) *(COMMON) } }\n')
    flags = [str(harness.CLANG), '--target=aarch64-none-elf', '-march=armv8-a', '-std=c11', '-O2', '-g', '-ffreestanding',
             '-fno-builtin', '-fno-stack-protector', '-mstrict-align', '-mgeneral-regs-only', '-ffunction-sections',
             '-fdata-sections', '-Wall', '-Wextra', '-Werror', '-DSUNSTONE_A733_OS=1', '-DSUNSTONE_USB_HOST_GENERIC=1',
             '-DSUNSTONE_USB_LEDGER_MEMORY=1', '-DSUNSTONE_USB_HOST_DEVICES=127u', '-I' + str(out), '-I' + str(ROOT / 'include'),
             '-I' + str(ROOT / 'apps/os'), '-I' + str(ROOT / 'platform/a733-smp-cached'), '-I' + str(ROOT / 'runtime/include')]
    objects = []
    for source in SOURCES:
        obj = out / (source.stem + '.o')
        r = subprocess.run(flags + ['-c', str(source), '-o', str(obj)], capture_output=True, text=True)
        (out / (source.stem + '.log')).write_text(r.stdout + r.stderr)
        r.check_returncode()
        objects.append(str(obj))
    elf = out / 'usb-memory-alias.elf'
    # Section garbage collection keeps os_usb_memory_alias, what it reaches and the fixture's inputs and log; the rest of
    # memory.c needs the image.
    r = subprocess.run([str(harness.LLD), '-T', str(out / 'link.ld'), '--gc-sections', *objects, '-o', str(elf)],
                       capture_output=True, text=True)
    (out / 'link.log').write_text(r.stdout + r.stderr)
    r.check_returncode()
    return harness.Image(elf, layout_names=())


class Machine:
    def __init__(self, image):
        self.image = image
        self.uc = harness.machine()
        self.uc.mem_map(0x41000000, 0x800000)
        for address, data in image.parts:
            self.uc.mem_write(address, data)
        self.parent_bytes = self.read('fixture_parent_bytes')

    def read(self, name, size=8):
        return int.from_bytes(self.uc.mem_read(self.image.address(name), size), 'little')

    def put(self, name, value, size=4):
        self.uc.mem_write(self.image.address(name), value.to_bytes(size, 'little'))

    def bind(self, base, size, present=1, owner=OWNER_KERNEL, policy=NC, extent=EXTENT, active=0, variant=0, fault=0):
        """Call os_usb_memory_alias with these ledger and translation results; return its status and the logged operations."""
        for name, value in (('fixture_present', present), ('fixture_owner', owner), ('fixture_policy', policy),
                            ('fixture_space_active', active), ('fixture_variant', variant), ('fixture_logged', 0)):
            self.put(name, value)
        for name, value in (('fixture_extent_base', BASE), ('fixture_extent_bytes', extent), ('fixture_fault_va', fault)):
            self.put(name, value, 8)
        self.uc.reg_write(UC_ARM64_REG_X0, base)
        self.uc.reg_write(UC_ARM64_REG_X0 + 1, size)
        self.uc.reg_write(UC_ARM64_REG_SP, STACK)
        self.uc.reg_write(UC_ARM64_REG_LR, RETURN)
        self.uc.emu_start(self.image.address('os_usb_memory_alias'), RETURN, count=1000000)
        assert self.uc.reg_read(UC_ARM64_REG_PC) == RETURN, 'os_usb_memory_alias did not return'
        count = self.read('fixture_logged', 4)
        assert count <= 8192, 'the fixture log overflowed'
        log = list(struct.iter_unpack('<3Q', self.uc.mem_read(self.image.address('fixture_log'), 24 * count)))
        return self.uc.reg_read(UC_ARM64_REG_X0) & 0xffffffff, log


def translations(log):
    assert all(kind == TRANSLATE for kind, _, _ in log), 'a refusal writes a table, a barrier or a TLBI'
    for index, (_, va, write) in enumerate(log):
        assert va == BASE + DATA_OFFSET + index * PAGE and write == 1, ('translation out of order', index, hex(va))
    return len(log)


def refused(machine, *args, **inputs):
    status, log = machine.bind(*args, **inputs)
    assert status == 0, ('accepted', args, inputs)
    return translations(log)


def binding(log):
    """The complete binding: validate every payload page, clear, invalidate, then make, each step completed by its barrier."""
    tables = ALIAS_TABLES * 512
    validate, rest = log[:len(PAYLOAD)], log[len(PAYLOAD):]
    assert translations(validate) == len(PAYLOAD)
    expected = [(STORE, TABLES + 8 * i, 0) for i in range(tables)] + [(DSB, 0, 0)]
    expected += [(TLBI, USB_ALIAS + offset, 0) for offset in PAYLOAD] + [(DSB, 0, 0), (ISB, 0, 0)]
    for i in range(tables):
        offset = i * PAGE
        expected.append((STORE, TABLES + 8 * i, (BASE + offset) | LEAF_FLAGS if offset in PAYLOAD else 0))
    expected += [(DSB, 0, 0), (ISB, 0, 0)]
    for index, (got, want) in enumerate(zip(rest, expected)):
        assert got == want, ('binding operation differs', index, [hex(v) for v in got], [hex(v) for v in want])
    assert len(rest) == len(expected), (len(rest), len(expected))
    return dict(validated_pages=len(validate), clears=tables, tlbi=len(PAYLOAD), makes=tables, payload_pages=len(PAYLOAD))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    m = Machine(build(out / 'build'))
    size = m.parent_bytes
    assert DATA_OFFSET + DATA_BYTES <= size <= EXTENT
    cases = {}
    # Every refusal comes first, on one machine: the binding that follows shows that none of them latched it.
    cases['before-allocation'] = dict(at_pages=refused(m, BASE, size, present=0))
    malformed = ((0, size), (BASE + PAGE, size), (BASE, size - PAGE), (1 << 32, size), ((1 << 32) - BLOCK, size))
    cases['malformed-arguments'] = dict(refused=len(malformed), at_pages=sum(refused(m, *a) for a in malformed))
    cases['write-back-policy'] = dict(at_pages=refused(m, BASE, size, policy=WB))
    cases['foreign-owner'] = dict(at_pages=refused(m, BASE, size, owner=7))
    cases['short-extent'] = dict(at_pages=refused(m, BASE, size, extent=size - PAGE))
    cases['application-active'] = dict(at_pages=refused(m, BASE, size, active=1))
    assert not any(case['at_pages'] for case in cases.values()), 'a refusal before translation translates'
    half = BASE + DATA_OFFSET + len(PAYLOAD) // 2 * PAGE
    cases['at-fault'] = dict(at_pages=refused(m, BASE, size, variant=1, fault=half))
    assert cases['at-fault']['at_pages'] == len(PAYLOAD) // 2 + 1
    for variant, name in ((2, 'at-physical'), (3, 'at-attribute'), (4, 'at-shareability')):
        cases[name] = dict(at_pages=refused(m, BASE, size, variant=variant))
        assert cases[name]['at_pages'] == 1, name
    status, log = m.bind(BASE, size)
    assert status == 1, 'the valid binding is refused'
    cases['binding'] = binding(log)
    for name, base, bytes_, expected in (('same-binding', BASE, size, 1), ('different-base', BASE + BLOCK, size, 0),
                                         ('different-bytes', BASE, size - PAGE, 0)):
        status, log = m.bind(base, bytes_)
        assert status == expected and not log, ('bound alias', name, status, log[:2])
    cases['idempotence-and-rebinding'] = dict(same_binding=1, different_binding=0, wrong_bytes=0, alias_stores=0)
    harness.save(out / 'result.json', dict(passed=True, physical_access=False, cases=cases, parent_bytes=size,
        scope='The OS alias binding compiled for AArch64; the ledger, application space, translation and table '
              'operations are fixture stand-ins. The linked image and its translation instructions are checked by '
              'checks/usb-ledger-alias.py.'))
    print(f'PASS USB memory alias: {len(cases)} cases, refusals before any table operation and one break-before-make binding')


if __name__ == '__main__':
    main()
