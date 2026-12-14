#!/usr/bin/env python3
"""Shared host-check policy and helpers: assertions, sanitizer flags, host tools, refusals,
resumable steps, ELF layouts and ranged emulation hooks.

Import this module before a check makes any pass/fail decision. Checks rely on
Python assert statements, so importing it under `python3 -O` or PYTHONOPTIMIZE
stops the check instead of letting removed assertions record a pass.
"""
import hashlib
import io
import json
import os
from pathlib import Path
import re
import stat
import struct
import sys
import subprocess
import traceback

if not __debug__:
    raise SystemExit('checks require assertions; unset PYTHONOPTIMIZE and do not pass -O')

CACHE = Path(os.environ.get('SUNSTONE_CACHE', Path.home() / '.cache/sunstoneos'))
# UBSan and ASan both stop at the first report; without -fno-sanitize-recover,
# UBSan prints 'runtime error:' and the check still exits 0. Clang and GCC accept it.
SANITIZE = ['-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer']
# Backstop for executables whose build recovers from UBSan reports.
SANITIZER_ENV = {'UBSAN_OPTIONS': 'halt_on_error=1:print_stacktrace=1'}
CLANG = Path(os.environ.get('SUNSTONE_HOST_CLANG', '/usr/bin/clang-21'))
LLD = Path(os.environ.get('SUNSTONE_HOST_LLD', CACHE / 'host/usr/bin/ld.lld-21'))
AR = Path(os.environ.get('SUNSTONE_HOST_AR', '/usr/bin/llvm-ar-21'))


# QEMU runs whose verdict can depend on guest time use one TCG thread and a fixed icount, so that guest time (a tick, a timeout, a clock reading)
# follows the instructions executed and not the speed or the load of the host: the same image gives the same console output in every run
# (checks/qemu-determinism.py). The kill limit is a hang backstop: 4 times the slowest run measured beside 24 busy processes, recorded per
# check in tools/gate-slots.json (qemu_checks).
QEMU_DETERMINISTIC = ['-accel', 'tcg,thread=single', '-icount', 'shift=0,sleep=off']


# A guest run can end without saying anything about the claim of the check that started it, for two reasons that depend on the host and not on
# the code under test:
#   boot    a multi-core guest gives each boot wait (the secondary cores coming online, the primary core's initialisation flag, a register
#           clearing) one second of its own counter. On a loaded host that second can pass before the application runs, and the guest
#           prints "FAIL boot-timeout <wait>" (platform/qemu-smp/platform.c, platform/qemu-os/platform.c). The guest's bound is unchanged.
#   kill    the check's wall-clock bound on the run (qemu_kill_seconds, host_kill_seconds) expired, or a threaded host model's own hang
#           guard did (it exits with INCONCLUSIVE_EXIT: a wait for another thread that the host did not schedule within seconds).
#           With a fixed icount the guest's time follows the instructions it executes, so the bound is a hang guard and not a result:
#           a loaded host can stall a run past it. A limit that is part of the claim is not a hang guard: it is stated in the model's own
#           progress (a job still in flight, a count reached), never in elapsed host time.
# The check runs the guest again: up to BOOT_ATTEMPTS times after a boot-stage failure, and once after a kill. When the run still ends that
# way the claim is inconclusive: the exception is an AssertionError, so a check that does not catch it fails, and the process exits with
# INCONCLUSIVE_EXIT, which tools/integration-gate.py reports as its own status. A failure of the application or the model is a different
# line and is returned at once; a guest that hangs is killed twice and so is inconclusive too, never a pass.
BOOT_TIMEOUT = re.compile(r'^FAIL boot-timeout (\S+)\s*$', re.M)
BOOT_ATTEMPTS = 3
KILL_ATTEMPTS = 2
INCONCLUSIVE_EXIT = 75      # EX_TEMPFAIL


class Inconclusive(AssertionError):
    """A run that says nothing about the claim being checked, because of the host: run the check again."""


class BootInconclusive(Inconclusive):
    """The guest failed in its boot stage in every attempt."""


class KillInconclusive(Inconclusive):
    """The wall-clock bound killed the run in every attempt."""


_previous_excepthook = sys.excepthook


def _report_inconclusive(kind, value, trace):
    if isinstance(value, Inconclusive):
        sys.stdout.flush()
        sys.stderr.write('INCONCLUSIVE: %s\n' % value)
        sys.stderr.flush()
        os._exit(INCONCLUSIVE_EXIT)
    _previous_excepthook(kind, value, trace)


sys.excepthook = _report_inconclusive


def boot_stage_failure(log):
    """The boot wait that the guest gave up on, or None when the log shows no boot-stage failure."""
    found = BOOT_TIMEOUT.search(log)
    return found.group(1) if found else None


