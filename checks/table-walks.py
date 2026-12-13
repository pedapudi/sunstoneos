#!/usr/bin/env python3
"""Execute application-table publication in the linked shipping OS image.

The application table builder (apps/os/large.c, os_large_prepare) writes a private table and must complete a barrier
before the space becomes active: a cacheable table walker reads the descriptors through the data caches, so a missing
DSB lets another core walk a half-written table. The check runs the builder on the eight-core image, whose walks are
cacheable, and requires that an omitted barrier is refused. Board runs cannot see this race window.
"""
import argparse
import importlib.util
import json
from pathlib import Path
import sys
from unicorn.arm64_const import UC_ARM64_REG_X0, UC_ARM64_REG_PC, UC_ARM64_REG_LR

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'checks'))
import harness
sys.path.insert(0, str(ROOT / 'tools'))
import a733_tcr
GATE_RUNS = [['--image', '{elf:sup}', '--output', '{output}']]


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


LEDGER = load('table_walk_ledger', ROOT / 'checks/ledger-nc.py')


class PublicationModel(LEDGER.Model):
    """Observe application publication after an independently prepared ledger."""
    def __init__(self, image, variant):
        super().__init__(image)
        self.variant = variant
        self.tracking = False
        self.arena = image.address('arena_pages', unit='apps/os/large.c')
        self.active_address = image.address('os_space_active')
        self.dirty, self.cleaned = set(), set()
        self.trace = dict(stores=0, maintenance=0, published=False, barrier=None)
        self.watch(self.arena, self.arena + 13 * 4096)
        self.watch(self.active_address, self.active_address + 8)
        self.allocation, self.allocation_returns = None, set()
        harness.hook_addresses(self.u, [image.address('umem_alloc')], self.allocate)
        # Peripheral memory admission is outside this case. The ledger,
        # allocation, export and application table builder execute normally.
        names = ['os_npu_pool_prepare', 'os_thermal_memory', 'os_result_memory',
                 'board_fail_note']
        if image.symbols.get('os_headset_memory', set()) - {0}:
            names.append('os_headset_memory')
        self.peripherals = {image.address(name): name for name in names}
        harness.hook_addresses(self.u, self.peripherals, self.code)

    def allocate(self, u, address, size, unused):
        if not self.tracking:
            return
        assert self.allocation is None and u.reg_read(UC_ARM64_REG_X0) == self.ledger
        request, buf = (u.reg_read(UC_ARM64_REG_X0 + i) for i in (1, 2))
        policy = self.read(request + self.field('umem_request', 'policy'), 1)
        caller = u.reg_read(UC_ARM64_REG_LR)
        self.allocation = (caller, buf, policy)
        if caller not in self.allocation_returns:
            harness.hook_addresses(u, [caller], self.allocated)
            self.allocation_returns.add(caller)

    def allocated(self, u, address, size, unused):
        if self.allocation is None or address != self.allocation[0]:
            return
        _, buf, policy = self.allocation
        self.allocation = None
        if u.reg_read(UC_ARM64_REG_X0) == 0:
            # Back the extent chosen by the allocator before its caller writes to it.
            base = self.read(buf + self.field('umem_buf', 'base'))
            count = self.read(buf + self.field('umem_buf', 'bytes'))
            self.map_identity(base, count, 1 + policy)

    def store(self, u, access, address, size, value, unused):
        if self.tracking and self.arena <= address < self.arena + 13 * 4096:
            assert not self.trace['published'], 'table store after publication'
            for line in range(address & ~63, (address + size + 63) & ~63, 64):
                self.dirty.add(line)
                self.cleaned.discard(line)
            self.trace['stores'] += size
        if self.tracking and address == self.active_address and value:
            assert self.trace['stores'] >= 8192 and self.trace['published'], 'table stores lack a completion barrier'
            u.emu_stop()
        super().store(u, access, address, size, value, unused)

    def code(self, u, address, size, unused):
        name = self.peripherals.get(address)
        if name:
            if name == 'board_fail_note':
                raise AssertionError(('space preparation refused', hex(u.reg_read(UC_ARM64_REG_X0 + 1))))
            u.reg_write(UC_ARM64_REG_X0, 1)
            u.reg_write(UC_ARM64_REG_PC, u.reg_read(UC_ARM64_REG_LR))
            return
        if address in (LEDGER.RETURN, self.entry, self.critical_enter, self.critical_exit) or address in self.return_hooks:
            return super().code(u, address, size, unused)
        if address not in self.instructions:
            self.instructions[address] = next(self.decoder.disasm(bytes(u.mem_read(address, 4)), address))
        op = self.instructions[address]
        args = op.op_str.lower().split(', ') if op.op_str else []
        if op.mnemonic == 'mrs' and args[1] == 'ttbr0_el1':
            u.reg_write(UC_ARM64_REG_X0 + int(args[0][1:]), self.root)
            return self.skip(address)
        if self.tracking and op.mnemonic == 'dc':
            assert args[0] == 'civac', args
            target = u.reg_read(UC_ARM64_REG_X0 + int(args[1][1:])) & ~63
            assert self.arena <= target < self.arena + 13 * 4096, 'publication cleans outside its table arena'
            self.trace['maintenance'] += 1
            self.cleaned.add(target)
        elif self.tracking and op.mnemonic == 'dsb' and self.dirty and self.variant != 'missing-barrier':
            assert args[0] in ('ish', 'sy'), args
            self.trace['published'] = True
            self.trace['barrier'] = args[0]
        return super().code(u, address, size, unused)

    def reserve_region(self):
        base = LEDGER.free_upper_slot(self.image)
        owner = self.read(self.image.address('owner_asid', unit='apps/os/large.c'), 2)
        assert owner, 'prepared ledger has no application ASID'
        request, result = LEDGER.SCRATCH, LEDGER.SCRATCH + 256
        self.u.mem_write(request, bytes(128))
        fields = {'bytes': (0x200000, 8), 'align': (0x200000, 8), 'base': (base, 8),
                  'owner': (owner, 2), 'flags': (9, 2), 'access': (3, 1)}
        for name, (value, width) in fields.items():
            self.u.mem_write(request + self.field('umem_request', name), value.to_bytes(width, 'little'))
        assert self.call('umem_alloc', self.ledger, request, result) == 0
        assert self.describe(base) == dict(base=base, bytes=0x200000, owner=owner, policy=0)
        return base


