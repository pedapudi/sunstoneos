#!/usr/bin/env python3
"""Check the cache order and the page-table protection of the OS image's boot record.

EL3 admission writes the boot record (struct os_boot, apps/os/admission.c os_boot_prepare) into `.os_boot`, a NOLOAD
section last in the read-only data block (apps/os/link.patch), with translation and caches off; the OS reads it at EL1
through os_boot() and cannot write it. The check executes the linked image under the shared Unicorn machine with modeled
system registers, counter and cache maintenance, and requires:

  cache order   after a733_smp_contract_valid admits a bench contract, os_boot_prepare at EL3 issues DC CIVAC on every
                64-byte line of the section before its first store and again after its last store, and the record holds
                the contract's words with ready 1; the EL1 entry path of every core (a733_cached_enter_el1, the one
                caller of a733_cpu_coherence_enable_el1) issues DC CIVAC on the record before it enables translation;
                os_boot at EL1 returns the record and stores nothing; only os_boot_prepare, os_boot and that entry path
                materialize an address inside the section (ADRP, ADR or LDR literal), except code into which os_boot is
                inlined, whose accesses through the address are loads only; os_boot_prepare stores nothing
                without an admitted contract and nothing on a second call.
  page tables   after a733_cached_memory_prepare, every EL1 descriptor at any level whose output range overlaps the
                section is invalid or read-only (AP[2], or APTable[1] on a table above it). The walk covers the whole
                level-1 table of the EL1 regime and every table below it. Application spaces use the linked
                app_space_build_tables with copies of the same prepared boot pages that the OS getters read. They are
                walked the same way: one whose owner holds every usable range (with and without 1 GiB blocks), and one
                whose ledger claims the CODE or the read-only data block, which the builder must refuse or leave read-only.

The model has no cache: it checks the order of the maintenance operations and stores, not their effect. The mutations
are applied to the linked image in the model and each must fail the check:
  cache order   the first flush in os_boot_prepare removed; the second replaced with a733_cpu_coherence_publish
                (DC CVAC); each flush on the EL1 entry path removed.
  page tables   the section placed in .bss (the walk of a range at __bss_start of the same size); AP[2] cleared on the
                read-only data block.
Device MMU mappings (GPU, NPU, IOMMU) are outside this check. checks/os-contract-admission.py uses the Image and Machine
of this file.
Usage: os-boot-record.py --image ELF [--image ELF ...] --output DIR
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import struct
import sys

from capstone import Cs, CS_ARCH_ARM64, CS_MODE_ARM
from elftools.elf.elffile import ELFFile
from unicorn import UC_HOOK_MEM_WRITE, UC_HOOK_MEM_READ_UNMAPPED, UC_HOOK_MEM_WRITE_UNMAPPED
from unicorn.arm64_const import UC_ARM64_REG_X0, UC_ARM64_REG_X29, UC_ARM64_REG_LR, UC_ARM64_REG_SP, UC_ARM64_REG_PC

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'checks'))
import harness  # noqa: E402  Refuses to run with assertions disabled.

GATE_RUNS = [['--image', '{elf:sup}', '--image', '{elf:os-usb-ledger}', '--output', '{output}']]
CHECK_INPUTS = ['apps/os/admission.c', 'apps/os/continue-boot.patch', 'apps/os/link.patch']
GPR = [UC_ARM64_REG_X0 + i for i in range(29)] + [UC_ARM64_REG_X29, UC_ARM64_REG_LR]
SENTINEL = 0x47fff000
STACK = 0x47f00000
SCRATCH = 0x47800000          # model-only buffers: base tables, ledger, space, arena
CONTRACT = 0x43200000
HZ = 24_000_000
NO_DEADLINE = (1 << 64) - 1
CONTRACT_MAGIC = int(re.search(r'#define A733_OS_CONTRACT_MAGIC UINT64_C\((0x[0-9a-fA-F]+)\)',
                               (ROOT / 'include/a733_board_application.h').read_text())[1], 16)
MOV_W0_1 = 0x52800020
LINE = 64
KERNEL_BLOCK_BITS = 1 | 4 | (3 << 8) | (1 << 10) | (1 << 11) | (1 << 53) | (1 << 54)   # apps/os/large.c KERNEL_BLOCK
APP_REGION_FLOOR, APP_REGION_BASE, APP_REGION_LIMIT = 0x48000000, 0x80000000, 0x340000000
LAYOUTS = {'a733_smp_contract', 'os_boot', 'app_space', 'app_table_arena', 'app_region_ledger',
           'app_region_entry'}


class Image(harness.Image):
    def __init__(self, path):
        super().__init__(path, layout_names=LAYOUTS)
        self.path = Path(path)
        with self.path.open('rb') as f:
            elf = ELFFile(f)
            self.function_sizes = {s.name: int(s['st_size']) for s in elf.get_section_by_name('.symtab').iter_symbols()
                          if s['st_info']['type'] == 'STT_FUNC'}
            self.function_ranges = sorted((int(s['st_value']), int(s['st_size']), s.name)
                                          for s in elf.get_section_by_name('.symtab').iter_symbols()
                                          if s['st_info']['type'] == 'STT_FUNC' and s['st_size'])
            stack, = elf.get_section_by_name('.symtab').get_symbol_by_name('a733_cpu_el1_stacks')
            self.el1_stack_backing = (int(stack['st_value']), int(stack['st_size']))
            self.code = [(int(p['p_vaddr']), p.data()) for p in elf.iter_segments()
                         if p['p_type'] == 'PT_LOAD' and p['p_flags'] & 1]
            section = elf.get_section_by_name('.os_boot')
            self.record = (int(section['sh_addr']), int(section['sh_addr']) + int(section['sh_size']))

    def function_of(self, address):
        for base, size, name in self.function_ranges:
            if base <= address < base + size:
                return name
        return None

    def words(self, name):
        base = self.address(name)
        for start, data in self.code:
            if start <= base < start + len(data):
                offset = base - start
                return [(base + i, struct.unpack_from('<I', data, offset + i)[0]) for i in range(0, self.function_sizes[name], 4)]
        raise AssertionError(name)

    def calls(self, name, target):
        """Addresses of the BL instructions in function name whose target is function target."""
        goal = self.address(target)
        return [a for a, w in self.words(name) if w >> 26 == 0x25 and a + (((w & 0x3ffffff) ^ 0x2000000) - 0x2000000) * 4 == goal]

    def branches(self, target):
        """Addresses of every B and BL instruction in executable segments whose target is function target."""
        goal = self.address(target)
        return [base + i for base, data in self.code for i in range(0, len(data) & ~3, 4)
                for w in struct.unpack_from('<I', data, i) if w >> 26 in (0x05, 0x25) and
                base + i + (((w & 0x3ffffff) ^ 0x2000000) - 0x2000000) * 4 == goal]

    def reference_target(self, address, kind):
        """The byte that the ADR at address names, or that the ADRP at address names together with the first ADD or
        general-register load or store (unsigned offset) on its register among the next four instructions; None when
        there is no such instruction."""
        for base, data in self.code:
            if base <= address < base + len(data) - 4:
                w = struct.unpack_from('<I', data, address - base)[0]
                imm = ((w >> 5) & 0x7ffff) << 2 | ((w >> 29) & 3)
                imm -= (imm & (1 << 20)) << 1
                if kind == 'adr':
                    return address + imm
                page, rd = (address & ~0xfff) + (imm << 12), w & 31
                for i in range(1, 5):
                    if address - base + 4 * i + 4 > len(data):
                        return None
                    x = struct.unpack_from('<I', data, address - base + 4 * i)[0]
                    if (x >> 5) & 31 != rd:
                        continue
                    if x & 0x3b000000 == 0x39000000 and not x >> 26 & 1:
                        # A general-register load or store, unsigned offset: imm12 scaled by the access size.
                        return page + ((x >> 10) & 0xfff) * (1 << (x >> 30))
                    if x & 0xffc00000 == 0x91000000:
                        return page + ((x >> 10) & 0xfff)
                return None
        return None

    def page_accesses(self, address, low, high):
        """('load', 'store' or 'address', pc) of each general-register access (unsigned offset) and each ADD (immediate) in
        the function of the ADRP at address whose base is the ADRP's register and whose target is in [low, high)."""
        w = self.word(address)
        imm = ((w >> 5) & 0x7ffff) << 2 | ((w >> 29) & 3)
        imm -= (imm & (1 << 20)) << 1
        page, rd = (address & ~0xfff) + (imm << 12), w & 31
        found = []
        for pc, x in self.words(self.function_of(address)):
            if pc <= address or (x >> 5) & 31 != rd:
                continue
            if x & 0x3b000000 == 0x39000000 and not x >> 26 & 1:
                if low <= page + ((x >> 10) & 0xfff) * (1 << (x >> 30)) < high:
                    found.append(('load' if x >> 22 & 3 else 'store', pc))
            elif x & 0xffc00000 == 0x91000000 and low <= page + ((x >> 10) & 0xfff) < high:
                found.append(('address', pc))      # an address in the section, used beyond this scan
        return found

    def word(self, address):
        for base, data in self.code:
            if base <= address < base + len(data):
                return struct.unpack_from('<I', data, address - base)[0]
        raise AssertionError(hex(address))

    def references(self, low, high):
        """(address, kind) of each ADRP, ADR and LDR literal in executable segments whose target is in [low, high)."""
        found = []
        for base, data in self.code:
            for i in range(0, len(data) & ~3, 4):
                w = struct.unpack_from('<I', data, i)[0]
                pc = base + i
                if w & 0x1f000000 == 0x10000000:
                    imm = ((w >> 5) & 0x7ffff) << 2 | ((w >> 29) & 3)
                    imm -= (imm & (1 << 20)) << 1
                    target = ((pc & ~0xfff) + (imm << 12)) if w >> 31 else pc + imm
                    kind = 'adrp' if w >> 31 else 'adr'
                elif w & 0x3b000000 == 0x18000000:
                    imm = (w >> 5) & 0x7ffff
                    imm -= (imm & (1 << 18)) << 1
                    target, kind = pc + imm * 4, 'ldr'
                else:
                    continue
                if kind == 'adrp' and low & ~0xfff <= target < high:
                    # The page holds other data too: the ADRP names the section when its next ADD or access does, or,
                    # when none is near, when any access or ADD on its register later in the function does.
                    named = self.reference_target(pc, kind)
                    if (low <= named < high) if named is not None else self.page_accesses(pc, low, high):
                        found.append((pc, kind))
                elif kind != 'adrp' and low <= target < high:
                    found.append((pc, kind))
        return found


