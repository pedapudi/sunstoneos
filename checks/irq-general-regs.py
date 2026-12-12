#!/usr/bin/env python3
"""Exception code of each image linked with configSS_IRQ_SAVES_FP 0 uses no FP or SIMD register outside a task's own
context save and restore.

IRQ entry saves the 32 Q registers, FPSR and FPCR unless the build sets SUNSTONE_IRQ_FP_UNSAVED (cmake/irq-fp.cmake),
which makes configSS_IRQ_SAVES_FP 0 in platform/a733-smp-cached/FreeRTOSConfig.h; every A733 configuration includes
that file, and the option is the only way to 0. An image may skip the save only when nothing an exception runs changes
those registers (docs/driver-validation.md, rule 7), and this check proves that for every image the gate builds with 0.
GATE_RUNS gives it, with --walk, the builds of the image recipes (tools/gate_images.py) and OS variants
(tools/integration-gate.py) whose configuration sets the option, and the check refuses a GATE_RUNS whose --walk builds
are not exactly those. Every other build keeps the save and needs no entry, so a new image keeps it until it sets the
option and is walked. Builds outside the gate keep it too: the QEMU OS images (platform/qemu-os/FreeRTOSConfig.h sets
1) because checks/qemu-os-boot.py builds them inside its own run, where this check cannot read them, and the
application variants that no gate build configures.

The check finds the images itself. In each build, the compile command of each FreeRTOS port assembly unit is run through
the preprocessor to read configSS_IRQ_SAVES_FP, and the CMake link commands (CMakeFiles/TARGET.dir/link.txt) name the
executables that link each unit, their ELF and their linker map. Every built executable linked with 0 is walked. It
fails when a --walk build does not set the option, and when a --walk build configures an executable with 0 that no
given build built. The unpatched FreeRTOS port, which some probes link, defines no setting: its IRQ entry has never
saved the FP registers.

An image can reuse a passing walk when the audited ELF, its map, its mapped units'
compile commands and the checker have the same SHA-256 identity. The ELF identity
omits the embedded Git revision when its bytes cannot affect the address-taken
scan or the application table. The audit relinks application images to recover
relocation provenance and verifies their load segments.

The walk starts at every slot of the EL1 vector tables (IRQ, SVC and fault entries) and follows
every direct branch and call. An indirect call or tail call may reach every function whose address the image takes, in
data or by ADR or ADRP and ADD, except the task-only functions of TASK_ONLY and the application's two entries in its
table ss_application (apps/os/application.h): the init hook, which os_application_prepare calls at boot before the
scheduler starts, and main, which runs as the application task. Application sources are built without
-mgeneral-regs-only (cmake/sunstone-os-core.cmake), so those entries and the functions they call may use FP and SIMD.
For the SSH interpreter the LLD cross-reference table checks that its VM code, data and callback tables
have two entry calls from the service and can only call out through the port's typed interface. Every direct
branch is still walked and an exception path entering a VM unit fails. It then requires:

1. no FP or SIMD instruction is reachable, except the task context transfers of portSAVE_CONTEXT and
   portRESTORE_CONTEXT: a CBZ on the core's FPU-context flag that skips exactly one complete save or restore of Q0-Q31,
   FPSR and FPCR;
2. every C and C++ unit with a reachable function is compiled with -mgeneral-regs-only (compile_commands.json and the
   linker map of the build), so the compiler cannot add SIMD there, including inlined memcpy and memset;
3. each function of TASK_ONLY whose address the image takes has that address taken only in the units its entry names.
   These functions reach FP code; their callers are tasks, which run with their own FP context, the boot code before
   the scheduler starts, or a secondary core's power-on entry at EL3. An entry names the unit that defines the
   function, so a static name that several units define (observe, worker) excludes only that unit's function;
4. the relocations that take the application init hook and main addresses belong to the image's application table
   (apps/os/image-tables.c). A linker bound can equal a function's address without referring to that function.

Each walk verifies that it reaches the IRQ handler and the panic path when present,
and finds the guard on the IRQ context save. Its result records the reachable
function and unit counts. The fault entries are roots as well.

Mutation tests exercise the checker's rules. One witness per rule suffices
because every image uses the same checker. The gate requires witnesses for an
indirect FP instruction, an unguarded context save, a missing compiler flag,
a removed task-only or application exclusion, and an escaped VM callback.
The last three need images with the corresponding exclusion and code or address
reference. The gate reruns the suite when the checker or its disassembly or ELF
parser changes. Each image still has to pass its unmodified walk.
"""
import argparse
import ast
import bisect
import collections
import importlib.util
import io
import json
from pathlib import Path
import re
import runpy
import shlex
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'checks'))
import harness  # noqa: E402,F401  Refuses to run with assertions disabled.
import result_cache  # noqa: E402

# The gate builds whose configuration sets SUNSTONE_IRQ_FP_UNSAVED; main refuses a GATE_RUNS that walks a different set.
GATE_RUNS = [[
    '--walk', '{build:sup}', '--walk', '{build:headset}', '--walk', '{build:os-usb-ledger}',
    '--walk', '{build:resident-stop}', '--walk', '{build:card-profile}', '--walk', '{build:ret-npu-load}',
    '--walk', '{build:ret-gpu}', '--walk', '{build:ret-g2d}', '--walk', '{build:ret-latency}',
    '--walk', '{build:ret-latency-bar}', '--walk', '{build:ret-latency-bar-precise}', '--walk', '{build:ret-latency-npu}',
    '--walk', '{build:ret-radio-scan}', '--walk', '{build:ret-bluetooth-check}', '--walk', '{build:ret-bluetooth-hid-check}',
    '--walk', '{build:ret-bluetooth-hid-sd}', '--walk', '{build:ret-bluetooth-measure}',
    '--walk', '{build:ret-bluetooth-le-links}',
    '--walk', '{build:ret-bluetooth-classic}', '--walk', '{build:ret-bluetooth-classic-audio}',
    '--walk', '{build:ret-bluetooth-classic-hfp}',
    '--walk', '{build:ret-ssh-shell}',
    '--walk', '{build:ret-walks-cached}', '--walk', '{build:ret-walks-uncached}',
    '--walk', '{build:storage-read}', '--walk', '{build:storage-read-p1}', '--walk', '{build:a733-applications}',
    '--walk', '{build:cpu-reliability-model}',
    '--output', '{output}', '--cache', '{cache}/gate-results/irq-general-regs']]