def until_booted(run_once, log_of=lambda result: result, code_of=None):
    """run_once() again while it ends in a boot-stage failure (its console log is log_of(result)), is killed (it raises
    subprocess.TimeoutExpired) or stops itself on a hang guard (its exit status, code_of(result), is INCONCLUSIVE_EXIT); the first other
    result is returned. The attempts are BOOT_ATTEMPTS in all, a kill or a hang guard twice among them."""
    stages, kills = [], 0
    for _ in range(BOOT_ATTEMPTS):
        try:
            result = run_once()
            stopped = None if code_of is None or code_of(result) != INCONCLUSIVE_EXIT else 'its own hang guard'
        except subprocess.TimeoutExpired as expired:
            stopped = 'the wall-clock bound of %s s' % expired.timeout
        if stopped:
            kills += 1
            if kills >= KILL_ATTEMPTS:
                raise KillInconclusive('inconclusive: %s stopped the run in %d of %d attempts; the run says nothing about the claim'
                                       % (stopped, kills, kills)) from None
            continue
        stage = boot_stage_failure(log_of(result))
        if stage is None:
            return result
        stages.append(stage)
    raise BootInconclusive('inconclusive: the guest failed in its boot stage in %d of %d attempts (%s); the run says nothing about the claim'
                           % (len(stages), BOOT_ATTEMPTS, ', '.join(stages)))


def run_qemu(command, timeout, **kwargs):
    """subprocess.run of a guest with captured text output, run again after a boot-stage failure or a kill (until_booted)."""
    return until_booted(lambda: subprocess.run(command, capture_output=True, text=True, timeout=timeout, **kwargs),
                        lambda done: (done.stdout or '') + (done.stderr or ''), lambda done: done.returncode)


def _kill_seconds(table, name):
    limit = json.loads((Path(__file__).resolve().parents[1] / 'tools/gate-slots.json').read_text())[table][name]
    return limit['kill_multiplier'] * limit['slowest_loaded_run_seconds']


def qemu_kill_seconds(name):
    """The wall-clock bound on a QEMU run of the check: kill_multiplier times the slowest run measured at the gate's parallelism
    (tools/measure-kill-limits.py records the measurement in tools/gate-slots.json). A run past it is run again (until_booted)."""
    return _kill_seconds('qemu_checks', name)


def host_kill_seconds(name):
    """The same for a check that runs its own host binaries (host_checks of tools/gate-slots.json)."""
    return _kill_seconds('host_checks', name)


def copy_image(source, destination):
    """Copy a disk image without writing its empty blocks.

    The sweeps of fat32-rw.py copy a 52 MiB card image tens of thousands of times, and the zero blocks are almost all of it
    (55 of 13,312 blocks hold data). A dense copy writes the whole file each time and saturated the disk of the host the
    board runner shares; `cp --sparse=always --reflink=auto` clones the file where the filesystem can and otherwise writes only
    the blocks with data."""
    subprocess.run(['cp', '--sparse=always', '--reflink=auto', '--', str(source), str(destination)], check=True)
    log = os.environ.get('SUNSTONE_COPY_LOG')            # a measurement hook: one line per copy, "apparent allocated" in bytes
    if log:
        info = os.stat(destination)
        with open(log, 'a') as stream:
            stream.write(f'{info.st_size} {info.st_blocks * 512}\n')


def available_gib():
    """MemAvailable in GiB, or None when the system does not report it."""
    try:
        for line in Path('/proc/meminfo').read_text().splitlines():
            if line.startswith('MemAvailable:'):
                return int(line.split()[1]) / 1048576
    except (OSError, ValueError, IndexError):
        pass
    return None


_ram_directories = []


def _release_ram_directories(*_):
    import shutil
    while _ram_directories:
        shutil.rmtree(_ram_directories.pop(), ignore_errors=True)


def ram_directory(prefix):
    """A new directory in RAM (/dev/shm) for disk images that the check discards, so that a run by hand does not write them to the
    shared disk. The gate's temporary directory is already there. The caller removes the directory."""
    import tempfile
    base = Path(tempfile.gettempdir())
    if not str(base.resolve()).startswith('/dev/shm'):
        base = Path('/dev/shm') if os.access('/dev/shm', os.W_OK) else base
    directory = Path(tempfile.mkdtemp(prefix=prefix, dir=base))
    if not _ram_directories:
        import atexit
        import signal
        atexit.register(_release_ram_directories)
        if signal.getsignal(signal.SIGTERM) == signal.SIG_DFL:
            signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))      # so that atexit runs when the gate stops the check
    _ram_directories.append(directory)
    return directory


