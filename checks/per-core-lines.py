#!/usr/bin/env python3
"""Check scheduler per-CPU storage in the linked A733 OS images.

Each object has one copy at the same offset in every CPU's block. The
linker marks the zero-initialized area and its stride. Whole cache lines
belong to one block, and symbols in the area must belong to an object family.
DWARF identifies writable core-indexed arrays whose declarations bypass the
per-CPU macro in scheduler, port and latency recorder sources.
"""
import argparse
from collections import defaultdict
from dataclasses import dataclass, replace
import hashlib
import json
from pathlib import Path, PurePosixPath
import re

from elftools.dwarf.dwarf_expr import DWARFExprParser
from elftools.elf.constants import SH_FLAGS
from elftools.elf.elffile import ELFFile

CHECK_INPUTS = (
    'include/sunstone_cache_line.h',
    'include/sunstone_percpu.h',
    'include/sunstone_current_tcb.h',
    'platform/a733-smp-cached/FreeRTOSConfig.h',
    'kernel/scheduler',
    'runtime/latency.c',
    'runtime/latency_irq.c',
    'runtime/latency_restore.c',
    'apps/latency',
    'patches/freertos-smp-tasks.patch',
    'patches/freertos-smp-asm.patch',
    'patches/freertos-smp-c.patch',
    'patches/freertos-smp-macro.patch',
    'patches/freertos-latency-asm.patch',
    'patches/freertos-latency-c.patch',
    'patches/freertos-latency-macro.patch',
    'patches/freertos-mask-returns.patch',
    'patches/freertos-partitioned-port-asm.patch',
    'apps/os/sealed-link.patch',
    'cmake/sunstone-os-core.cmake',
)
GATE_RUNS = [['--elf', '{elf:sup}', '--bar-elf', '{elf:ret-latency-bar}', '--output', '{output}']]

CORES = 8  # platform/a733-smp-cached/FreeRTOSConfig.h
LINE_BYTES = 64  # include/sunstone_cache_line.h
REPLICA = re.compile(r'(.+)__cpu([0-9]+)')
REPLICA_IDS = {str(core) for core in range(1, CORES)}
# Require these even when every copy of a family has been moved out of the
# area or left out of the link. The symbol suffix discovers additional families.
KERNEL = frozenset({
    'pxCurrentTCBs', 'xPortCoreStates', 'ullCriticalNestings',
    'ullPortInterruptNestings', 'ullPortYieldRequired', 'ssKernelCPUs',
})
BAR = frozenset({
    'ssSchedTraceState', 'ss_sched_trace_switch_irq', 'ss_sched_trace_startup_markers',
    'ss_latency_first_return_seen', 'ssCauseState', 'ssWakeChain', 'ssLatencyLocal',
    'ss_latency_results', 'ssLatencyLockCounts', 'ssLatencyWake', 'ssCauseCore', 'ssSchedTraceCore',
})

ARRAY_SCOPE = (
    'kernel/scheduler/freertos.c',
    'kernel/scheduler/latency_trace.c',
    'kernel/scheduler/latency_cause.c',
    'runtime/latency.c',
    'apps/latency/workload.c',
)
PORT_DIRS = {'freertos-a733-smp-cached', 'latency-ports'}
TYPE_WRAPPERS = {'DW_TAG_typedef', 'DW_TAG_volatile_type', 'DW_TAG_const_type',
                 'DW_TAG_atomic_type', 'DW_TAG_restrict_type'}