CHECK_INPUTS = ('patches/freertos-smp-asm.patch', 'patches/freertos-mask-returns.patch', 'patches/freertos-latency-asm.patch',
                'patches/freertos-partitioned-port-asm.patch', 'patches/freertos-gpu-call.patch',
                'platform/a733-smp-cached/FreeRTOSConfig.h', 'platform/qemu-os/FreeRTOSConfig.h',
                'platform/a733-smp-cached/platform.c', 'platform/a733-smp-cached/irq_table.c',
                'platform/a733-smp-cached/continue.S', 'kernel/scheduler', 'drivers', 'docs/driver-validation.md',
                # the configuration chain that sets configSS_IRQ_SAVES_FP, and the builds the check discovers it in
                'include/FreeRTOSConfig.h', 'platform/a733-storage-maintenance/FreeRTOSConfig.h',
                'apps/board/FreeRTOSConfig.h', 'apps/camera/FreeRTOSConfig.h', 'apps/hdmi/FreeRTOSConfig.h',
                'CMakeLists.txt', 'cmake', 'tools/gate_images.py', 'tools/integration-gate.py', 'checks/fp-context.S',
                # the application table whose init hook and main the walk excludes
                'apps/os/application.h', 'apps/os/image-tables.c', 'apps/bluetooth-hid-check/bond_disk.c',
                'tools/task-stack-depth.py', 'checks/result_cache.py', 'cmake/source-revision-write.cmake')
VECTORS = ('a733_cached_el1_vectors',)
# Functions that reach FP code and whose addresses only task code, boot code or the secondary cores' EL3 entry uses
# (the application's init hook and main are excluded through ss_application, rule 4, not here):
# (name, the unit that defines it) -> (the units that may take its address, why).
PY_SERVICE = 'apps/os/python-service.c'
APP = 'apps/cpu-npu-concurrency/main.c'
FP_TASK = 'the FP-context task entry of the diagnostic, which creates one per core; check_fp_context (checks/fp-context.S) ' \
          'verifies that its own FP registers survive task switches'
BOND_DISK = 'apps/bluetooth-hid-check/bond_disk.c'
BOND_DISK_IO = ('an in-memory block device callback on the HID check application task’s private FAT32 volume; '
                'only the application task uses that volume through the SDK file API')
TASK_ONLY = {
    ('disk_read', BOND_DISK): ((BOND_DISK,), BOND_DISK_IO),
    ('disk_write', BOND_DISK): ((BOND_DISK,), BOND_DISK_IO),
    ('a733_cpu_secondary_continue', 'continue.S'): (
        ('platform/a733/cpu_entry_native.c',), 'the EL3 continuation that a powered-on secondary core branches to from '
        'a733_cpu_secondary_entry; it parks unless it runs at EL3, and its boot path reaches os_application_prepare'),
    ('a733_cpu_secondary_entry', 'platform/a733/cpu_entry.S'): (
        ('platform/a733/cpu_entry_native.c', 'boot.c', 'boot-supervised.c'), 'the reset entry of the secondary cores, '
        'which the boot code gives the power controller as each core\'s start address; it parks unless it runs at EL3'),
    ('loader', 'apps/os/large_load.c'): (('apps/os/large_load.c',), 'the large-region loader task entry; it hashes '
                                         'with the SHA2 instructions'),
    ('observe', APP): ((APP,), 'the NPU observer of the CPU and NPU load application, registered by its init hook; '
                       'only the NPU service worker task calls it (drivers/npu/npu_service.c worker, '
                       'apps/os/npu-observe.c sample)'),
    ('os_application_prepare', 'apps/os/application.c'): (
        ('apps/os/start.c',), 'the application preparation, which board_application_start calls directly at boot '
        'before the scheduler starts; start.c takes its address only for the failure note'),
    ('sink_consume', 'apps/os/large_load.c'): (('apps/os/large_load.c',), 'the FAT32 sink of the loader task, which '
                                               'it calls from its own reads'),
    ('worker', APP): ((APP,), 'the cpu-gemm task entry of the CPU and NPU load application, which its init hook '
                      'creates'),
    ('worker', 'platform/a733-smp-cached/diagnostic.c'): (('platform/a733-smp-cached/diagnostic.c',), FP_TASK),
    ('worker', 'platform/a733-smp-observe/diagnostic.c'): (('platform/a733-smp-observe/diagnostic.c',), FP_TASK),
    ('main_entry', 'a733-smp-cached-diagnostic.dir/application.c'): (
        ('a733-smp-cached-diagnostic.dir/application.c',), 'the cpu-rel-main task entry of the CPU reliability model '
        '(checks/cpu-reliability-model/application.c), which its init creates'),
    ('task', 'apps/os/ssh.c'): (('apps/os/ssh.c',), 'the SSH service entry, passed to task creation or compared '
        'with a proposed privileged task entry by os_ssh_task_privileged'),
    ('interpreter', PY_SERVICE): ((PY_SERVICE,), 'the Python task entry passed to task creation and compared '
        'by os_python_task_privileged'),
    ('get_byte', PY_SERVICE): ((PY_SERVICE,), 'the input function in the interpreter task-local ss_python_io'),
    ('put_bytes', PY_SERVICE): ((PY_SERVICE,), 'the output function in that same VM invocation'),
    ('relay_task', 'apps/ssh-shell/main.c'): (('apps/ssh-shell/main.c',), 'the relay task entry of the ssh-shell '
                                             'application, which its main creates once the SSH service answers'),
    ('worker', 'apps/cpu-runtime-qualification/reliability.c'): (
        ('apps/cpu-runtime-qualification/reliability.c',), 'the cpu-rel task entry of the CPU reliability '
        'qualification, which its main creates on each worker core'),
}
FP_REGISTER = re.compile(r'^[qdshbv]\d+$')
# The application table (apps/os/application.h): name, init, main; the walk reads init and main.
APPLICATION = 'ss_application'
APPLICATION_ENTRIES = {8: 'init', 16: 'main'}
APPLICATION_TABLE = 'image-tables.c'
BASIC_MUTATIONS = {'indirect-fp', 'unguarded-save', 'compiler-flag'}
MUTATIONS = BASIC_MUTATIONS | {'task-exclusion', 'application-exclusion', 'vm-callback'}