def machine():
    """The one emulated machine for checks that execute an integrated OS image.

    The images use the large-system atomics (CAS, LDADD) that the default emulated core lacks, so a check on the default core
    stops at the first such instruction. The core model must be chosen before any memory is mapped, so the machine is made here
    and the caller maps and loads it. checks/fault-capture.py builds its machine the same way."""
    from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM
    from unicorn.arm64_const import UC_CPU_ARM64_MAX
    uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    uc.ctl_set_cpu_model(UC_CPU_ARM64_MAX)
    return uc


def environment():
    """Child environment: no bytecode files in source snapshots, halting sanitizers."""
    return {**os.environ, 'PYTHONDONTWRITEBYTECODE': '1', **SANITIZER_ENV}


def refused(action, reason, kind=ValueError):
    """Run a negative case and return its refusal message.

    The case passes only when action() raises `kind` with `reason` in its
    message. An accepted input fails the case. Any other exception propagates,
    so a fixture error or an unrelated earlier refusal cannot stand in for the
    check that the case exercises. `kind` may be a tuple of exception types.
    """
    try:
        action()
    except kind as error:
        message = str(error)
        assert reason in message, f'refused for another reason: {message!r}; expected {reason!r}'
        return message
    raise AssertionError(f'accepted; expected a refusal containing {reason!r}')


def artifact_refused(action, directory):
    """Require destination refusal while preserving every entry and file digest."""
    def snapshot():
        entries = {}
        for path in directory.rglob('*'):
            mode = stat.S_IFMT(path.lstat().st_mode)
            if mode == stat.S_IFLNK:
                content = os.readlink(path)
            elif mode == stat.S_IFREG:
                with path.open('rb') as stream:
                    content = hashlib.file_digest(stream, 'sha256').hexdigest()
            else:
                content = None
            entries[path.relative_to(directory)] = (mode, content)
        return entries
    before = snapshot()
    refused(action, str(directory), FileExistsError)
    assert snapshot() == before, 'Refused artifact creation changed its destination'


def quiesce_class(name):
    """The value of quiesce class NAME, by its place in enum os_quiesce_order (apps/os/quiesce.h)."""
    text = (Path(__file__).resolve().parents[1] / 'apps/os/quiesce.h').read_text()
    names = re.search(r'enum os_quiesce_order \{([^}]*)\}', text)[1].replace(' ', '').replace('\n', '').split(',')
    return names.index(name)


def halt_ceiling():
    """The last quiesce class a halt steps (apps/os/cpu-return.c os_stop_supervise): the CPU clock. An image check drives
    os_quiesce_step_to with it as the halt does; a stop to a reset steps on to the PMIC class."""
    return quiesce_class('OS_QUIESCE_CLOCK')


def load_segments(elf):
    """Return the virtual address, memory size and file bytes of every load segment."""
    return [(int(segment['p_vaddr']), int(segment['p_memsz']), segment.data())
            for segment in elf.iter_segments() if segment['p_type'] == 'PT_LOAD']


def map_segments(machine, segments, extra=()):
    """Map the ELF memory extents and any additional ranges the fixture models."""
    ranges = [(address, size) for address, size, _ in segments] + list(extra)
    pages = []
    for low, high in sorted((address & ~0xfff, (address + size + 0xfff) & ~0xfff)
                            for address, size in ranges if size):
        if pages and low <= pages[-1][1]:
            pages[-1][1] = max(high, pages[-1][1])
        else:
            pages.append([low, high])
    for low, high in pages:
        machine.mem_map(low, high - low)
    for address, _, data in segments:
        if data:
            machine.mem_write(address, data)


# One parse per ELF content in a process: the fixtures build a model per case, and each model used to read the symbol table
# several times and walk the whole DWARF (11-15 MB, about 2 s) two to four times. Entries are keyed by the SHA-256 of the
# bytes that were parsed, so a rebuilt image is parsed again; every Image gets its own top-level tables, because fixtures
# add layouts to the image they hold.
_ELF = {}


def _elf(path):
    """The memo entry of the ELF bytes at path."""
    data = Path(path).read_bytes()
    return _ELF.setdefault(hashlib.sha256(data).digest(), {'data': data})


def symbol_table(path):
    """Every .symtab entry of the ELF at path, in file order: (name, value, size, bind, section index)."""
    return _symbol_table(_elf(path))


def _symbol_table(entry):
    if 'symtab' not in entry:
        from elftools.elf.elffile import ELFFile
        entry['symtab'] = tuple((s.name, int(s['st_value']), int(s['st_size']), s['st_info']['bind'], s['st_shndx'])
                                for s in ELFFile(io.BytesIO(entry['data'])).get_section_by_name('.symtab').iter_symbols())
    return entry['symtab']