def bl(source, target):
    return 0x94000000 | (((target - source) >> 2) & 0x3ffffff)


class Machine:
    """The linked image with modeled system registers, counter and cache maintenance, and a record of stores to .os_boot."""

    def __init__(self, image, patches=()):
        self.image = image
        self.uc = harness.machine()
        # Keep the contract and test buffers backed independently of the ELF.
        harness.map_segments(self.uc, image.segments, extra=((0x40000000, 0x08000000),))
        for address, word in patches:
            self.uc.mem_write(address, struct.pack('<I', word))
        self.model = {'currentel': 12, 'daif': 0x3c0, 'sctlr_el3': 0x30c50830, 'sctlr_el1': 0x30d00800,
                      'mpidr_el1': 0x81000000, 'ctr_el0': 4 << 16, 'cntfrq_el0': 24000000,
                      'id_aa64mmfr0_el1': 0, 'tcr_el1': 0}
        self.clock = 24
        self.el = 3
        self.trace = []
        self.decoder = Cs(CS_ARCH_ARM64, CS_MODE_ARM)
        self.decoded = {}
        sites = harness.instruction_sites(image.parts, harness.system_register_access)
        harness.hook_addresses(self.uc, sites, self.system)
        self.stubs = {}
        self.uc.hook_add(UC_HOOK_MEM_READ_UNMAPPED | UC_HOOK_MEM_WRITE_UNMAPPED, self.upper_dram)
        low, high = image.record
        self.uc.hook_add(UC_HOOK_MEM_WRITE, self.wrote, begin=low, end=high - 1)

    def stub(self, name, value):
        address = self.image.address(name)
        self.stubs[address] = value
        harness.hook_addresses(self.uc, [address], self.returned)

    def returned(self, uc, address, size, unused):
        uc.reg_write(UC_ARM64_REG_X0, self.stubs[address])
        uc.reg_write(UC_ARM64_REG_PC, uc.reg_read(UC_ARM64_REG_LR))

    def upper_dram(self, uc, access, address, size, value, unused):
        # The address-test decode check (cmake/a733-smp-cached.cmake) writes and reads tokens across the upper DRAM.
        if not 0x48000000 <= address < APP_REGION_LIMIT:
            return False
        uc.mem_map(address & ~0xfff, 0x1000)
        return True

    def gpr(self, name):
        return 0 if name in ('xzr', 'wzr') else self.uc.reg_read(GPR[int(name[1:])])

    def wrote(self, uc, access, address, size, value, unused):
        self.trace.append(('write', address, size, self.el))

    def system(self, uc, address, size, unused):
        if address not in self.decoded:
            self.decoded[address] = next(self.decoder.disasm(bytes(uc.mem_read(address, 4)), address))
        ins = self.decoded[address]
        args = ins.op_str.split(', ')
        if ins.mnemonic == 'mrs':
            if args[1] == 'cntpct_el0':
                value = self.clock
                self.clock += 24
            else:
                assert args[1] in self.model, (hex(address), ins.op_str)
                value = self.model[args[1]]
            uc.reg_write(GPR[int(args[0][1:])], value)
        elif ins.mnemonic == 'msr' and not args[0].startswith('daif'):
            self.model[args[0]] = self.gpr(args[1])
        elif ins.mnemonic in ('dc', 'ic', 'tlbi'):
            self.trace.append((ins.mnemonic + ' ' + args[0], self.gpr(args[1]) if len(args) > 1 else 0, 0, self.el))
        else:
            return
        uc.reg_write(UC_ARM64_REG_PC, address + 4)

    def call(self, name, *args, start=None, until=SENTINEL):
        for i, v in enumerate(args):
            self.uc.reg_write(GPR[i], v)
        self.uc.reg_write(UC_ARM64_REG_SP, STACK)
        self.uc.reg_write(UC_ARM64_REG_LR, SENTINEL)
        self.uc.emu_start(start if start is not None else self.image.address(name), until, count=20_000_000)
        assert self.uc.reg_read(UC_ARM64_REG_PC) == until, (name, hex(self.uc.reg_read(UC_ARM64_REG_PC)))
        return self.uc.reg_read(UC_ARM64_REG_X0) & 0xffffffff

    def at_el1(self):
        self.el = 1
        self.model.update(currentel=4, sctlr_el1=0x30d00800)

    def read(self, address):
        return int.from_bytes(self.uc.mem_read(address, 8), 'little')