class Image:
    """The functions, code bytes, address-taken functions and units of one linked image."""

    def __init__(self, elf_path, ranges):
        from capstone import Cs, CS_ARCH_ARM64, CS_MODE_ARM
        from elftools.elf.elffile import ELFFile
        self.disassembler = Cs(CS_ARCH_ARM64, CS_MODE_ARM)
        self.disassembler.detail = True
        self.disassembler.skipdata = True
        with elf_path.open('rb') as stream:
            self.read_elf(ELFFile(stream), ranges)

    def read_elf(self, elf, ranges):
        self.code = [(s['sh_addr'], bytearray(s.data())) for s in elf.iter_sections()
                     if s['sh_flags'] & 4 and s['sh_type'] == 'SHT_PROGBITS' and s['sh_size']]
        self.data = [(s['sh_addr'], s.data()) for s in elf.iter_sections()
                     if s['sh_type'] == 'SHT_PROGBITS' and s['sh_flags'] & 2 and not s['sh_flags'] & 4]
        self.names, self.sized, self.address, self.symbols = {}, {}, {}, collections.defaultdict(set)
        self.objects = {}
        self.vector_tables = {}
        for section in elf.iter_sections():
            if section.header.sh_type != 'SHT_SYMTAB':
                continue
            for symbol in section.iter_symbols():
                kind, value = symbol['st_info']['type'], symbol['st_value']
                assert symbol.name not in ('a733_speculation_mitigations', 'a733_cached_el1_bhb_vectors'), symbol.name
                if kind == 'STT_OBJECT' and symbol.name == APPLICATION:
                    self.objects[symbol.name] = (value, symbol['st_size'])
                if kind == 'STT_OBJECT' and symbol.name in VECTORS:
                    self.vector_tables[symbol.name] = (value, symbol['st_size'])
                if not symbol.name or symbol.name.startswith('$') or kind not in ('STT_FUNC', 'STT_NOTYPE') \
                        or not self.in_code(value):
                    continue
                if kind == 'STT_FUNC' or value not in self.names:
                    self.names[value] = symbol.name
                if kind == 'STT_FUNC' and symbol['st_size']:
                    self.sized[value] = symbol['st_size']
                self.address.setdefault(symbol.name, value)
                if kind == 'STT_FUNC':
                    self.symbols[symbol.name].add(value)
        self.starts = sorted(self.names)
        self.functions = set(self.sized)
        self.units = ranges
        self.range_starts = [r[0] for r in ranges]
        self.taken = self.address_taken()
        self.app_relocations = self.application_relocations(elf)

    def data_word(self, address):
        for base, data in self.data:
            if base <= address and address + 8 <= base + len(data):
                return struct.unpack_from('<Q', data, address - base)[0]
        raise AssertionError('no data word at %x' % address)

    def application_entries(self):
        """Function address -> field of the application's init hook and main, read from ss_application."""
        if APPLICATION not in self.objects:
            return {}
        base, size = self.objects[APPLICATION]
        assert size >= max(APPLICATION_ENTRIES) + 8, (APPLICATION, size)
        entries = {}
        for offset, field in APPLICATION_ENTRIES.items():
            value = self.data_word(base + offset)
            if value:
                assert value in self.functions, '%s.%s is %x, not a function' % (APPLICATION, field, value)
                entries[value] = field
        return entries

    def in_code(self, address):
        return any(base <= address < base + len(data) for base, data in self.code)

    def application_relocations(self, elf):
        """The linked references to application entry points that take their address."""
        from elftools.elf.enums import ENUM_RELOC_TYPE_AARCH64

        entries = self.application_entries()
        if not entries:
            return {}
        direct = {ENUM_RELOC_TYPE_AARCH64['R_AARCH64_' + name]
                  for name in ('NONE', 'CALL26', 'JUMP26', 'CONDBR19', 'TSTBR14')}
        locations = collections.defaultdict(set)
        for section in elf.iter_sections(type='SHT_RELA'):
            if not elf.get_section(section['sh_info'])['sh_flags'] & 2:
                continue
            symbols = elf.get_section(section['sh_link'])
            for relocation in section.iter_relocations():
                if relocation['r_info_type'] in direct:
                    continue
                symbol = symbols.get_symbol(relocation['r_info_sym'])
                if symbol['st_info']['type'] not in ('STT_FUNC', 'STT_SECTION'):
                    continue
                address = symbol['st_value'] + relocation['r_addend']
                if address in entries:
                    locations[address].add(relocation['r_offset'])
        base, _ = self.objects[APPLICATION]
        for offset, field in APPLICATION_ENTRIES.items():
            address = self.data_word(base + offset)
            if address:
                assert base + offset in locations[address], 'missing relocation for %s.%s' % (APPLICATION, field)
        return locations

    def words(self, address, size):
        for base, data in self.code:
            if base <= address < base + len(data):
                return bytes(data[address - base:min(address - base + size, len(data))])
        return b''

    def patch(self, address, word):
        for base, data in self.code:
            if base <= address < base + len(data):
                data[address - base:address - base + 4] = struct.pack('<I', word)
                return
        raise AssertionError(hex(address))

    def extent(self, address):
        """A sized function's own size; for an assembly label, the bytes up to the next symbol."""
        if address in self.sized:
            return self.sized[address]
        index = bisect.bisect_right(self.starts, address)
        following = self.starts[index] if index < len(self.starts) else address + 0x1000
        return min(following, next(base + len(data) for base, data in self.code if base <= address < base + len(data))) - address

    def name(self, address):
        return self.names.get(address, hex(address))

    def defined(self, name, unit):
        """The addresses of the functions called name that unit defines."""
        return {a for a in self.symbols.get(name, ()) if unit in (self.unit(a) or '')}

    def unit(self, address):
        index = bisect.bisect_right(self.range_starts, address) - 1
        if index >= 0 and address < self.units[index][1]:
            return self.units[index][2]
        return None

    def address_taken(self):
        """Function address -> the units that take it: 8-byte data words, ADR, and ADRP with ADD."""
        taken = collections.defaultdict(set)
        for base, data in self.data:
            for offset in range(0, len(data) - 7, 8):
                value = struct.unpack_from('<Q', data, offset)[0]
                if value in self.functions:
                    taken[value].add(self.unit(base + offset))
        from capstone import arm64
        for address, size in self.sized.items():
            pages = {}
            for instruction in self.disassembler.disasm(self.words(address, size), address):
                if instruction.id == 0:  # data that SKIPDATA steps over
                    continue
                operands = instruction.operands
                if instruction.mnemonic == 'adrp':
                    pages[operands[0].reg] = operands[1].imm
                    continue
                value = None
                if instruction.mnemonic == 'adr':
                    value = operands[1].imm
                elif instruction.mnemonic == 'add' and len(operands) == 3 and operands[2].type == arm64.ARM64_OP_IMM \
                        and operands[1].reg in pages:
                    value = pages[operands[1].reg] + operands[2].imm
                if value in self.functions:
                    taken[value].add(self.unit(address))
        return taken