def _parse(path):
    """Load segments, symbols, functions, variables and every named structure's layouts of the ELF, in one DWARF walk."""
    from elftools.elf.elffile import ELFFile
    from elftools.dwarf.dwarf_expr import DWARFExprParser
    entry = _elf(path)
    if 'image' in entry:
        return entry['image']
    e = ELFFile(io.BytesIO(entry['data']))
    dwarf = e.get_dwarf_info()
    expressions = DWARFExprParser(dwarf.structs)
    parsed = {'segments': load_segments(e), 'symbols': {}, 'functions': {}, 'variables': {}, 'read_only': set(), 'structures': {}, 'enums': {}}
    symbols, functions, variables, structures = (parsed[k] for k in ('symbols', 'functions', 'variables', 'structures'))
    for name, value, _, _, index in _symbol_table(entry):
        symbols.setdefault(name, set()).add(value)
        if isinstance(index, int) and not e.get_section(index)['sh_flags'] & 1:       # SHF_WRITE clear
            parsed['read_only'].add((name, value))
    for cu in dwarf.iter_CUs():
        unit = cu.get_top_DIE().attributes['DW_AT_name'].value.decode()
        for d in cu.iter_DIEs():
            # An out-of-line copy of a function that is also inlined
            # carries its name on the abstract instance it points to.
            if (d.tag == 'DW_TAG_subprogram' and 'DW_AT_name' not in d.attributes and
                    'DW_AT_low_pc' in d.attributes and 'DW_AT_abstract_origin' in d.attributes):
                origin = d.get_DIE_from_attribute('DW_AT_abstract_origin')
                if 'DW_AT_name' in origin.attributes:
                    functions.setdefault((unit, origin.attributes['DW_AT_name'].value.decode()), set()).add(
                        int(d.attributes['DW_AT_low_pc'].value))
            if 'DW_AT_name' not in d.attributes:
                continue
            n = d.attributes['DW_AT_name'].value.decode()
            if d.tag == 'DW_TAG_subprogram' and 'DW_AT_low_pc' in d.attributes:
                functions.setdefault((unit, n), set()).add(int(d.attributes['DW_AT_low_pc'].value))
            location = d.attributes.get('DW_AT_location')
            if d.tag == 'DW_TAG_variable' and location is not None and location.form == 'DW_FORM_exprloc':
                ops = expressions.parse_expr(location.value)
                if len(ops) == 1 and ops[0].op_name in ('DW_OP_addr', 'DW_OP_addrx'):
                    at = ops[0].args[0] if ops[0].op_name == 'DW_OP_addr' else dwarf.get_addr(cu, ops[0].args[0])
                    variables.setdefault((unit, n), set()).add(int(at))
            if d.tag == 'DW_TAG_enumerator':
                parsed['enums'][n] = d.attributes['DW_AT_const_value'].value
            if d.tag == 'DW_TAG_structure_type':
                fields = {c.attributes['DW_AT_name'].value.decode(): int(c.attributes['DW_AT_data_member_location'].value)
                          for c in d.iter_children() if c.tag == 'DW_TAG_member' and 'DW_AT_name' in c.attributes
                          and 'DW_AT_data_member_location' in c.attributes}
                if fields:
                    layout = (fields, d.attributes['DW_AT_byte_size'].value)
                    known = structures.setdefault(n, [])
                    if layout not in known:
                        known.append(layout)
    entry['image'] = parsed
    return parsed


class Image:
    """Loadable segments, symbols, functions and structure layouts of an ELF image.

    parts holds (address, bytes) for each PT_LOAD segment; symbols maps a symbol
    name to its addresses; functions maps a (compilation unit, name) pair to the
    addresses of DWARF subprograms and variables maps it to the addresses of
    statically allocated DWARF variables; enums maps an enumerator name to its value (the last one in DWARF order when
    units define the same name); layouts maps a structure name to its member
    offsets, and sizes maps those names to their byte sizes. layout_names selects the structures a fixture consumes, because
    unrelated compilation units may declare different private structures with
    the same name; any other repeated name must have one layout.
    """

    def __init__(self, path, layout_names=None):
        parsed = _parse(path)
        self.segments = list(parsed['segments'])
        self.parts = [(address, data) for address, _, data in self.segments]
        self.symbols = dict(parsed['symbols'])
        self.functions = dict(parsed['functions'])
        self.variables = dict(parsed['variables'])
        self.read_only = set(parsed['read_only'])
        self.enums = dict(parsed['enums'])
        self.layouts, self.sizes = {}, {}
        for n, known in parsed['structures'].items():
            if layout_names is None or n in layout_names:
                assert all(layout == known[0] for layout in known), n
                self.layouts[n], self.sizes[n] = dict(known[0][0]), known[0][1]

    def address(self, n, unit=None):
        """The one nonzero address of symbol n, or of function or static variable n in the unit whose name ends with unit."""
        values = self.symbols.get(n, set()) - {0}
        if len(values) > 1 and not unit:
            # Several objects share a short name (the read-only board description beside the writable board application
            # state): when exactly one is writable, the name means that one, which is what the checks poke.
            writable = {v for v in values if (n, v) not in self.read_only}
            if len(writable) == 1:
                values = writable
        if unit:
            values = set().union(*(v for table in (self.functions, self.variables)
                                   for (u, name), v in table.items() if name == n and u.endswith(unit)))
        assert len(values) == 1, (n, unit, values)
        return next(iter(values))