ARRAY_EXCEPTIONS = {
    ('kernel/scheduler/freertos.c', 'ssKernelLoad'):
        'Task placement scans the estimates that registration and migration update.',
    ('kernel/scheduler/latency_cause.c', 'ss_latency_cause_dsu_boot'):
        'EL3 records each CPU’s DSU settings during boot for the capture header.',
    ('runtime/latency.c', 'histogram'):
        'The bulk phase histograms would set the kernel block stride by the size of the recorder’s capture.',
    ('runtime/latency.c', 'sites'):
        'The recorder keeps its highest-duration sites in a separate line-aligned table.',
    ('apps/latency/workload.c', 'load'):
        'The memory workers publish sweep and lifecycle counters in line-aligned slots.',
    ('apps/latency/workload.c', 'wake_state'):
        'The fixture supplies one FreeRTOS control block per wake task.',
    ('apps/latency/workload.c', 'load_state'):
        'The fixture supplies one FreeRTOS control block per memory worker.',
    ('apps/latency/workload.c', 'wake_stack'): 'The fixture supplies each wake task’s stack.',
    ('apps/latency/workload.c', 'load_stack'): 'The fixture supplies each memory worker’s stack.',
    ('apps/latency/workload.c', 'wake_task'): 'The fixture publishes the task handles once during setup.',
    ('apps/latency/workload.c', 'load_task'): 'The fixture publishes the task handles once during setup.',
}


@dataclass(frozen=True)
class Area:
    section: int
    start: int
    stride: int

    @property
    def end(self):
        return self.start + CORES * self.stride


@dataclass(frozen=True)
class Object:
    name: str
    section: int
    address: int
    size: int

    @property
    def end(self):
        return self.address + self.size


def scoped_files(line_program, version):
    base = int(version < 5)
    directories = line_program['include_directory']
    scoped = {}
    for index, entry in enumerate(line_program['file_entry'], base):
        path = PurePosixPath(entry.name.decode())
        parent = entry.dir_index - base
        if not path.is_absolute() and 0 <= parent < len(directories):
            path = PurePosixPath(directories[parent].decode()) / path
        relative = '/' + str(path).lstrip('/')
        for source in ARRAY_SCOPE:
            if relative.endswith('/' + source):
                scoped[index] = source
                break
        if path.name in {'port.c', 'portmacro.h'} and PORT_DIRS.intersection(path.parts):
            scoped[index] = path.name
    return scoped


def core_dimension(variable):
    type_die = variable.get_DIE_from_attribute('DW_AT_type')
    while type_die.tag in TYPE_WRAPPERS:
        if 'DW_AT_type' not in type_die.attributes:
            return False
        type_die = type_die.get_DIE_from_attribute('DW_AT_type')
    if type_die.tag != 'DW_TAG_array_type':
        return False
    for dimension in type_die.iter_children():
        if dimension.tag != 'DW_TAG_subrange_type':
            continue
        count = dimension.attributes.get('DW_AT_count')
        low = dimension.attributes.get('DW_AT_lower_bound')
        high = dimension.attributes.get('DW_AT_upper_bound')
        if count is not None:
            extent = count.value
        elif high is not None and isinstance(high.value, int):
            extent = high.value + 1 - (low.value if low is not None else 0)
        else:
            continue
        if extent == CORES:
            return True
    return False