def map_ranges(text, archive_link):
    """Input section ranges of the linker map: (start, end, unit path or library member)."""
    members = collections.defaultdict(set)
    for line in archive_link.splitlines():
        words = shlex.split(line)
        archive = next((w for w in words if Path(w).name == 'libsunstone-app.a'), None)
        if archive:
            for unit in words[words.index(archive) + 1:]:
                members[f'{archive}({Path(unit).name})'].add(unit)
    ranges = []
    for line in text.splitlines():
        match = re.match(r'\s*([0-9a-f]+)\s+[0-9a-f]+\s+([0-9a-f]+)\s+\d+\s+(\S+?):\((\S+)\)', line)
        if match and int(match.group(2), 16):
            start = int(match.group(1), 16)
            unit = match.group(3)
            candidates = members.get(unit, ())
            ranges.append((start, start + int(match.group(2), 16),
                           next(iter(candidates)) if len(candidates) == 1 else unit))
    return sorted(ranges)


def is_fp(disassembler, instruction):
    from capstone import arm64
    if set(instruction.groups) & {arm64.ARM64_GRP_FPARMV8, arm64.ARM64_GRP_NEON}:
        return True
    if any(o.type == arm64.ARM64_OP_REG and FP_REGISTER.match(disassembler.reg_name(o.reg) or '') for o in instruction.operands):
        return True
    return instruction.mnemonic in ('mrs', 'msr') and re.search(r'\bfp[cs]r\b', instruction.op_str) is not None


def context_transfers(disassembler, instructions):
    """Addresses of the guarded task FP context saves and restores: CBZ over one complete transfer of Q0-Q31, FPSR, FPCR."""
    allowed = set()
    for index, instruction in enumerate(instructions):
        if instruction.mnemonic != 'cbz':
            continue
        target = int(instruction.op_str.split('#')[-1], 16)
        block = []
        for following in instructions[index + 1:]:
            if following.address >= target:
                break
            block.append(following)
        if not block or block[-1].address + 4 != target:
            continue
        registers, status, other = [], set(), False
        for item in block:
            text = item.op_str.replace(' ', '')
            if item.mnemonic in ('stp', 'ldp') and re.match(r'^q\d+,q\d+,\[sp', text):
                registers += [int(r) for r in re.findall(r'q(\d+)', text)]
            elif item.mnemonic in ('mrs', 'msr') and re.search(r'fp[cs]r', text):
                status.add(re.search(r'fp[cs]r', text).group(0))
            elif not (item.mnemonic in ('stp', 'ldp') and re.match(r'^w9,w10,\[sp', text)):
                other = True
        if not other and sorted(registers) == list(range(32)) and status == {'fpcr', 'fpsr'}:
            allowed.update(item.address for item in block)
    return allowed


BRANCHES = ('b', 'bl', 'cbz', 'cbnz', 'tbz', 'tbnz')


def instructions_from(image, address):
    """A sized function's instructions; for an assembly label, those reached from it by fall-through and by branches
    to addresses that start no symbol, so that code after an ERET (the port's unused weak handler) is not counted."""
    if address in image.sized:
        return list(image.disassembler.disasm(image.words(address, image.sized[address]), address)), set()
    found, pending, entered = {}, [address], set()
    while pending:
        at = pending.pop()
        while at not in found and image.in_code(at):
            if at != address and at in image.names:
                entered.add(at)  # falls or branches into another symbol: an edge to it
                break
            instruction = next(image.disassembler.disasm(image.words(at, 4), at), None)
            if instruction is None:
                break
            found[at] = instruction
            mnemonic, text = instruction.mnemonic, instruction.op_str
            if instruction.id == 0 or mnemonic in ('eret', 'ret', 'br'):
                break
            if (mnemonic in BRANCHES[2:] or mnemonic.startswith('b.')) and '#' in text:
                pending.append(int(text.split('#')[-1], 16))
            if mnemonic == 'b':
                at = int(text.split('#')[-1], 16)
                continue
            at += 4
    return [found[a] for a in sorted(found)], entered


def scan(image, address, cache):
    """(direct targets, indirect branch sites, FP instruction sites) of the function or label at address."""
    if address in cache:
        return cache[address]
    instructions, entered = instructions_from(image, address)
    inside = {i.address for i in instructions}
    allowed = context_transfers(image.disassembler, instructions)
    targets, indirect, fp = set(entered), [], []
    for instruction in instructions:
        mnemonic, text = instruction.mnemonic, instruction.op_str
        if instruction.id == 0:  # data that SKIPDATA steps over
            continue
        if is_fp(image.disassembler, instruction) and instruction.address not in allowed:
            fp.append('%x: %s %s' % (instruction.address, mnemonic, text))
        if mnemonic in BRANCHES or mnemonic.startswith('b.'):
            if '#' in text:
                target = int(text.split('#')[-1], 16)
                if target not in inside and (address in image.sized and not address <= target < address + image.sized[address]
                                             or address not in image.sized):
                    targets.add(target)
        elif mnemonic in ('br', 'blr'):
            indirect.append('%x: %s %s' % (instruction.address, mnemonic, text))
    cache[address] = (targets, indirect, fp)
    return cache[address]