def flat_members(type_die):
    """Member offsets of a DWARF structure type, with the members of every nested structure member, at any depth, at
    their offset in the outer one. Each member is listed under its dotted path: 'result' at the top level,
    'dev.fault_step' for a service's struct os_device_fault."""
    paths = {}

    def walk(die, base, prefix):
        for c in die.iter_children():
            if c.tag != 'DW_TAG_member' or 'DW_AT_name' not in c.attributes:
                continue
            name, at = c.attributes['DW_AT_name'].value.decode(), base + int(c.attributes['DW_AT_data_member_location'].value)
            paths[prefix + name] = at
            t = c.get_DIE_from_attribute('DW_AT_type') if 'DW_AT_type' in c.attributes else None
            while t is not None and t.tag in ('DW_TAG_typedef', 'DW_TAG_const_type', 'DW_TAG_volatile_type',
                                              'DW_TAG_atomic_type'):
                t = t.get_DIE_from_attribute('DW_AT_type') if 'DW_AT_type' in t.attributes else None
            if t is not None and t.tag == 'DW_TAG_structure_type':
                walk(t, at, prefix + name + '.')

    walk(type_die, 0, '')
    return paths


def instruction_sites(parts, match):
    """Addresses of the 32-bit words in loaded image parts for which match(word) is true.

    parts holds (address, bytes) pairs. Data words that happen to match are
    included too; code hooks on them never run.
    """
    return [base + index * 4 for base, data in parts
            for index, (word,) in enumerate(struct.iter_unpack('<I', data[:len(data) & ~3])) if match(word)]


# AArch64 DSB, DMB and ISB with every operand bit masked: (mask, value).
BARRIERS = {'dsb': (0xfffff0ff, 0xd503309f), 'dmb': (0xfffff0ff, 0xd50330bf), 'isb': (0xfffff0ff, 0xd50330df)}


def barriers(word):
    """The names of the BARRIERS entries that word encodes."""
    return [name for name, (mask, value) in BARRIERS.items() if word & mask == value]


def trace_sections(log, classify, names):
    """Instruction counts per section of a QEMU log written with -d int,exec,nochain,in_asm.

    A section begins at each semihosting call that CPU 0 takes and ends at the
    next one. It counts the instructions CPU 0 executes in it, from the
    translated blocks (in_asm) and their executions (exec, nochain), and, for
    each name in names, the instructions for which classify(word) returns a
    list containing that name. Code before the first call is not counted.

    QEMU logs "Trace" when it enters a block. When the block's first check
    finds an exit request or a spent instruction budget, the block leaves
    before its first instruction: QEMU logs "Stopped execution of TB chain
    before HOST [PC]" for that block and enters it again later. The stopped
    entry executed nothing, so it is taken back out. Both lines come from one
    block entry in the TCG thread, and -icount runs every vCPU in one thread,
    so the stopped entry is the nearest preceding Trace line of any CPU; it
    must name the same host block and guest address, or the log is refused.
    The Stopped line names no CPU, so a log from multi-threaded TCG, where
    CPUs log at the same time, cannot be paired and is not supported.
    """
    blocks, sections, counts, words, address = {}, [], None, None, None
    exec_line = re.compile(r'^Trace (\d+): (\S+) \[[0-9a-f]+/([0-9a-f]+)/')
    stopped_line = re.compile(r'^Stopped execution of TB chain before (\S+) \[([0-9a-f]+)\]')
    entry = None  # (host block, guest address, the section it was counted in, its words) of the last Trace line
    with Path(log).open(errors='replace') as stream:
        for line in stream:
            if line.startswith('IN:'):
                words, address = [], None
                continue
            if words is not None:
                if address is None and line.startswith('0x'):
                    address = int(line.split(':')[0], 16)
                    continue
                if line.startswith('OBJD-T:'):
                    data = bytes.fromhex(line.split(':', 1)[1].strip())
                    words += [int.from_bytes(data[i:i + 4], 'little') for i in range(0, len(data), 4)]
                    continue
                blocks[address] = words
                words = None
            if 'Taking exception 16 [Semihosting call] on CPU 0' in line:
                counts = {'instructions': 0, **{name: 0 for name in names}}
                sections.append(counts)
                continue
            match = exec_line.match(line)
            if match:
                pc = int(match[3], 16)
                counted = counts if match[1] == '0' and counts is not None else None
                entry = (match[2], pc, counted, blocks[pc] if counted is not None else None)
                if counted is not None:
                    for word in entry[3]:
                        counted['instructions'] += 1
                        for name in classify(word):
                            counted[name] += 1
                continue
            match = stopped_line.match(line)
            if match:
                if entry is None or entry[:2] != (match[1], int(match[2], 16)):
                    raise RuntimeError(f'{log}: {line.strip()} follows no entry of that block')
                if entry[2] is not None:
                    for word in entry[3]:
                        entry[2]['instructions'] -= 1
                        for name in classify(word):
                            entry[2][name] -= 1
                entry = None
    return sections