# ---- cache order ----

def lines(low, high):
    return list(range(low & ~(LINE - 1), high, LINE))


def order_faults(trace, low, high):
    """The faults in the EL3 order: lines without DC CIVAC before the first or after the last EL3 store to the section."""
    stores = [i for i, t in enumerate(trace) if t[0] == 'write' and t[3] == 3]
    if not stores:
        return ['no EL3 store to the section']
    faults = []
    for line in lines(low, high):
        flushes = [i for i, t in enumerate(trace) if t[0] == 'dc civac' and t[1] & ~(LINE - 1) == line and t[3] == 3]
        if not any(i < stores[0] for i in flushes):
            faults.append('line %#x: no DC CIVAC before the first store' % line)
        if not any(i > stores[-1] for i in flushes):
            faults.append('line %#x: no DC CIVAC after the last store' % line)
    return faults


def reserved(image):
    """The offset of the contract's last six words (an anonymous union: boot_source, volume_base, volume_bytes, ...)."""
    return image.sizes['a733_smp_contract'] - 48


def bench_contract(image, identity, volume=(0x60000000, 32 << 20)):
    """A version-3 bench contract as the bench launcher publishes it (apps/os/bench-launch.c)."""
    c = image.layouts['a733_smp_contract']
    raw = bytearray(image.sizes['a733_smp_contract'])
    armed = 24
    for name, value in (('magic', CONTRACT_MAGIC), ('version', 3), ('bytes', len(raw)), ('epoch', 11),
                        ('generation', 22), ('inverse_generation', ~22 & NO_DEADLINE), ('lease', 33),
                        ('armed_at', armed), ('startup_deadline', armed + HZ), ('diagnostic_deadline', NO_DEADLINE),
                        ('expires_at', armed + 4 * HZ), ('watchdog_mode', 0x41), ('watchdog_configuration', 1),
                        ('watchdog_output', 2)):
        struct.pack_into('<Q', raw, c[name], value)
    raw[c['build_id']:c['build_id'] + 32] = identity
    struct.pack_into('<3Q', raw, reserved(image), 2, *volume)      # boot_source bench, volume_base, volume_bytes
    return bytes(raw)