def check_arrays(elf, area):
    if not elf.has_dwarf_info(strict=True):
        raise ValueError('DWARF is required to audit the scheduler’s array declarations')
    writable = SH_FLAGS.SHF_ALLOC | SH_FLAGS.SHF_WRITE
    outside = [(s['sh_addr'], s['sh_addr'] + s['sh_size'])
               for index, s in enumerate(elf.iter_sections())
               if index != area.section and s['sh_flags'] & writable == writable]
    dwarf = elf.get_dwarf_info()
    expressions = DWARFExprParser(dwarf.structs)
    declarations, missed = set(), set()
    for cu in dwarf.iter_CUs():
        line_program = dwarf.line_program_for_CU(cu)
        if line_program is None or not (files := scoped_files(line_program, cu['version'])):
            continue
        for variable in cu.get_top_DIE().iter_children():
            if variable.tag != 'DW_TAG_variable':
                continue
            attrs = variable.attributes
            if not {'DW_AT_name', 'DW_AT_decl_file', 'DW_AT_location', 'DW_AT_type'} <= attrs.keys():
                continue
            source = files.get(attrs['DW_AT_decl_file'].value)
            location = attrs['DW_AT_location']
            if source is None or location.form != 'DW_FORM_exprloc':
                continue
            declarations.add(source)
            if not core_dimension(variable):
                continue
            operations = expressions.parse_expr(location.value)
            if len(operations) != 1 or operations[0].op_name not in {'DW_OP_addr', 'DW_OP_addrx'}:
                continue
            oper = operations[0]
            address = dwarf.get_addr(cu, oper.args[0]) if oper.op_name == 'DW_OP_addrx' else oper.args[0]
            name = attrs['DW_AT_name'].value.decode()
            if (source, name) not in ARRAY_EXCEPTIONS and any(start <= address < end for start, end in outside):
                line = attrs.get('DW_AT_decl_line')
                missed.add((source, line.value if line else 0, name))
    if 'kernel/scheduler/freertos.c' not in declarations:
        raise ValueError('DWARF lacks variable declarations from kernel/scheduler/freertos.c')
    return [f'{source}:{line}: {name} has an eight-core array dimension outside .percpu'
            for source, line, name in sorted(missed)]


def read_layout(path):
    with path.open('rb') as stream:
        elf = ELFFile(stream)
        if elf['e_machine'] != 'EM_AARCH64' or elf['e_type'] != 'ET_EXEC':
            raise ValueError('expected a linked AArch64 executable')
        symbols = elf.get_section_by_name('.symtab')
        section = elf.get_section_by_name('.percpu')
        if symbols is None or section is None:
            raise ValueError('expected .symtab and .percpu sections')

        def symbol(name):
            entries = symbols.get_symbol_by_name(name) or []
            if len(entries) != 1:
                raise ValueError(f'expected one ELF symbol named {name}')
            return entries[0]

        section_index = elf.get_section_index('.percpu')
        stride = symbol('__ss_percpu_stride')
        if stride['st_shndx'] != 'SHN_ABS':
            raise ValueError('__ss_percpu_stride must be an absolute symbol')
        area = Area(section_index, symbol('__ss_percpu_start')['st_value'], stride['st_value'])
        if area.stride < LINE_BYTES or area.stride & (area.stride - 1) or area.start % LINE_BYTES:
            raise ValueError(f'cache-line alignment or power-of-two stride fails at {area.start:#x}, stride {area.stride:#x}')
        if area.end != symbol('__ss_percpu_end')['st_value']:
            raise ValueError('per-CPU bounds do not span eight strides')
        writable = SH_FLAGS.SHF_ALLOC | SH_FLAGS.SHF_WRITE
        access_flags = writable | SH_FLAGS.SHF_EXECINSTR
        if (section['sh_type'] != 'SHT_NOBITS' or section['sh_flags'] & access_flags != writable
                or section['sh_addr'] != area.start or section['sh_size'] != area.end - area.start):
            raise ValueError('.percpu must span the per-CPU bounds as writable allocated NOBITS')
        if not symbol('__bss_start')['st_value'] <= area.start < area.end <= symbol('__bss_end')['st_value']:
            raise ValueError('.percpu lies outside the boot BSS clear range')

        # A line-aligned area shares no line with an allocated section whose
        # address range is disjoint, even when that section has no object symbols.
        allocated = {i for i, other in enumerate(elf.iter_sections()) if other['sh_flags'] & SH_FLAGS.SHF_ALLOC}
        for i in sorted(allocated - {section_index}):
            other = elf.get_section(i)
            start = other['sh_addr']
            if other['sh_size'] and start < area.end and area.start < start + other['sh_size']:
                raise ValueError(f'allocated section {other.name} overlaps .percpu')

        objects = [Object(s.name, s['st_shndx'], s['st_value'], s['st_size']) for s in symbols.iter_symbols()
                   if s['st_info']['type'] == 'STT_OBJECT' and s['st_shndx'] in allocated]
        array_errors = check_arrays(elf, area)
    return area, objects, array_errors