def vector_entries(image):
    """Walk the slots of the installed EL1 vector table to the first named branch targets."""
    tables = VECTORS
    assert set(image.vector_tables) == set(tables), image.vector_tables
    bases = set()
    for name in tables:
        base, size = image.vector_tables[name]
        assert base % 2048 == 0 and size == 2048, (name, hex(base), size)
        bases.add(base)
    roots, seen, pending = set(), set(), [base + 0x80 * slot for base in bases for slot in range(16)]
    while pending:
        at = pending.pop()
        while at not in seen:
            seen.add(at)
            if at not in bases and at in image.names and not image.name(at).startswith('.'):
                roots.add(at)
                break
            instruction = next(image.disassembler.disasm(image.words(at, 4), at), None)
            assert instruction is not None, 'undecodable vector code at %x' % at
            mnemonic, text = instruction.mnemonic, instruction.op_str
            if mnemonic in ('eret', 'ret'):
                break
            if mnemonic in ('br', 'blr'):
                raise AssertionError('indirect branch in the vector code at %x' % at)
            if mnemonic == 'bl' or mnemonic.startswith('b.') or mnemonic in ('cbz', 'cbnz', 'tbz', 'tbnz'):
                pending.append(int(text.split('#')[-1], 16))
            if mnemonic == 'b':
                at = int(text.split('#')[-1], 16)
                continue
            at += 4
    return roots


def vm_unit(unit):
    if not unit or not unit.startswith('CMakeFiles/sunstone-a733-os-ssh.dir/'):
        return False
    return '/micropython-1.29.0/' in unit or '/runtime/micropython/' in unit


def vm_boundary(image, map_text):
    """Closed VM call and data interface. LLD includes archive members and data relocations in --cref.

    Calls *out* can copy bytes, allocate, unwind, follow logs or read registry snapshots. None installs a
    callback. The port's typed I/O and file callbacks move bytes and status, and live only on the VM task.
    Calls *in* pass through the task and its I/O hooks. An external reference to a method table or another
    VM symbol would let a kernel indirect call obtain a VM function, so check the defining and using
    objects of every symbol. Internal function pointers can then be omitted from the IRQ candidate set.
    The walk still follows every direct branch and fails if it enters a VM unit by any route.
    """
    if 'ss_python_run' not in image.address:
        return set(), []
    _, marker, table = map_text.partition('Cross Reference Table\n')
    if not marker:
        return set(), ['no cross-reference table for the linked MicroPython port']
    exports = {'ss_python_run', 'ss_python_io_events'}
    imports = set('calloc free setjmp longjmp snprintf memchr memcmp memcpy memmove memset strchr '
                  'strcmp strlen strncmp ss_log_batch ss_log_next ss_log_subsystem_name os_log_arm os_log_disarm '
                  'ss_obs_close ss_obs_next ss_obs_open ss_obs_read ss_obs_schema'.split())
    seen_exports, problems = set(), []
    name, owner = '', None
    for line in table.splitlines():
        if not line.strip():
            continue
        if not line[0].isspace():
            name, owner = line.rsplit(None, 1)
            name = name.strip()
            continue
        user = line.strip()
        if vm_unit(owner) and not vm_unit(user):
            if name in exports and user.endswith('/' + PY_SERVICE + '.obj'):
                seen_exports.add(name)
            else:
                problems.append(f'{user} references private VM symbol {name}')
        elif vm_unit(user) and not vm_unit(owner) and name not in imports:
            problems.append(f'MicroPython references {name} outside its checked task interface')
    if seen_exports != exports:
        problems.append('the map does not show the VM entry and event calls from ' + PY_SERVICE)
    private = set()
    for address, users in image.taken.items():
        if vm_unit(image.unit(address)):
            if all(vm_unit(unit) for unit in users):
                private.add(address)
            else:
                problems.append(f'address of {image.name(address)} escapes its VM function tables')
    return private, problems


def walk(image, task_only, cache, applications=True, private=(), indirect_calls=True):
    """Reachable function -> (the caller it was first reached from, how)."""
    excluded = {a for name, unit in task_only for a in image.defined(name, unit)}
    if applications:
        excluded |= set(image.application_entries())
    excluded.update(private)
    candidates = sorted(a for a in image.taken if a not in excluded)
    seen, stack, indirect_done = {}, [(root, None, 'vector') for root in sorted(vector_entries(image))], not indirect_calls
    while stack:
        address, parent, how = stack.pop()
        if address in seen:
            continue
        seen[address] = (parent, how)
        targets, indirect, _ = scan(image, address, cache)
        stack.extend((t, address, 'direct') for t in targets if image.in_code(t))
        if indirect and not indirect_done:
            indirect_done = True
            stack.extend((t, address, 'indirect') for t in candidates)
    return seen


def reaches_fp(image, address, cache):
    """Whether the function at address, or a function its direct branches and calls reach, uses FP."""
    seen, stack = set(), [address]
    while stack:
        at = stack.pop()
        if at in seen:
            continue
        seen.add(at)
        targets, _, fp = scan(image, at, cache)
        if fp:
            return True
        stack.extend(t for t in targets if image.in_code(t))
    return False


def chain(image, seen, address, limit=8):
    names = []
    while address is not None and len(names) < limit:
        names.append(image.name(address) + (' (indirect)' if seen[address][1] == 'indirect' else ''))
        address = seen[address][0]
    return ' <- '.join(names)


def fp_problems(image, seen, cache):
    found = []
    for address in sorted(seen):
        fp = scan(image, address, cache)[2]
        if fp:
            found.append('%s uses FP or SIMD registers in exception context (%s): %s' %
                         (image.name(address), '; '.join(fp[:3]), chain(image, seen, address)))
    return found


def compiled_unit(unit):
    return unit and '.a(' not in unit and re.search(r'\.(c|cc|cpp|cxx)\.obj$', unit)


def unit_problems(image, seen, flags):
    """Reachable functions of C and C++ units compiled without -mgeneral-regs-only."""
    found = []
    units = {unit for address in seen if compiled_unit(unit := image.unit(address))}
    for unit in sorted(units):
        arguments = flags[unit]
        assert arguments is not None, 'no compile command for %s' % unit
        if '-mgeneral-regs-only' not in arguments:
            found.append('%s is reachable from an exception vector but is not compiled with -mgeneral-regs-only' % unit)
    return found, units