def prepare_record(image, patches=(), admit=True):
    """Admit a bench contract with the image's own a733_smp_contract_valid, then run os_boot_prepare at EL3."""
    m = Machine(image, patches)
    identity = bytes(m.uc.mem_read(image.address('a733_smp_build_id'), 32))
    contract = bench_contract(image, identity)
    m.uc.mem_write(CONTRACT, contract)
    if admit:
        assert m.call('a733_smp_contract_valid', CONTRACT, HZ // 10) == 1, 'the bench contract was refused'
    del m.trace[:]
    result = m.call('os_boot_prepare', CONTRACT)
    return m, result, contract


def entry_flush(image, patches=()):
    """Run the EL1 entry path from its first reference to the section to the call of a733_cpu_coherence_enable_el1;
    the lines it did not flush that it must, and those it flushed that it need not."""
    m = Machine(image, patches)
    m.at_el1()
    low, high = image.record
    sites = [a for a, _ in image.references(low, high) if image.function_of(a) == 'a733_cached_enter_el1']
    assert sites, 'the EL1 entry path names no address in the section'
    enable = image.calls('a733_cached_enter_el1', 'a733_cpu_coherence_enable_el1')
    assert len(enable) == 1 and min(sites) < enable[0], (sites, enable)
    core = 0
    m.uc.reg_write(GPR[20], core)
    m.uc.reg_write(GPR[22], 10 ** 9)
    m.call('a733_cached_enter_el1', start=min(sites), until=enable[0])
    flushed = {t[1] & ~(LINE - 1) for t in m.trace if t[0] == 'dc civac' and t[3] == 1}
    expected = set(lines(low, high))
    # Entry also flushes this core's physical stack slice before enabling its guarded alias.
    backing, backing_bytes = image.el1_stack_backing
    stack_bytes = backing_bytes // 8  # One slice per A733 core.
    stack = backing + core * stack_bytes
    expected.update(lines(stack, stack + stack_bytes))
    return sorted(flushed ^ expected)


def cache_order(image):
    cases, metrics = {}, {}
    low, high = image.record
    metrics['record'] = [hex(low), hex(high)]
    assert image.sizes['os_boot'] <= high - low, ('the record outgrows its section', image.sizes['os_boot'])
    # Every branch to the routine that enables EL1 translation is on the one entry path.
    callers = sorted({image.function_of(a) for a in image.branches('a733_cpu_coherence_enable_el1')})
    assert callers == ['a733_cached_enter_el1'], callers
    cases['one-el1-translation-entry'] = True
    m, result, contract = prepare_record(image)
    assert result == 1, 'os_boot_prepare refused an admitted contract'
    faults = order_faults(m.trace, low, high)
    assert not faults, faults[:4]
    stores = [t for t in m.trace if t[0] == 'write']
    assert all(low <= t[1] and t[1] + t[2] <= high for t in stores)
    assert not [t for t in m.trace if t[0] == 'dc civac' and not low <= t[1] < high], 'a flush outside the record'
    c, r = image.layouts['a733_smp_contract'], image.layouts['os_boot']
    word = lambda raw, offset: struct.unpack_from('<Q', raw, offset)[0]
    record = bytes(m.uc.mem_read(low, high - low))
    expected = {'boot_source': 2, 'epoch': word(contract, c['epoch']), 'generation': word(contract, c['generation']),
                'armed_at': word(contract, c['armed_at']), 'watchdog_mode': 0x41,
                'volume_base': word(contract, reserved(image) + 8), 'volume_bytes': word(contract, reserved(image) + 16),
                'ready': 1}
    assert {k: word(record, r[k]) for k in expected} == expected, {k: word(record, r[k]) for k in expected}
    metrics['el3_stores'] = len(stores)
    metrics['el3_civac'] = len([t for t in m.trace if t[0] == 'dc civac'])
    cases['el3-civac-before-first-and-after-last-store'] = True
    cases['record-holds-the-admitted-contract'] = True
    # EL1 reads the record and stores nothing to it.
    m.at_el1()
    before = len(m.trace)
    assert m.call('os_boot') == low & 0xffffffff
    assert not [t for t in m.trace[before:] if t[0] == 'write'], 'an EL1 reader stored to the section'
    cases['el1-reader-stores-nothing'] = True
    # Written once per boot, and only after an admission.
    m.at_el1()
    m.el, m.model['currentel'] = 3, 12
    del m.trace[:]
    assert m.call('os_boot_prepare', CONTRACT) == 0 and not m.trace, m.trace[:4]
    cases['second-prepare-refused-before-access'] = True
    m, result, _ = prepare_record(image, admit=False)
    assert result == 0 and not m.trace, m.trace[:4]
    cases['prepare-without-admission-refused-before-access'] = True
    missing = entry_flush(image)
    assert not missing, ['%#x' % a for a in missing[:4]]
    cases['el1-entry-flushes-every-line-before-translation'] = True
    # os_boot_prepare writes the record and the entry path flushes it; any other code that names it reads it (os_boot,
    # and os_boot inlined into its callers), with no store through the address.
    owners, readers = set(), set()
    for a, kind in image.references(low, high):
        name = image.function_of(a) or 'unnamed %#x' % a
        if name in ('os_boot_prepare', 'os_boot', 'a733_cached_enter_el1'):
            owners.add(name)
            continue
        accesses = image.page_accesses(a, low, high) if kind == 'adrp' else []
        assert accesses and all(k == 'load' for k, _ in accesses), (name, hex(a), kind, accesses)
        readers.add(name)
    metrics['references'] = sorted(owners)
    metrics['inlined_readers'] = sorted(readers)
    cases['only-admission-c-and-the-entry-path-address-the-section-others-only-load'] = True

    # Mutations, applied to the linked image in the model.
    flushes = image.calls('os_boot_prepare', 'a733_cpu_coherence_flush')
    assert len(flushes) == 2, flushes
    m, result, _ = prepare_record(image, [(flushes[0], MOV_W0_1)])
    assert order_faults(m.trace, low, high), 'removing the first flush passed'
    cases['mutation-first-flush-removed-fails'] = True
    m, result, _ = prepare_record(image, [(flushes[1], bl(flushes[1], image.address('a733_cpu_coherence_publish')))])
    assert result == 1 and any(t[0] == 'dc cvac' for t in m.trace), 'the publication mutation did not run'
    assert order_faults(m.trace, low, high), 'replacing the second flush with the DC CVAC publication passed'
    cases['mutation-second-flush-as-publication-fails'] = True
    site = image.calls('a733_cached_enter_el1', 'a733_cpu_coherence_flush')
    assert site, 'the EL1 entry path calls no flush'
    for address in site:
        assert entry_flush(image, [(address, MOV_W0_1)]), 'removing an EL1 entry flush passed'
    metrics['el1_entry_flushes'] = len(site)
    cases['mutation-el1-entry-flush-removed-fails'] = True
    return cases, metrics


# ---- page tables ----

def leaves(read, root, levels_from=1):
    """(level, index path, descriptor, output base, output bytes, read_only_above) for every valid leaf under root.

    The EL1 regime of these images starts at level 1 (T0SZ 25): 1 GiB, 2 MiB and 4 KiB granules."""
    size = {1: 1 << 30, 2: 1 << 21, 3: 1 << 12}
    found, tables = [], 0

    def walk(table, level, path, read_only):
        nonlocal tables
        tables += 1
        for i in range(512):
            d = read(table + 8 * i)
            if not d & 1:
                continue
            if level < 3 and d & 3 == 3:
                walk(d & 0x0000fffffffff000, level + 1, path + (i,), read_only or bool(d >> 62 & 1))
            elif level == 3 and d & 3 != 3:
                continue        # reserved encoding at level 3: invalid
            else:
                found.append((level, path + (i,), d, d & 0x0000fffffffff000 & ~(size[level] - 1), size[level], read_only))
    walk(root, levels_from, (), False)
    return found, tables


def writable_over(found, low, high):
    """The leaves whose output range overlaps [low, high) and whose AP[2] is clear with no read-only table above."""
    return [(lv, path, hex(d)) for lv, path, d, base, size, read_only in found
            if base < high and low < base + size and not (d >> 7 & 1) and not read_only]


def covering(found, low, high):
    return [(lv, path, hex(d)) for lv, path, d, base, size, _ in found if base < high and low < base + size]


def usable_ranges(leaves):
    """apps/os/large.c usable_ranges: blocks above the floor that the kernel maps as the plain EL1-only block."""
    merged = []
    for level, _, descriptor, base, size, _ in leaves:
        if level == 3 or not APP_REGION_FLOOR <= base < APP_REGION_LIMIT or descriptor != base | KERNEL_BLOCK_BITS:
            continue
        if merged and merged[-1][0] + merged[-1][1] == base:
            merged[-1][1] += size
        else:
            merged.append([base, size])
    return merged


def build_space(m, entries, flags):
    """Call the linked policy-aware builder on the boot tables; return (result, space root)."""
    image = m.image
    L = image.layouts
    base_l1, base_l2 = SCRATCH, SCRATCH + 0x1000
    # Unicorn accesses here are physical: the OS getters use a virtual table
    # alias after EL1 translation is enabled. Copy the same live boot pages.
    m.uc.mem_write(base_l1, bytes(m.uc.mem_read(image.address('a733_cached_el1_l1'), 4096)))
    m.uc.mem_write(base_l2, bytes(m.uc.mem_read(image.address('a733_cached_el1_l2'), 4096)))
    base_tables = SCRATCH + 0x4000
    pointers = [base_l2]
    for slot in range(2, APP_REGION_LIMIT >> 30):
        descriptor = m.read(base_l1 + 8 * slot)
        pointers.append(descriptor & 0x0000fffffffff000 if descriptor & 3 == 3 else 0)
    m.uc.mem_write(base_tables, struct.pack('<%dQ' % len(pointers), *pointers))
    entry_at, ledger_at, space_at, arena_at = SCRATCH + 0x2000, SCRATCH + 0x3000, SCRATCH + 0x3100, SCRATCH + 0x3200
    pages = SCRATCH + 0x10000
    entry = L['app_region_entry']
    m.uc.mem_write(entry_at, bytes(0x1000))
    for i, (base, size) in enumerate(entries):
        record = bytearray(24)
        struct.pack_into('<2Q', record, entry['base'], base, size)
        struct.pack_into('<H', record, entry['owner'], 1)
        record[entry['access']] = 3
        m.uc.mem_write(entry_at + 24 * i, bytes(record))
    ledger = bytearray(64)
    struct.pack_into('<Q', ledger, L['app_region_ledger']['entry'], entry_at)
    struct.pack_into('<I', ledger, L['app_region_ledger']['capacity'], len(entries))
    m.uc.mem_write(ledger_at, bytes(ledger))
    arena = bytearray(64)
    struct.pack_into('<2Q', arena, L['app_table_arena']['page'], pages, pages)
    struct.pack_into('<I', arena, L['app_table_arena']['capacity'], 64)
    struct.pack_into('<I', arena, L['app_table_arena']['used'], 0)
    m.uc.mem_write(arena_at, bytes(arena))
    m.uc.mem_write(space_at, bytes(64))
    m.uc.mem_write(pages, bytes(64 * 4096))
    result = m.call('app_space_build_tables', space_at, arena_at, base_l1, base_tables, ledger_at, 1, 1, flags)
    root = m.read(space_at + L['app_space']['root_physical'])
    return result, root


def page_tables(image):
    cases, metrics = {}, {}
    low, high = image.record
    m = Machine(image)
    assert m.call('a733_cached_memory_prepare') == 1
    root = image.address('a733_cached_el1_l1')
    found, tables = leaves(m.read, root)
    assert not writable_over(found, low, high), writable_over(found, low, high)
    cover = covering(found, low, high)
    # One 2 MiB block covers the section: the OS image's read-only data block (apps/os/link.patch), execute-never.
    block = image.address('__os_rodata_block')
    assert low >> 21 == (high - 1) >> 21 == block >> 21, (hex(low), hex(high), hex(block))
    assert len(cover) == 1 and cover[0][:2] == (2, (1, (block - 0x40000000) >> 21)), cover
    assert int(cover[0][2], 16) >> 53 & 3 == 3, cover
    metrics['el1_tables'] = tables
    metrics['el1_leaves'] = len(found)
    metrics['el1_covering'] = cover
    metrics['el1_level1_dram_blocks'] = len([f for f in found if f[0] == 1 and f[3] >= APP_REGION_BASE])
    metrics['el1_level2_dram_blocks'] = len([f for f in found if f[0] == 2 and APP_REGION_FLOOR <= f[3] < APP_REGION_BASE])
    metrics['el1_level3_tables'] = len({f[1][:-1] for f in found if f[0] == 3})
    assert metrics['el1_level1_dram_blocks'] and metrics['el1_level2_dram_blocks'], metrics
    cases['el1-tables-leave-the-section-read-only'] = True

    usable = usable_ranges(found)
    assert usable, 'no usable application range'
    metrics['usable_ranges'] = [[hex(b), hex(s)] for b, s in usable]
    for flags, label in ((0, 'gib-blocks'), (1, 'no-gib-blocks')):
        result, space = build_space(m, usable, flags)
        assert result == 0, ('app_space_build_tables refused the usable ranges', label, result)
        found_space, tables_space = leaves(m.read, space)
        assert not writable_over(found_space, low, high), (label, writable_over(found_space, low, high))
        assert covering(found_space, low, high), (label, 'the application space does not map the image text')
        metrics[f'space_{label}_tables'] = tables_space
        cases[f'application-space-{label}-leaves-the-section-read-only'] = True
    for name, claimed in (('code', 0x41000000), ('rodata', block)):
        result, space = build_space(m, [(claimed, 1 << 21)], 0)
        if result == 0:
            found_space, _ = leaves(m.read, space)
            assert not writable_over(found_space, low, high), writable_over(found_space, low, high)
        metrics[f'space_{name}_claim_result'] = result
    cases['application-space-claiming-code-is-refused-or-read-only'] = True

    # Mutations.
    bss = image.address('__bss_start')
    assert writable_over(found, bss, bss + (high - low)), 'a section in .bss passed'
    cases['mutation-record-in-bss-fails'] = True
    code = image.address('a733_cached_el1_l2') + 8 * ((low - 0x40000000) >> 21)
    m.uc.mem_write(code, struct.pack('<Q', m.read(code) & ~(1 << 7)))
    mutated, _ = leaves(m.read, root)
    assert writable_over(mutated, low, high), 'clearing AP[2] on the read-only data block passed'
    cases['mutation-rodata-block-ap2-cleared-fails'] = True
    return cases, metrics


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', type=Path, action='append', required=True)
    parser.add_argument('--output', type=Path, required=True)
    a = parser.parse_args()
    out = a.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    report = {'passed': True, 'images': {},
              'scope': 'Linked-image instruction model: system registers, counter and cache maintenance are modeled; '
                       'no physical cache, walk or coherence behaviour is established.'}
    total = 0
    for path in a.image:
        image = Image(path.resolve())
        order, order_metrics = cache_order(image)
        tables, table_metrics = page_tables(image)
        report['images'][str(path)] = {'cases': {**order, **tables}, 'metrics': {**order_metrics, **table_metrics}}
        total += len(order) + len(tables)
        print(f'{path.name}: record {order_metrics["record"]}, {len(order) + len(tables)} cases')
    (out / 'results.json').write_text(json.dumps(report, indent=2) + '\n')
    print(f'PASS os boot record: {total} cases over {len(a.image)} images; cache order at EL3 and EL1 entry, '
          'read-only in the EL1 tables and the application spaces; cache and table mutations fail')


if __name__ == '__main__':
    main()