def check_objects(area, objects, required):
    by_name = defaultdict(list)
    families = set(required)
    errors = []
    for obj in objects:
        by_name[obj.name].append(obj)
        match = REPLICA.fullmatch(obj.name)
        if match:
            family, replica = match.groups()
            families.add(family)
            if replica not in REPLICA_IDS:
                errors.append(f'{obj.name} does not name a CPU 1–7 copy')

    offsets = {}
    expected = set()
    for family in sorted(families):
        origin = None
        for core in range(CORES):
            name = f'{family}__cpu{core}' if core else family
            expected.add(name)
            copies = by_name[name]
            if len(copies) != 1:
                errors.append(f'expected one {name} object, found {len(copies)}')
                continue
            obj = copies[0]
            start = area.start + core * area.stride
            if obj.section != area.section or not obj.size or not start <= obj.address < obj.end <= start + area.stride:
                errors.append(f'{name} at {obj.address:#x} ({obj.size} bytes) is outside CPU {core} block')
                continue
            layout = (obj.address - start, obj.size)
            if core == 0:
                origin = layout
                offsets[family] = dict(offset=layout[0], bytes=layout[1])
            elif origin is not None and layout != origin:
                errors.append(f'{name} has offset/size {layout}, CPU 0 has {origin}')

    inside = sorted((obj for obj in objects if obj.section == area.section), key=lambda obj: obj.address)
    for obj in inside:
        if obj.name not in expected:
            errors.append(f'{obj.name} is in .percpu without a per-CPU family')
    for left, right in zip(inside, inside[1:]):
        if right.address < left.end:
            errors.append(f'{left.name} overlaps {right.name}')
    for obj in objects:
        if obj.section != area.section and obj.size and obj.address < area.end and area.start < obj.end:
            errors.append(f'{obj.name} overlaps .percpu from another section')
    return offsets, errors


def check_mutations(area, objects, required):
    family = min(required)
    target = next(obj for obj in objects if obj.name == f'{family}__cpu{CORES - 1}')
    shifted = target.address - 1 if target.address > area.end - area.stride else target.address + 1
    for address, diagnosis in ((area.end, 'outside CPU'), (shifted, 'offset/size')):
        changed = [replace(obj, address=address) if obj == target else obj for obj in objects]
        _, errors = check_objects(area, changed, required)
        if not any(error.startswith(target.name) and diagnosis in error for error in errors):
            raise ValueError(f'mutation of {target.name} escaped the {diagnosis} check')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--elf', required=True, type=Path, help='linked A733 OS image')
    parser.add_argument('--bar-elf', type=Path, help='linked scheduler latency bar image')
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()

    profiles = [(args.elf, KERNEL)]
    if args.bar_elf:
        profiles.append((args.bar_elf, KERNEL | BAR))
    images, failures = [], []
    for path, required in profiles:
        try:
            area, objects, array_errors = read_layout(path)
            offsets, errors = check_objects(area, objects, required)
            errors.extend(array_errors)
            if not errors:
                check_mutations(area, objects, required)
            with path.open('rb') as stream:
                digest = hashlib.file_digest(stream, 'sha256').hexdigest()
            images.append(dict(path=str(path), sha256=digest, start=area.start, stride=area.stride, families=offsets))
        except (OSError, ValueError) as error:
            errors = [str(error)]
        failures.extend(f'{path}: {error}' for error in errors)

    args.output.mkdir(parents=True, exist_ok=True)
    (args.output / 'per-core-lines.json').write_text(json.dumps(dict(images=images, failures=failures), indent=2) + '\n')
    for failure in failures:
        print(f'FAIL {failure}')
    if failures:
        return 1
    for image in images:
        print(f"PASS {image['path']}: {len(image['families'])} per-CPU families at {image['stride']:#x}-byte stride")
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