def task_only_problems(image, task_only, cache):
    """Each TASK_ONLY function present has its address taken only in its declared units."""
    found = []
    for (name, defined), (allowed, _) in task_only.items():
        for address in image.defined(name, defined):
            for unit in image.taken.get(address, ()):
                if not unit or not any(part in unit for part in allowed):
                    found.append('%s is task-only, but %s takes its address' % (name, unit))
    return found


def application_problems(image):
    """The application's init hook and main have their addresses taken only in the application table."""
    found = []
    for address, field in sorted(image.application_entries().items()):
        for unit in {image.unit(site) for site in image.app_relocations[address]}:
            if not unit or APPLICATION_TABLE not in unit:
                found.append('%s, the application %s, has its address taken in %s' % (image.name(address), field, unit))
    return found


def check(elf, map_text, ranges, flags, task_only=TASK_ONLY, mutate=None, applications=True):
    image = Image(elf, ranges)
    if mutate:
        mutate(image)
    cache = {}
    private, found = vm_boundary(image, map_text)
    seen = walk(image, task_only, cache, applications, private)
    found += [f'exception path enters task-only VM: {chain(image, seen, a)}' for a in seen if vm_unit(image.unit(a))]
    found += fp_problems(image, seen, cache)
    units_found, units = unit_problems(image, seen, flags)
    found += units_found + task_only_problems(image, task_only, cache) + application_problems(image)
    return image, seen, units, found, cache


def port_setting(entry):
    """configSS_IRQ_SAVES_FP as the compile command of one FreeRTOS port assembly unit defines it: '0', '1', or None
    for the unpatched port, whose IRQ entry has never saved the FP registers."""
    arguments = shlex.split(entry['command']) if 'command' in entry else list(entry['arguments'])
    at = arguments.index('-o')
    arguments = [a for a in arguments[:at] + arguments[at + 2:] if a != '-c'] + ['-E', '-dM', '-o', '-']
    macros = subprocess.run(arguments, cwd=entry['directory'], capture_output=True, text=True, check=True).stdout
    match = re.search(r'^#define configSS_IRQ_SAVES_FP (\S+)$', macros, re.M)
    return match.group(1) if match else None


def link_arguments(build, link):
    """Read CMake's link command including any generated response files."""
    arguments = []
    for word in shlex.split(link.read_text()):
        if word.startswith('@'):
            arguments.extend(shlex.split((build / word[1:]).read_text()))
        else:
            arguments.append(word)
    return arguments


def linked_images(build, commands):
    """(target, ELF, linker map, port setting) of each executable the build configures that links a port assembly unit,
    from compile_commands.json and the link commands CMake writes (CMakeFiles/TARGET.dir/link.txt)."""
    ports = {entry['output']: entry for entry in commands if entry['file'].endswith('/portASM.S')}
    settings, found = {}, []
    links = sorted((build / 'CMakeFiles').glob('*.dir/link.txt'))
    assert links, 'no link commands in %s: the check reads the link.txt files of the Unix Makefiles generator' % build
    for link in links:
        words = link_arguments(build, link)
        linked = [w for w in words if w in ports]
        if not linked:
            continue
        for word in linked:
            if word not in settings:
                settings[word] = port_setting(ports[word])
        values = {settings[word] for word in linked}
        assert len(values) == 1 and '-o' in words, (link, values)
        maps = [w[len('-Wl,-Map,'):] for w in words if w.startswith('-Wl,-Map,')]
        found.append((link.parent.name[:-len('.dir')], build / words[words.index('-o') + 1],
                      build / maps[0] if maps else None, values.pop()))
    return found


def relocation_image(build, target, original, scratch):
    """Relink for the audit and verify that the loadable code and data match."""
    from elftools.elf.elffile import ELFFile

    with original.open('rb') as stream:
        elf = ELFFile(stream)
        table = elf.get_section_by_name('.symtab')
        if not table or not table.get_symbol_by_name(APPLICATION):
            return original
        loaded = harness.load_segments(elf)
    audited = scratch / original.name
    link = build / 'CMakeFiles' / (target + '.dir') / 'link.txt'
    words = [w if not w.startswith('-Wl,-Map,') else '-Wl,-Map,' + str(scratch / 'image.map')
             for w in link_arguments(build, link)]
    words[words.index('-o') + 1] = str(audited)
    subprocess.run([*words, '-Wl,--emit-relocs'], cwd=build, check=True)
    stack_sizes = runpy.run_path(str(ROOT / 'tools/task-stack-depth.py'))
    stack_sizes['carry_linked_sizes'](original, audited)
    with audited.open('rb') as stream:
        assert harness.load_segments(ELFFile(stream)) == loaded, 'Relinking changed the load segments of %s' % original
    return audited


UNSAVED = re.compile(r'^-DSUNSTONE_IRQ_FP_UNSAVED(:BOOL)?=(ON|1|TRUE|YES|Y)$', re.I)


def gate_builds():
    """Shipping image recipes and OS variants, and whether they set SUNSTONE_IRQ_FP_UNSAVED."""
    spec = importlib.util.spec_from_file_location('gate_images', ROOT / 'tools/gate_images.py')
    images = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(images)
    tree = ast.parse((ROOT / 'tools/integration-gate.py').read_text())
    variants = next(ast.literal_eval(node.value) for node in tree.body if isinstance(node, ast.Assign)
                    and any(isinstance(t, ast.Name) and t.id == 'VARIANTS' for t in node.targets))
    sets = lambda flags: any(UNSAVED.match(flag) for flag in flags)  # noqa: E731
    return {**{name: sets(recipe['configure']) for name, recipe in images.IMAGES.items()
               if '-DSUNSTONE_STACK_KCFI_ANALYSIS=ON' not in recipe['configure']},
            **{name: sets(options) for name, options in variants.items()}}


def cache_sets_unsaved(build):
    """Whether the CMake cache of a build has SUNSTONE_IRQ_FP_UNSAVED on."""
    cache = (build / 'CMakeCache.txt').read_text()
    return re.search(r'^SUNSTONE_IRQ_FP_UNSAVED:BOOL=(ON|1|TRUE|YES)$', cache, re.M | re.I) is not None