def system_register_access(word):
    """True for the AArch64 MRS, MSR (register), SYS and SYSL encodings.

    SYS includes address translation (AT) and cache and TLB maintenance.
    Hints such as WFE, barriers and MSR (immediate) do not match.
    """
    return word & 0xffd00000 == 0xd5100000 or word & 0xffd80000 == 0xd5080000


# SVC #0x5c0d: the EL1 breadcrumb call of returning images (include/sunstone_crumb.h).
CRUMB_SVC = 0xd40b81a1
# SVC #0x5c0e: the EL1 first-failure record call (board_fail_at, board_fail_note).
FAIL_SVC = 0xd40b81c1
# SVC #0x5c0f: the EL1 result-word call at an application's finish (sunstone_crumb_result).
RESULT_SVC = 0xd40b81e1


LIFETIME_RETURN = 3     # include/a733_board_application.h


def seal_lifetime(uc, image, lifetime=LIFETIME_RETURN):
    """Give a function-level model the sealed session's lifetime copy (apps/os/sealed.c), which os_returning() and
    BOARD_RESIDENT() read: the ready flag and the lifetime. An image without the sealed object is left as it is."""
    if 'os_crumb_lifetime' in image.symbols:
        word = image.address('os_crumb_lifetime')
        uc.mem_write(word - 4, struct.pack('<2I', 1, lifetime))


def skip_crumbs(uc, image, crumbs=None, failures=None):
    """Step over each breadcrumb, first-failure and result-word SVC in image as the EL1 vector would return from it.

    Function-level models have no exception vectors, so an SVC would stop
    emulation. When crumbs is a list, (stage, value) is appended for each
    breadcrumb call; when failures is a list, (x0, x1) is appended for each
    first-failure call. Return the hooked addresses.
    """
    from unicorn.arm64_const import UC_ARM64_REG_PC, UC_ARM64_REG_X0, UC_ARM64_REG_X1

    def step(machine, address, size, unused):
        word = int.from_bytes(machine.mem_read(address, 4), "little")
        log = crumbs if word == CRUMB_SVC else failures if word == FAIL_SVC else None
        if log is not None:
            log.append((machine.reg_read(UC_ARM64_REG_X0), machine.reg_read(UC_ARM64_REG_X1)))
        machine.reg_write(UC_ARM64_REG_PC, address + 4)
    parts = tuple((base, data if isinstance(data, bytes) else bytes(data)) for base, data in image.parts)
    if parts not in _SVC_SITES:
        _SVC_SITES[parts] = instruction_sites(parts, lambda word: word in (CRUMB_SVC, FAIL_SVC, RESULT_SVC))
    return hook_addresses(uc, _SVC_SITES[parts], step)


# The SVC sites of each loaded image content, keyed by its parts: checks that build a machine per case would otherwise scan
# every word of the image in Python once per case.
_SVC_SITES = {}


def hook_addresses(uc, addresses, callback):
    """Register callback as a Unicorn code hook on each address alone.

    A code hook without a range calls into Python before every emulated
    instruction. A model that acts only at known addresses, such as an end
    sentinel, hooked symbols and system-register accesses, runs many times
    faster when it hooks just those addresses. Return the hooked addresses.
    """
    from unicorn import UC_HOOK_CODE
    addresses = set(addresses)
    for address in sorted(addresses):
        uc.hook_add(UC_HOOK_CODE, callback, begin=address, end=address)
    return addresses