def publication(image, tcr, variant='normal'):
    model = PublicationModel(image, variant)
    # The ledger's own boot-table preparation is covered by ledger-nc.py.
    # Finish it before observing the separate application-table publication.
    model.bootstrap()
    region = model.reserve_region()
    model.tracking = True
    model.u.emu_start(image.address('os_large_prepare'), 0, count=1000000)
    trace = model.trace
    assert trace['published']
    root = model.read(image.address('space', unit='apps/os/large.c') + model.field('app_space', 'root'))
    assert root == model.arena, 'the builder did not use the application table arena'
    child = model.read(root + (region // LEDGER.GIB) * 8)
    assert child & 3 == 3, 'a partial upper region does not get a private L2 table'
    child &= 0x0000fffffffff000
    assert model.arena <= child < model.arena + 13 * 4096
    descriptor = model.read(child)
    assert descriptor & 0x0000ffffffe00000 == region and descriptor & (3 << 6) == 1 << 6
    assert model.read(child + 8) & (3 << 6) == 0, 'a neighboring EL1-only block becomes visible at EL0'
    assert trace['maintenance'] == 0 and trace['barrier'] == 'ish', trace
    return trace


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--image', type=Path, action='append', required=True)
    p.add_argument('--output', type=Path, required=True)
    args = p.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    reports = []
    for path in args.image:
        image = harness.Image(path, layout_names=('umem', 'umem_request', 'umem_buf', 'umem_extent',
            'umem_el1_map', 'umem_policy_table', 'app_space'))
        tcr = image.tcr = a733_tcr.for_image(path)
        assert tcr & 0xf00, (path, 'the image walks its tables uncached; this check covers cacheable walks')
        image.sizes = LEDGER.structure_sizes(path, ('umem_policy_table', 'umem_cell'))
        report = dict(image=str(path), tcr=hex(tcr), publication=publication(image, tcr))
        harness.refused(lambda: publication(image, tcr, 'missing-barrier'), 'completion barrier', AssertionError)
        reports.append(report)
    harness.save(args.output / 'result.json', dict(passed=True, physical_access=False, images=reports,
        scope='Linked instruction execution; cache visibility is modeled. No physical latency or coherence claim.'))
    print('PASS linked application publication and its barrier omission')


if __name__ == '__main__':
    main()