def mutation_tests(inputs, image, seen, guard, reaching, cache, refused):
    """Run each outstanding mutation on an image that can expose its result."""
    if 'indirect-fp' not in refused:
        direct = walk(image, TASK_ONLY, cache, indirect_calls=False)
        victim = next((a for a in sorted(seen) if a not in direct and seen[a][1] == 'indirect' and a in image.sized
                       and '.c.obj' in (image.unit(a) or '')), None)
        if victim is not None:
            _, _, _, bad, _ = check(*inputs, mutate=lambda i: i.patch(victim, 0x9e6703e0))
            assert any(line.startswith(image.name(victim) + ' uses FP') for line in bad), (image.name(victim), bad[:3])
            refused['indirect-fp'] = 'planted FMOV in %s' % image.name(victim)
    if 'unguarded-save' not in refused:
        _, _, _, bad, _ = check(*inputs, mutate=lambda i: i.patch(guard, 0xd503201f))
        assert any(line.startswith('FreeRTOS_IRQ_Handler uses FP') for line in bad), bad[:3]
        refused['unguarded-save'] = 'unguarded the context save at %x' % guard
    if 'compiler-flag' not in refused:
        unit = image.unit(image.address['vApplicationIRQHandler'])
        flags = inputs[-1]
        if '-mgeneral-regs-only' in (flags.get(unit) or ()):
            changed = dict(flags)
            changed[unit] = [arg for arg in flags[unit] if arg != '-mgeneral-regs-only']
            _, _, _, bad, _ = check(*inputs[:-1], changed)
            assert any('-mgeneral-regs-only' in line and unit in line for line in bad), bad[:3]
            refused['compiler-flag'] = 'removed -mgeneral-regs-only from %s' % unit
    if 'task-exclusion' not in refused:
        key = next((key for key in reaching if
                    any(reaches_fp(image, a, cache) for a in image.defined(*key) & image.taken.keys())), None)
        if key is not None:
            reduced = {k: v for k, v in TASK_ONLY.items() if k != key}
            _, _, _, bad, _ = check(*inputs, task_only=reduced)
            assert any('uses FP' in line for line in bad), (key, bad[:3])
            refused['task-exclusion'] = 'dropped the task-only entry of %s (%s)' % key
    if 'application-exclusion' not in refused and image.application_entries():
        _, _, _, bad, _ = check(*inputs, applications=False)
        if bad:
            assert any('uses FP' in line or '-mgeneral-regs-only' in line for line in bad), bad[:3]
            refused['application-exclusion'] = 'dropped the exclusion of the application entries (%s)' % ', '.join(
                sorted(image.name(a) for a in image.application_entries()))
    if 'vm-callback' not in refused and 'ss_python_run' in image.address:
        callback = next((a for a in image.taken if vm_unit(image.unit(a))), None)
        if callback is not None:
            def escaped_callback(mutant):
                mutant.taken[callback].add('kernel/irq-handler.c.obj')
            _, _, _, bad, _ = check(*inputs, mutate=escaped_callback)
            assert any('escapes its VM' in line for line in bad), bad[:3]
            refused['vm-callback'] = 'VM callback address taken by the IRQ handler'


def prove(elf, map_text, ranges, flags, refused):
    """Prove the exception path of one image and exercise uncovered mutation rules."""
    inputs = (elf, map_text, ranges, flags)
    image, seen, units, found, cache = check(*inputs)
    assert not found, '%s:\n%s' % (elf, '\n'.join(found[:20]))
    irq = image.address['FreeRTOS_IRQ_Handler']
    assert irq in seen and image.address.get('vApplicationIRQHandler') in seen, 'the walk misses the IRQ handler'
    assert 'platform_panic' not in image.address or image.address['platform_panic'] in seen, \
        'the walk misses the panic path'
    instructions = list(image.disassembler.disasm(image.words(irq, image.extent(irq)), irq))
    guard = next((i.address for i in instructions
                  if i.mnemonic == 'cbz' and context_transfers(image.disassembler, list(image.disassembler.disasm(
                      image.words(i.address, 0x60), i.address)))), None)
    assert guard is not None, 'the IRQ context save is missing its guard'
    transfers = sum(len(context_transfers(image.disassembler, list(image.disassembler.disasm(
        image.words(a, image.extent(a)), a)))) for a in seen if a in image.names and
        image.name(a) in ('FreeRTOS_IRQ_Handler', 'FreeRTOS_SWI_Handler'))
    assert transfers and units, 'the walk found no context transfers or compiled C/C++ units'
    reaching = sorted(key for key in TASK_ONLY if image.defined(*key) & image.taken.keys())
    mutation_tests(inputs, image, seen, guard, reaching, cache, refused)
    return {'functions': len(seen), 'units': len(units), 'context_transfers': transfers,
            'address_taken': len(image.taken), 'task_only_present': ['%s (%s)' % key for key in reaching],
            'application_entries': sorted('%s (%s)' % (image.name(a), f) for a, f in image.application_entries().items())}


def checker_identity():
    import capstone
    import elftools

    files = [Path(__file__), Path(harness.__file__), Path(result_cache.__file__),
             ROOT / 'tools/task-stack-depth.py', Path(capstone._cs._name)]
    for module in (capstone, elftools):
        files.extend(sorted(Path(module.__file__).parent.rglob('*.py')))
    return result_cache.key(sys.version, *(result_cache.file_digest(path) for path in files))


def compile_entries(commands):
    return {(Path(entry['directory']) / entry['output']).resolve(): entry for entry in commands if entry.get('output')}


def elf_identity(path):
    """Hash the ELF without its Git revision record when the walk cannot observe it."""
    from elftools.elf.elffile import ELFFile

    data = path.read_bytes()
    with io.BytesIO(data) as stream:
        elf = ELFFile(stream)
        symbols = elf.get_section_by_name('.symtab')
        revisions = symbols.get_symbol_by_name('a733_source_revision') if symbols else None
        if revisions and len(revisions) == 1:
            offset = revision_offset(elf, symbols, revisions[0], data)
            if offset is not None:
                full = memoryview(data)
                return result_cache.key(full[:offset], full[offset + 48:])
    return result_cache.key(data)