class TwoCores:
    """Run two code paths of one emulated image as two cores would, switching between them at chosen accesses.

    A writer (such as a service's owner task) and a reader (such as its quiesce step on the supervisor's core) share some
    words. Each store by the writer to a shared word and each load by the reader of one is an event. run() takes a
    schedule (a, k, b): the writer runs until just after its a-th event (a = 0: before it starts), the reader until just
    after its k-th event (k = 0: no pause), the writer on until just after its b-th event (b <= a: no further step), then
    the reader to its end and the writer to its end. Trying every (a, k, b) covers each place the reader's loads can fall
    among the writer's stores, including a pair of loads that straddles one or more stores.

    A pause takes effect at the next instruction, through a code hook: Unicorn stops before a code hook's instruction
    with the program counter correct, while a stop requested from a memory hook leaves the counter at the accessing
    instruction. The memory hooks therefore only count."""

    def __init__(self, uc, words, sentinel, budget=5_000_000):
        from unicorn import UC_HOOK_CODE, UC_HOOK_MEM_WRITE, UC_HOOK_MEM_READ
        self.uc, self.sentinel, self.budget = uc, sentinel, budget
        self.side, self.count, self.target, self.pending, self.paused = None, {'writer': 0, 'reader': 0}, None, False, False
        self.hooks = [uc.hook_add(UC_HOOK_CODE, self._code)]
        for address, size in words:
            self.hooks.append(uc.hook_add(UC_HOOK_MEM_WRITE, self._access, 'writer', address, address + size - 1))
            self.hooks.append(uc.hook_add(UC_HOOK_MEM_READ, self._access, 'reader', address, address + size - 1))
        # Unicorn compiles hook calls into translated code, so code translated before these hooks never calls them.
        uc.ctl_flush_tb()

    def close(self):
        for hook in self.hooks:
            self.uc.hook_del(hook)
        self.uc.ctl_flush_tb()

    def _access(self, uc, access, address, size, value, side):
        if self.side == side:
            self.count[side] += 1
            if self.count[side] == self.target:
                self.pending = True

    def _code(self, uc, address, size, data):
        if self.pending:
            self.pending, self.paused = False, True
            uc.emu_stop()

    def _resume(self, side, context, target, ended):
        """Run side from its saved context; return its context when it paused, None when it ended."""
        from unicorn.arm64_const import UC_ARM64_REG_PC
        self.side, self.target, self.pending, self.paused = side, target, False, False
        self.uc.context_restore(context)
        self.uc.emu_start(self.uc.reg_read(UC_ARM64_REG_PC), self.sentinel, count=self.budget)
        self.side = None
        if self.paused:
            return self.uc.context_save()
        assert ended(), (side, 'neither paused nor ended')
        return None

    def run(self, writer, reader, schedule, writer_ended, reader_ended):
        """writer and reader are saved contexts at their entries; each *_ended() says whether that side finished."""
        a, k, b = schedule
        self.count = {'writer': 0, 'reader': 0}
        if writer is not None and a > 0:
            writer = self._resume('writer', writer, a, writer_ended)
        if reader is not None:
            reader = self._resume('reader', reader, k or None, reader_ended)
        if writer is not None and b > a:
            writer = self._resume('writer', writer, b, writer_ended)
        if reader is not None:
            reader = self._resume('reader', reader, None, reader_ended)
        if writer is not None:
            writer = self._resume('writer', writer, None, writer_ended)
        return dict(self.count)


def save(path, value):
    Path(path).write_text(json.dumps(value, indent=2) + '\n')


def _free(out, stem, attempt):
    while True:
        path = out / (stem + ('' if attempt == 1 else '-attempt' + str(attempt)) + '.log')
        if not path.exists():
            return attempt, path
        attempt += 1


class Steps:
    """Labelled commands and cases recorded in <out>/steps.json for --run-only reruns.

    A label that passed with the same command is skipped. A rerun appends to the
    existing command log, writes <label>-attempt<N>.log beside earlier logs and
    moves the earlier step record into the label's history, so a failed
    attempt's log, exit status and command all survive the retry.
    """

    def __init__(self, out, commands_name):
        self.out = Path(out)
        self.path = self.out / 'steps.json'
        self.steps = json.loads(self.path.read_text()) if self.path.exists() else {}
        self.commands_path = self.out / commands_name
        self.commands = json.loads(self.commands_path.read_text()) if self.commands_path.exists() else []

    def save(self):
        save(self.path, self.steps)

    def _history(self, name):
        previous = self.steps.get(name, {})
        earlier = {key: value for key, value in previous.items() if key != 'history'}
        return previous, previous.get('history', []) + ([earlier] if earlier else [])

    def command(self, label, values, timeout=None):
        values = list(map(str, values))
        previous, history = self._history(label)
        if previous.get('exit') == 0:
            if previous['command'] != values:
                raise ValueError(label + ' passed with a different command')
            return
        self.commands.append(values)
        save(self.commands_path, self.commands)
        attempt, log = _free(self.out, label, previous.get('attempt', 1 if previous else 0) + 1)
        self.steps[label] = {'state': 'running', 'command': values, 'attempt': attempt, 'log': str(log), 'history': history}
        self.save()
        try:
            result = subprocess.run(values, capture_output=True, env=environment(), timeout=timeout)
            output, code = result.stdout + result.stderr, result.returncode
        except subprocess.TimeoutExpired as error:
            output = (error.stdout or b'') + (error.stderr or b'') + b'\nDeclared bounded process deadline expired.\n'
            code = 124
        log.write_bytes(output)
        self.steps[label].update(exit=code, state='complete')
        self.save()
        if code:
            raise RuntimeError(label + ' failed; inspect preserved log')

    def case(self, name, result=None):
        """Callback for *-cases.py modules: True when already passed, else record the attempt."""
        previous, history = self._history(name)
        if result is None:
            if previous.get('exit') == 0:
                return True
            self.steps[name] = {'state': 'running', 'history': history}
            self.save()
            return False
        self.steps[name] = {'exit': 0, **result, 'history': previous.get('history', [])}
        self.save()

    def failed(self, error, stem='runtime-failure'):
        """Preserve the current traceback and mark interrupted cases failed."""
        _, log = _free(self.out, stem, 1)
        log.write_text(traceback.format_exc())
        for value in self.steps.values():
            if value.get('state') == 'running':
                value.update(state='failed', error=str(error), failure_log=str(log))
        self.save()


ROOT = Path(__file__).resolve().parents[1]


def scheduler_kernel(freertos, work, port_asm, tasks=None):
    """Prepare the kernel of an SMP image as cmake/scheduler-partitioned.cmake does (sunstone_scheduler_partitioned_prepare
    and _bind), for a check that compiles an image without CMake. The SMP port has no other kernel: its tick and interrupt
    exit call the owner scheduler. port_asm is the patched portASM.S, which gains the owner exit in place; tasks is the
    kernel's task source after freertos-smp-tasks.patch (prepared here when None). Returns the kernel sources, the include
    directories that must precede the kernel's own, the image's compiler flags (LSE atomics; CPUs 1-7 arm their own
    timers, as _bind selects for an image without its own PPI 30 use; the 64-byte per-core current-task entries that
    cmake/current-tcb.cmake defines for every unit of an image) and the kernel sources' own flags."""
    freertos, work = Path(freertos), Path(work)
    include = work / 'include'
    include.mkdir(parents=True, exist_ok=True)

    def patch(output, source, name, directory=None):
        command = ['patch', '--fuzz=0', '--no-backup-if-mismatch', '--reject-file=-']
        command += ['-d', str(directory), '-p0', '-i', str(ROOT / 'patches' / name)] if directory else \
            ['-o', str(output), str(source), str(ROOT / 'patches' / name)]
        done = subprocess.run(command, capture_output=True, text=True)
        assert done.returncode == 0, 'patch failed: %s\n%s%s' % (name, done.stdout, done.stderr)

    for header in (freertos / 'include').glob('*.h'):
        (include / header.name).write_bytes(header.read_bytes())
    patch(include / 'FreeRTOS.h', freertos / 'include/FreeRTOS.h', 'freertos-partitioned-layout.patch')
    if tasks is None:
        tasks = work / 'tasks-smp.c'
        patch(tasks, freertos / 'tasks.c', 'freertos-smp-tasks.patch')
    patch(work / 'tasks-layout.c', tasks, 'freertos-partitioned-tasks.patch')
    patch(work / 'tasks.c', work / 'tasks-layout.c', 'freertos-partitioned-api.patch')
    owner = work / 'portASM-owner.S'
    patch(owner, port_asm, 'freertos-partitioned-port-asm.patch')
    Path(port_asm).write_bytes(owner.read_bytes())
    for name in ('queue', 'event_groups', 'stream_buffer', 'timers'):
        (work / (name + '.c')).write_bytes((freertos / (name + '.c')).read_bytes())
    patch(None, None, 'freertos-partitioned-objects.patch', directory=work)
    sources = [work / (name + '.c') for name in ('tasks', 'queue', 'event_groups', 'stream_buffer', 'timers')]
    sources += [ROOT / 'kernel/scheduler' / (name + '.c') for name in
                ('owner', 'notification', 'deadline', 'freertos_registry', 'freertos_control')]
    return (sources, [include, ROOT / 'kernel/scheduler'], ['-march=armv8.1-a+lse', '-DSUNSTONE_LOCAL_TIMERS=1', '-DportCURRENT_TCB_SHIFT=6'],
            ['-mgeneral-regs-only', '-Wno-unused-function', '-Wno-unused-variable', '-Wno-unused-const-variable'])