def revision_offset(elf, symbols, revision, data):
    """Locate complete data words that cannot name code or supply an application entry."""
    index = revision['st_shndx']
    if revision['st_info']['type'] != 'STT_OBJECT' or revision['st_size'] != 48 or not isinstance(index, int):
        return None
    section = elf.get_section(index)
    start = revision['st_value']
    relative = start - section['sh_addr']
    if (section['sh_type'] != 'SHT_PROGBITS' or section['sh_flags'] & (2 | 4 | 2048) != 2
            or relative % 8 or not 0 <= relative <= section['sh_size'] - 48):
        return None
    offset = section['sh_offset'] + relative
    record = data[offset:offset + 48]
    if not re.fullmatch(rb'SRV1[0-9a-f]{40}[01]{2}', record[:46]) or record[46:] != bytes(2):
        return None
    for application in symbols.get_symbol_by_name(APPLICATION) or ():
        base = application['st_value']
        if base < start + 48 and start < base + application['st_size']:
            return None
    words = [word for word, in struct.iter_unpack('<Q', record)]
    for number, other in enumerate(elf.iter_sections()):
        if (number != index and other['sh_type'] != 'SHT_NOBITS'
                and other['sh_offset'] < offset + 48 and offset < other['sh_offset'] + other['sh_size']):
            return None
        if other['sh_type'] == 'SHT_PROGBITS' and other['sh_flags'] & 4:
            address, size = other['sh_addr'], other['sh_size']
            if any(address <= word < address + size for word in words):
                return None
    return offset


def image_proof(build, elf, map_path, audit, entries, identity, directory, refused):
    map_text = map_path.read_text()
    archive_link = build / 'CMakeFiles' / (elf.stem + '-application.dir') / 'link.txt'
    archive_text = archive_link.read_text() if archive_link.is_file() else ''
    ranges = map_ranges(map_text, archive_text)
    mapped = {unit: entries.get((build / unit).resolve())
              for unit in {unit for _, _, unit in ranges if compiled_unit(unit)}}
    # The relink verifies the original load segments before looking up the audit result.
    key = result_cache.key(identity, elf_identity(audit), map_text, archive_text, json.dumps(mapped, sort_keys=True))
    # A saved walk by itself cannot supply a missing mutation witness.
    saved = result_cache.read(directory, key) if directory and MUTATIONS <= refused.keys() else None
    if saved and all(isinstance(saved.get(name), int) and saved[name] > 0
                     for name in ('functions', 'units', 'context_transfers')):
        return saved, key, True
    flags = {unit: shlex.split(entry['command']) if entry else None for unit, entry in mapped.items()}
    result = prove(audit, map_text, ranges, flags, refused)
    if directory:
        result_cache.write(directory, key, result)
    return result, key, False


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--walk', action='append', type=Path, required=True,
                        help='a gate build that sets SUNSTONE_IRQ_FP_UNSAVED, configured with compile_commands.json '
                             'and built: every executable it links with configSS_IRQ_SAVES_FP 0 is walked')
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--cache', type=Path, help='reuse passing walks and require all mutation witnesses for the gate')
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    named = {m.group(1) for at, part in enumerate(GATE_RUNS[0][1:], 1) if GATE_RUNS[0][at - 1] == '--walk'
             for m in re.finditer(r'\{build:([A-Za-z0-9_-]+)\}', part)}
    setting = {name for name, unsaved in gate_builds().items() if unsaved}
    assert setting == named, ('GATE_RUNS must walk exactly the gate builds that set SUNSTONE_IRQ_FP_UNSAVED: it walks %s, '
                              'and %s set it' % (sorted(named), sorted(setting)))
    identity = checker_identity() if args.cache else ''
    mutation_key = result_cache.key(identity, 'mutation witnesses')
    refused = result_cache.read(args.cache, mutation_key) if args.cache else None
    refused = refused or {}
    reuse_mutations = MUTATIONS <= refused.keys()
    results, configured, walked = [], {}, set()
    for build in args.walk:
        assert (build / 'compile_commands.json').is_file(), 'no compile_commands.json in %s' % build
        assert cache_sets_unsaved(build), '%s does not set SUNSTONE_IRQ_FP_UNSAVED' % build
        commands = json.loads((build / 'compile_commands.json').read_text())
        entries = compile_entries(commands)
        for target, elf, map_path, value in linked_images(build, commands):
            if value != '0':
                continue
            configured.setdefault(target, set()).add(str(build))
            if not elf.is_file():
                continue
            assert map_path and map_path.is_file(), 'no linker map for %s' % elf
            with tempfile.TemporaryDirectory(dir=args.output) as scratch:
                audit = relocation_image(build, target, elf, Path(scratch).resolve())
                result, key, reused = image_proof(build, elf, map_path, audit, entries, identity, args.cache, refused)
            results.append(dict(result, image=str(elf), target=target, build=str(build), key=key, reused=reused))
            print('%s: %d functions reachable from the EL1 vectors, %d units built with -mgeneral-regs-only, '
                  '%d guarded context transfer instructions%s' %
                  (elf.name, result['functions'], result['units'], result['context_transfers'],
                   ' (cached)' if reused else ''), flush=True)
            walked.add(target)
    unwalked = sorted(set(configured) - walked)
    assert not unwalked, ('these executables link a port with configSS_IRQ_SAVES_FP 0, but no build given to the check '
                          'built them: %s' % ', '.join(unwalked))
    required = MUTATIONS if args.cache else BASIC_MUTATIONS
    assert required <= refused.keys(), ('no image demonstrated these checker mutations: %s' %
                                        ', '.join(sorted(required - refused.keys())))
    if args.cache:
        if not reuse_mutations:
            result_cache.write(args.cache, mutation_key, refused)
    (args.output / 'mutations.json').write_text(json.dumps(refused, indent=1))
    for name, witness in refused.items():
        print('PASS mutation %s: %s%s' % (name, witness, ' (cached)' if reuse_mutations else ''))
    (args.output / 'result.json').write_text(json.dumps(results, indent=1))
    print('PASS exception code uses general registers only in %d images of %d executables with configSS_IRQ_SAVES_FP 0'
          % (len(results), len(walked)))


if __name__ == '__main__':
    main()
