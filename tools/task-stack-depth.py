#!/usr/bin/env python3
"""Find the largest stack-size sum along a linked AArch64 call path.

Compile the image with Clang's -fstack-size-section and keep its symbols.
The specification names roots and resolves indirect transfers by caller and
instruction offset. A target can name a function or a pointer field of a linked
read-only table. Use name@file.c to distinguish duplicate local symbols.
Cross-function branches include both frames, so the bound also covers assembly
branches that keep the calling frame. Exception stacks are separate roots.

For example, this specification reads the main entry from its application
table and resolves a branch at offset 0x18 through a device operations table.

    {"roots": {"main": {"table": "ss_application", "offset": 16}},
     "indirect": {"start_device": {"0x18": [{"table": "device_ops", "offset": 8}]}}}

A pointer field with "nullable": true can be zero at an indirect call. A table
can name a DWARF "field" instead of a byte offset. "array": true reads every
entry, or the named field in each record if the array contains records. The specification must enumerate every installed
target at sites where the instructions cannot prove an immutable target.
An empty target list records a site whose registration path installs no callback.
An omitted site still requires a linked target.
For routines without compiler records the tool walks their instructions and
requires a consistent, constant stack displacement on each control-flow path.
The optional exception_frames list identifies assembly routines entered on
SP_ELx that temporarily select SP_EL0 to save or restore task registers.
An unknown frame, unresolved transfer or recursion prevents writing sizes.
A proven recursion limit goes in "bounded" at the caller and instruction
offset, with a "target" and the integer "max_active" count. A zero count
excludes that edge in the selected workload. All cycles must cross a
bounded edge. The proof of the bound belongs to the registration or caller.
A pinned external library cannot carry markers in its source. Its caller
declares it with SS_STACK_EXTERNAL_UNITS: the library's source files (the
DWARF units), its entries and its targets. Each unmarked indirect transfer in
those units may reach any target. The declaration stands only while it is
closed: the targets are exactly the functions whose addresses the units' code
and data produce, the units' code addresses no writable data but their own
variables, no entry has a parameter whose type can carry a function pointer
(void pointers are taken as the library's own data), and every call into the
units from outside them enters through an entry. A function pointer the units
call then can only come from the units themselves. Otherwise the image is
rejected, so the declaration cannot drift when the library's pin moves.
Use --diagnostics to identify which task entries need another proof.
"""

import argparse
from bisect import bisect_right
from collections import defaultdict
from dataclasses import dataclass
from functools import lru_cache
import json
from itertools import product
from pathlib import Path
import re
import struct

from capstone import Cs, CS_ARCH_ARM64, CS_MODE_ARM, CS_GRP_CALL, CS_GRP_JUMP, CS_GRP_RET
from capstone.arm64 import (ARM64_EXT_SXTH, ARM64_EXT_UXTW, ARM64_OP_IMM, ARM64_OP_MEM, ARM64_OP_REG,
                           ARM64_REG_SP, ARM64_SFT_LSL)
from elftools.dwarf.descriptions import describe_form_class
from elftools.dwarf.dwarf_expr import DWARFExprParser
from elftools.elf.elffile import ELFFile


class StackError(ValueError):
    pass


def type_of(die):
    die = die.get_DIE_from_attribute('DW_AT_type')
    while die.tag in ('DW_TAG_const_type', 'DW_TAG_volatile_type', 'DW_TAG_typedef'):
        die = die.get_DIE_from_attribute('DW_AT_type')
    return die


def carries_function_pointer(die, seen=None):
    """Whether a value of this DWARF type can hold or reach a function pointer; void pointers are taken as data."""
    seen = set() if seen is None else seen
    while die.tag in ('DW_TAG_const_type', 'DW_TAG_volatile_type', 'DW_TAG_typedef', 'DW_TAG_restrict_type',
                      'DW_TAG_atomic_type'):
        if 'DW_AT_type' not in die.attributes:
            return False
        die = die.get_DIE_from_attribute('DW_AT_type')
    if die.offset in seen:
        return False
    seen.add(die.offset)
    if die.tag in ('DW_TAG_base_type', 'DW_TAG_enumeration_type'):
        return False
    if die.tag == 'DW_TAG_subroutine_type':
        return True
    if die.tag in ('DW_TAG_pointer_type', 'DW_TAG_array_type'):
        return 'DW_AT_type' in die.attributes and carries_function_pointer(die.get_DIE_from_attribute('DW_AT_type'), seen)
    if die.tag in ('DW_TAG_structure_type', 'DW_TAG_union_type'):
        if 'DW_AT_declaration' in die.attributes:
            return True   # an incomplete record cannot be shown to hold none
        return any(member.tag == 'DW_TAG_member' and carries_function_pointer(type_of(member), seen)
                   for member in die.iter_children())
    return True


def pointer_members(record, offset=0, prefix=''):
    if record.tag not in ('DW_TAG_structure_type', 'DW_TAG_union_type'):
        return
    for member in record.iter_children():
        if member.tag != 'DW_TAG_member':
            continue
        spelling = member.attributes.get('DW_AT_name')
        location = member.attributes.get('DW_AT_data_member_location')
        if not spelling or not location or not isinstance(location.value, int):
            continue
        name = prefix + spelling.value.decode()
        field_offset = offset + location.value
        kind = type_of(member)
        if kind.tag == 'DW_TAG_pointer_type' and 'DW_AT_type' in kind.attributes:
            if type_of(kind).tag == 'DW_TAG_subroutine_type':
                yield name, field_offset
        else:
            yield from pointer_members(kind, field_offset, name + '.')


def stack_sizes(data):
    """Each LLVM record is an eight-byte link address followed by a ULEB128 byte count."""
    offset = 0
    sizes = {}
    while offset < len(data):
        if offset + 9 > len(data):
            raise StackError('truncated .stack_sizes record')
        address, = struct.unpack_from('<Q', data, offset)
        offset += 8
        size = 0
        for shift in range(0, 64, 7):
            if offset == len(data):
                raise StackError('truncated .stack_sizes byte count')
            byte = data[offset]
            offset += 1
            size |= (byte & 127) << shift
            if byte < 128 and size < 1 << 64:
                break
        else:
            raise StackError('out-of-range .stack_sizes byte count')
        if address in sizes and sizes[address] != size:
            raise StackError(f'conflicting .stack_sizes records for {address:#x}')
        sizes[address] = size
    return sizes


@dataclass(frozen=True)
class Symbol:
    name: str
    file: str
    address: int
    size: int
    section: int
    kind: str

    def label(self):
        return f'{self.name}@{self.file}' if self.file else self.name


class Image:
    def __init__(self, path):
        self.path = path
        self.names = defaultdict(set)
        self.functions = {}
        self.sections = {}
        self.read_only = set()
        self.mapping = defaultdict(dict)
        self.function_analysis = {}
        self.read_only_objects = defaultdict(set)
        self.static_objects = set()
        self.callback_markers = defaultdict(dict)
        self.callback_loads = defaultdict(dict)
        self.callback_targets = defaultdict(set)
        self.call_bounds = {}
        self.external_declarations = set()
        self.external_units = {}
        self.object_sizes = {}
        self.writable = []
        with path.open('rb') as source:
            elf = ELFFile(source)
            if elf['e_machine'] != 'EM_AARCH64' or not elf.little_endian or elf['e_type'] != 'ET_EXEC':
                raise StackError('expected a linked little-endian AArch64 executable')
            sizes, symbols = (elf.get_section_by_name(name) for name in ('.stack_sizes', '.symtab'))
            if sizes is None or symbols is None:
                raise StackError('image needs .stack_sizes and .symtab')
            self.frames = stack_sizes(sizes.data())
            executable = set()
            for index, section in enumerate(elf.iter_sections()):
                if section['sh_flags'] & 3 == 3:
                    self.writable.append((section['sh_addr'], section['sh_addr'] + section['sh_size']))
                if section['sh_type'] == 'SHT_PROGBITS' and section['sh_flags'] & 2:
                    self.sections[index] = (section['sh_addr'], section.data())
                    if not section['sh_flags'] & 1:
                        self.read_only.add(index)
                    if section['sh_flags'] & 4:
                        executable.add(index)

            file = ''
            for symbol in symbols.iter_symbols():
                kind = symbol['st_info']['type']
                if kind == 'STT_FILE':
                    file = symbol.name
                    continue
                section, address = symbol['st_shndx'], symbol['st_value']
                if section not in self.sections or not symbol.name:
                    continue
                if symbol.name.split('.', 1)[0] in ('$x', '$d'):
                    if section in executable:
                        self.mapping[section][address] = symbol.name[1] == 'x'
                    continue
                if kind == 'STT_OBJECT':
                    self.object_sizes[address] = max(self.object_sizes.get(address, 0), symbol['st_size'])
                entry = Symbol(symbol.name, file if symbol['st_info']['bind'] == 'STB_LOCAL' else '',
                               address, symbol['st_size'], section, kind)
                self.names[entry.name].add(entry)
                if entry.file:
                    self.names[entry.label()].add(entry)
                if kind == 'STT_OBJECT' and section in self.read_only:
                    self.read_only_objects[address].add(entry)
                if kind == 'STT_OBJECT' and entry.size:
                    self.static_objects.add(address)
                if kind == 'STT_FUNC' and entry.size and section in executable:
                    existing = self.functions.get(address)
                    if existing is None or existing.size < entry.size:
                        self.functions[address] = entry
            metadata = elf.get_section_by_name('.sunstone_callbacks')
            if metadata is not None:
                begin = metadata['sh_offset']
                end = begin + metadata['sh_size']
                if (metadata['sh_type'] != 'SHT_PROGBITS' or metadata['sh_flags'] & 2 or
                        any(segment['p_type'] == 'PT_LOAD' and segment['p_offset'] < end and
                            begin < segment['p_offset'] + segment['p_filesz'] for segment in elf.iter_segments())):
                    raise StackError('callback declarations must be outside the loadable image')
                self.read_callback_records(metadata.data())
        self.disassembler = Cs(CS_ARCH_ARM64, CS_MODE_ARM)
        self.disassembler.detail = True
        self.marks = {section: sorted(marks) for section, marks in self.mapping.items()}
        self.source = None
        self.members = {}

        # Application and linker-defined callbacks already have immutable
        # declarations in the application ABI, including external applications.
        used = {key for records in (self.callback_markers, self.callback_loads) for markers in records.values()
                for keys in markers.values() for key in keys}
        self.callback_targets.update(linked_application_slots(self, used))
        for declaration in self.external_declarations:
            self.declare_external_units(*declaration)

    def read_callback_records(self, data):
        addresses = sorted(self.functions)
        header = struct.Struct('<QQII')
        requirements = defaultdict(set)
        offset = 0
        while offset < len(data):
            if len(data) - offset < header.size:
                raise StackError('truncated callback declaration')
            pc, target, kind, size = header.unpack_from(data, offset)
            if size <= header.size or size % 8 or size > len(data) - offset or kind not in range(1, 12):
                raise StackError(f'invalid callback declaration at section offset {offset:#x}')
            payload = data[offset + header.size:offset + size]
            if kind in (4, 5):
                if len(payload) <= 8:
                    raise StackError(f'truncated callback table declaration at section offset {offset:#x}')
                field, stride = struct.unpack_from('<II', payload)
                payload = payload[8:]
            if kind == 9:
                if len(payload) <= 12:
                    raise StackError(f'truncated call bound at section offset {offset:#x}')
                caller, maximum = struct.unpack_from('<Qi', payload)
                payload = payload[12:]
            strings = 3 if kind == 11 else 2 if kind in (1, 7, 8) else 1
            fields = payload.split(b'\0', strings)
            if len(fields) != strings + 1 or not all(fields[:-1]) or any(fields[-1]):
                raise StackError(f'invalid callback declaration strings at section offset {offset:#x}')
            offset += size
            if not pc:
                continue  # The linker discarded the owner of the record.
            slot = fields[0].decode('ascii')
            if kind == 11:
                if target:
                    raise StackError(f'external units {slot}: declaration has a target')
                self.external_declarations.add(tuple(tuple(field.decode('ascii').split()) for field in fields[:3]))
                continue
            if kind == 10:
                if pc not in self.static_objects or target not in self.functions:
                    raise StackError(f'{slot}: invalid static callback declaration')
                self.callback_targets[slot].add(target)
                continue
            index = bisect_right(addresses, pc) - 1
            function = self.functions[addresses[index]] if index >= 0 else None
            if function is None or pc >= function.address + function.size or pc % 4:
                raise StackError(f'callback declaration PC {pc:#x} lies outside a sized function')
            if kind in (1, 8):
                register = fields[1].decode('ascii')
                if target or register not in {f'x{i}' for i in range(31)}:
                    raise StackError(f'{slot}: invalid callback register {register!r}')
                records = self.callback_loads if kind == 8 else self.callback_markers
                records[function.address].setdefault((pc, register[1:]), set()).add(slot)
            elif kind == 3:
                if target:
                    raise StackError(f'{slot}: empty callback declaration has a target')
                self.callback_targets[slot]
            elif target and kind in (4, 5):
                self.callback_targets[slot].update(self.callback_table(target, field, stride, kind == 5))
            elif kind == 6:
                if not target:
                    self.callback_targets[slot]
            elif kind == 7:
                if target:
                    raise StackError(f'{slot}: required callback declaration has a target')
                requirements[slot].add(fields[1].decode('ascii'))
            elif kind == 9:
                # An inlined copy can appear in another caller. Its edges
                # need a proof of their own.
                if caller != function.address or not target:
                    continue
                key = (caller, target)
                if (maximum < 0 or target not in self.functions or
                        self.call_bounds.setdefault(key, maximum) != maximum):
                    raise StackError(f'{slot}: invalid or conflicting call bound')
            elif target:
                if target not in self.functions:
                    raise StackError(f'{slot}: callback target {target:#x} is not a sized function entry')
                self.callback_targets[slot].add(target)

        while requirements:
            ready = [slot for slot, needs in requirements.items()
                     if needs <= self.callback_targets.keys() and not needs & requirements.keys()]
            if not ready:
                for slot in requirements:
                    self.callback_targets.pop(slot, None)
                break
            for slot in ready:
                self.callback_targets[slot].update(target for needed in requirements.pop(slot)
                                                   for target in self.callback_targets[needed])

    def declare_external_units(self, units, entries, targets):
        """Check that a pinned library's declaration is closed, then resolve its unmarked transfers to its targets."""
        label = 'external units ' + ' '.join(units)
        if len(set(units)) != len(units) or not entries or not targets:
            raise StackError(f'{label}: expected distinct units, entries and targets')
        functions, variables, parameters = self.unit_definitions(units, label)
        if functions & self.external_units.keys():
            raise StackError(f'{label}: a unit is already declared')
        entry_addresses = set()
        for name in entries:
            address = self.symbol(name).address
            if address not in functions or name not in parameters:
                raise StackError(f'{label}: entry {name} is not an external function of the units')
            if parameters[name]:
                raise StackError(f'{label}: entry {name} has a parameter that can carry a function pointer')
            entry_addresses.add(address)
        declared = {self.target(name): name for name in targets}
        extents = [(address, address + max(self.object_sizes.get(address, 0), size)) for address, size in variables]
        produced = defaultdict(set)
        foreign = set()
        for address in functions:
            for value, site in formed_addresses(self, self.functions[address]):
                if value in self.functions:
                    produced[value].add(site)
                elif (any(start <= value < end for start, end in self.writable) and
                      not any(start <= value < end for start, end in extents)):
                    foreign.add(f'{value:#x} at {site}')
        if foreign:
            raise StackError(f'{label}: the units address writable data outside their variables: '
                             + ', '.join(sorted(foreign)))
        for start, end in extents:
            for word in range(start + (-start % 8), end - 7, 8):
                value = self.word_at(word)
                if value in self.functions:
                    produced[value].add(f'{word:#x}')
        missing = sorted(f'{self.label(value)} (taken at {", ".join(sorted(sites))})'
                         for value, sites in produced.items() if value not in declared)
        stale = sorted(name for address, name in declared.items() if address not in produced)
        if missing or stale:
            raise StackError(f'{label}: targets are not the functions the units take'
                             + (f'; undeclared {", ".join(missing)}' if missing else '')
                             + (f'; never taken {", ".join(stale)}' if stale else ''))
        unit = {'label': label, 'functions': functions, 'entries': entry_addresses, 'targets': sorted(declared)}
        for address in functions:
            self.external_units[address] = unit

    def unit_definitions(self, units, label):
        """The linked functions, variables and external functions' parameter checks of the named DWARF units."""
        functions, variables, parameters = set(), set(), {}
        found = defaultdict(int)
        with self.path.open('rb') as stream:
            elf = ELFFile(stream)
            if not elf.has_dwarf_info():
                raise StackError(f'{label}: external units need DWARF')
            dwarf = elf.get_dwarf_info()
            for unit in dwarf.iter_CUs():
                name = unit.get_top_DIE().attributes.get('DW_AT_name')
                name = name and Path(name.value.decode()).name
                if name not in units:
                    continue
                found[name] += 1
                parser = DWARFExprParser(unit.structs)
                for die in unit.iter_DIEs():
                    if die.tag == 'DW_TAG_subprogram':
                        low = die.attributes.get('DW_AT_low_pc')
                        if not low or not low.value:
                            continue   # declared, inlined only, or discarded by the linker
                        if low.value not in self.functions:
                            raise StackError(f'{label}: {name} code at {low.value:#x} is not a sized function')
                        functions.add(low.value)
                        named = die
                        # An out-of-line copy of an inlined function, or a definition apart from its declaration,
                        # takes its name, linkage and parameter types from the DIE it refers to.
                        while 'DW_AT_name' not in named.attributes:
                            reference = {'DW_AT_specification', 'DW_AT_abstract_origin'} & named.attributes.keys()
                            if not reference:
                                break
                            named = named.get_DIE_from_attribute(min(reference))
                        spelling = named.attributes.get('DW_AT_name')
                        if spelling and 'DW_AT_external' in named.attributes:
                            parameters[spelling.value.decode()] = any(
                                child.tag == 'DW_TAG_unspecified_parameters' or
                                (child.tag == 'DW_TAG_formal_parameter' and
                                 ('DW_AT_type' not in child.attributes or carries_function_pointer(type_of(child))))
                                for child in named.iter_children())
                    elif die.tag == 'DW_TAG_variable':
                        location = die.attributes.get('DW_AT_location')
                        if location is None or not isinstance(location.value, (bytes, list)):
                            continue
                        ops = parser.parse_expr(location.value)
                        if len(ops) != 1 or ops[0].op_name not in ('DW_OP_addr', 'DW_OP_addrx'):
                            continue
                        address, = ops[0].args
                        if ops[0].op_name == 'DW_OP_addrx':
                            address = dwarf.get_addr(unit, address)
                        size = type_of(die).attributes.get('DW_AT_byte_size')
                        if address:
                            variables.add((address, size.value if size and isinstance(size.value, int) else 0))
        if any(found[name] != 1 for name in units):
            raise StackError(f'{label}: expected one DWARF unit for each of '
                             + ', '.join(f'{name} (found {found[name]})' for name in units))
        return functions, variables, parameters

    def word_at(self, address):
        for start, data in self.sections.values():
            if start <= address <= start + len(data) - 8:
                return struct.unpack_from('<Q', data, address - start)[0]
        return None

    def callback_table(self, address, field, stride, array):
        symbols = self.read_only_objects.get(address, ())
        extents = {symbol.size for symbol in symbols}
        if field % 8 or stride % 8 or field + 8 > stride or len(extents) != 1:
            raise StackError(f'{address:#x}: invalid read-only callback table')
        size, = extents
        if size % stride or (not array and size != stride):
            raise StackError(f'{address:#x}: callback table extent does not match its declaration')
        symbol = next(iter(symbols))
        for entry in range(0, size, stride):
            target, = struct.unpack('<Q', self.read(symbol, entry + field, 8))
            if target:
                if target not in self.functions:
                    raise StackError(f'{symbol.label()}+{entry + field:#x}: invalid callback target {target:#x}')
                yield target

    def symbol(self, name):
        entries = self.names.get(name, ())
        if len(entries) != 1:
            choices = ', '.join(sorted(f'{s.label()} ({s.address:#x})' for s in entries))
            raise StackError(f'{name}: expected one ELF symbol' + (f', found {choices}' if choices else ''))
        return next(iter(entries))

    def read(self, symbol, offset, size):
        base, data = self.sections[symbol.section]
        start = symbol.address + offset - base
        if not 0 <= offset <= symbol.size - size or not 0 <= start <= len(data) - size:
            raise StackError(f'{symbol.label()}+{offset:#x}: outside symbol extent')
        return data[start:start + size]

    def immutable_table(self, name):
        symbol = self.symbol(name)
        if symbol.kind != 'STT_OBJECT' or symbol.section not in self.read_only:
            raise StackError(f'{name}: expected a read-only object')
        return symbol

    def read_only_at(self, address, size):
        for section in self.read_only:
            start, data = self.sections[section]
            if start <= address <= start + len(data) - size:
                offset = address - start
                return data[offset:offset + size]
        return None

    def pointer_at(self, address):
        data = self.read_only_at(address, 8) if address % 8 == 0 else None
        return struct.unpack('<Q', data)[0] if data is not None else None

    def field_offsets(self, symbol, name, array):
        """Find one function pointer member in the variable or each array record."""
        if symbol not in self.members:
            self.members[symbol] = self.find_fields(symbol)
        offsets = self.members[symbol].get(name, set())
        if len(offsets) != 1:
            raise StackError(f'{symbol.label()}.{name}: expected one linked function-pointer offset')
        offset, stride = next(iter(offsets))
        if array:
            if stride is None or stride < offset + 8 or symbol.size < stride or symbol.size % stride:
                raise StackError(f'{symbol.label()}.{name}: expected a complete array of records')
            return range(offset, symbol.size, stride)
        if stride is not None:
            raise StackError(f'{symbol.label()}.{name}: select fields in an array with array: true')
        return (offset,)

    def find_fields(self, symbol):
        offsets = defaultdict(set)
        with self.path.open('rb') as stream:
            elf = ELFFile(stream)
            if not elf.has_dwarf_info():
                raise StackError(f'{symbol.label()}: named fields need DWARF')
            dwarf = elf.get_dwarf_info()
            for unit in dwarf.iter_CUs():
                unit_name = unit.get_top_DIE().attributes.get('DW_AT_name')
                if symbol.file and unit_name and Path(unit_name.value.decode()).name != Path(symbol.file).name:
                    continue
                parser = DWARFExprParser(unit.structs)
                for die in unit.iter_DIEs():
                    if die.tag != 'DW_TAG_variable':
                        continue
                    name, loc = map(die.attributes.get, ('DW_AT_name', 'DW_AT_location'))
                    if not name or name.value.decode() != symbol.name or loc is None:
                        continue
                    if not isinstance(loc.value, (bytes, list)):
                        continue
                    ops = parser.parse_expr(loc.value)
                    if len(ops) != 1 or ops[0].op_name not in ('DW_OP_addr', 'DW_OP_addrx'):
                        continue
                    address, = ops[0].args
                    if ops[0].op_name == 'DW_OP_addrx':
                        address = dwarf.get_addr(unit, address)
                    if address != symbol.address:
                        continue
                    record = type_of(die)
                    stride = None
                    if record.tag == 'DW_TAG_array_type':
                        record = type_of(record)
                        size = record.attributes.get('DW_AT_byte_size')
                        if not size or not isinstance(size.value, int) or size.value <= 0:
                            continue
                        stride = size.value
                    for name, offset in pointer_members(record):
                        offsets[name].add((offset, stride))
        return offsets

    def targets(self, spec, optional=False):
        if isinstance(spec, int):
            addresses = [spec]
        elif isinstance(spec, str):
            addresses = [self.symbol(spec).address]
        else:
            table = self.immutable_table(spec['table'])
            if 'field' in spec:
                offsets = self.field_offsets(table, spec['field'], spec.get('array') is True)
            elif spec.get('array') is True:
                if table.size % 8 or table.size == 0:
                    raise StackError(f'{table.label()}: expected complete pointer entries')
                offsets = range(0, table.size, 8)
            else:
                offsets = (spec['offset'],)
            addresses = []
            for offset in offsets:
                if (table.address + offset) % 8:
                    raise StackError(f'{table.label()}+{offset:#x}: unaligned pointer field')
                address, = struct.unpack('<Q', self.read(table, offset, 8))
                if address or not optional or spec.get('nullable') is not True:
                    addresses.append(address)
        for address in addresses:
            if address not in self.functions:
                raise StackError(f'{spec}: {address:#x} is not a sized function entry')
        return addresses

    def target(self, spec):
        addresses = self.targets(spec)
        if len(addresses) != 1:
            raise StackError(f'{spec}: expected one function')
        return addresses[0]

    def label(self, address):
        return self.functions[address].label()

    def instructions(self, function):
        marks = self.marks.get(function.section, [])
        begin, end = function.address, function.address + function.size
        mark = bisect_right(marks, begin)
        while begin < end:
            stop = min(end, marks[mark]) if mark < len(marks) else end
            if not mark or self.mapping[function.section][marks[mark - 1]]:
                data = self.read(function, begin - function.address, stop - begin)
                at = begin
                for instruction in self.disassembler.disasm(data, begin):
                    yield instruction
                    at += instruction.size
                if at != stop:
                    raise StackError(f'{function.label()}+{at - function.address:#x}: undecodable instruction')
            begin = stop
            mark += 1

    def site(self, function, address):
        return f'{self.label(function)}+{address - function:#x}{self.location(address)}'

    def location(self, address):
        if self.source is None:
            intervals = []
            with self.path.open('rb') as stream:
                elf = ELFFile(stream)
                if elf.has_dwarf_info():
                    dwarf = elf.get_dwarf_info()
                    for unit in dwarf.iter_CUs():
                        program = dwarf.line_program_for_CU(unit)
                        if program is None:
                            continue
                        previous = None
                        for entry in program.get_entries():
                            state = entry.state
                            if state is None:
                                continue
                            if previous and previous.address < state.address:
                                index = previous.file - (program.header.version < 5)
                                if previous.line and 0 <= index < len(program.header.file_entry):
                                    filename = program.header.file_entry[index].name.decode(errors='replace')
                                    intervals.append((previous.address, state.address, filename, previous.line))
                            previous = None if state.end_sequence else state
            self.source = sorted(set(intervals))
        index = bisect_right(self.source, (address, 1 << 64)) - 1
        if index >= 0:
            start, end, name, line = self.source[index]
            if start <= address < end:
                return f' ({name}:{line})'
        return ''


def immediate(operand):
    if operand.shift.type == ARM64_SFT_LSL:
        return operand.imm << operand.shift.value
    if operand.shift.type == 0:
        return operand.imm
    return None


def stack_change(insn):
    """The change in SP, or None for a write whose displacement is unknown."""
    operands = insn.operands
    if (insn.mnemonic in ('add', 'sub') and len(operands) == 3 and
            all(o.type == ARM64_OP_REG and o.reg == ARM64_REG_SP for o in operands[:2]) and
            operands[2].type == ARM64_OP_IMM):
        value = immediate(operands[2])
        return None if value is None else (value if insn.mnemonic == 'add' else -value)
    if insn.writeback:
        for index, operand in enumerate(operands):
            if operand.type == ARM64_OP_MEM and operand.mem.base == ARM64_REG_SP:
                if index + 1 == len(operands):
                    return operand.mem.disp
                update = operands[index + 1]
                return update.imm if update.type == ARM64_OP_IMM else None
    written = insn.regs_access()[1]
    return None if any(insn.reg_name(reg) in ('sp', 'wsp') for reg in written) else 0


def successors(insn):
    """The local continuation addresses. None denotes a transfer out of the routine."""
    groups = insn.groups
    if CS_GRP_RET in groups or insn.mnemonic in ('eret', 'eretaa', 'eretab', 'drps'):
        return (None,)
    following = insn.address + insn.size
    if CS_GRP_CALL in groups or CS_GRP_JUMP not in groups:
        return (following,)
    operand = insn.operands[-1]
    if operand.type != ARM64_OP_IMM:
        return (None,)
    if insn.mnemonic == 'b':
        return (operand.imm,)
    return (operand.imm, following)


def disassembled_frame(image, address, instructions, local_jumps, exception=False):
    """Verify a frame by following AAPCS64 stack-pointer changes through the ELF."""
    function = image.functions[address]
    by_address = {insn.address: insn for insn in instructions}
    depths = {}
    pending = [(address, 0, 1)]
    peak = 0
    while pending:
        pc, depth, bank = pending.pop()
        if pc in depths:
            if depths[pc] != (depth, bank):
                raise StackError(f'{image.site(address, pc)}: inconsistent SP at control-flow join')
            continue
        depths[pc] = (depth, bank)
        if pc not in by_address:
            raise StackError(f'{image.site(address, pc)}: no instruction at SP proof entry')
        insn = by_address[pc]
        if insn.mnemonic == 'msr' and insn.op_str.startswith('spsel,'):
            if not exception or insn.op_str not in ('spsel, #0', 'spsel, #1'):
                raise StackError(f'{image.site(address, pc)}: unproved stack-bank selection')
            bank = insn.operands[1].imm
        if insn.mnemonic == 'msr' and insn.op_str.startswith('sp_el'):
            raise StackError(f'{image.site(address, pc)}: direct stack-bank write')
        if not bank and CS_GRP_CALL in insn.groups:
            raise StackError(f'{image.site(address, pc)}: call while SP_EL0 is selected')
        change = stack_change(insn) if bank else 0
        if change is None:
            raise StackError(f'{image.site(address, pc)}: unknown SP change in {insn.mnemonic} {insn.op_str}')
        if bank and not insn.writeback and any(operand.type == ARM64_OP_MEM and operand.mem.base == ARM64_REG_SP and
                                              operand.mem.disp < 0 for operand in insn.operands):
            raise StackError(f'{image.site(address, pc)}: stack access below SP')
        depth -= change
        if depth < 0:
            raise StackError(f'{image.site(address, pc)}: SP exceeds its entry value')
        peak = max(peak, depth)
        for target in local_jumps.get(pc, successors(insn)):
            if target is not None and address <= target < address + function.size:
                pending.append((target, depth, bank))
            elif (depth or (not bank and insn.mnemonic not in ('eret', 'eretaa', 'eretab')) or
                  (target == insn.address + insn.size and insn.mnemonic != 'b')):
                raise StackError(f'{image.site(address, pc)}: unbalanced or unterminated SP path')
    return peak


def register_name(insn, register):
    """Use the same name for both widths of a general register."""
    name = insn.reg_name(register)
    if name in ('fp', 'lr'):
        return '29' if name == 'fp' else '30'
    return name[1:] if name and name[0] in 'wx' else name


PRESERVED_REGISTERS = frozenset(str(number) for number in range(19, 30))
SWITCH_OFFSETS = {
    'ldrb': (struct.Struct('<B'), 0, 2),
    'ldrh': (struct.Struct('<H'), 1, 2),
    'ldrsw': (struct.Struct('<i'), 2, 0),
}


def switch_cases(image, block, compare, index_write, index_copy, jump, carried, *, upper_zero=False):
    """Decode read-only relative offsets after an unsigned range check."""
    if (compare.mnemonic != 'cmp' or
            len(compare.operands) != 2 or compare.operands[0].type != ARM64_OP_REG or
            compare.operands[1].type != ARM64_OP_IMM):
        return None
    upper = immediate(compare.operands[1])
    if upper is None:
        return None
    register = compare.operands[0].reg
    index = register_name(compare, register)
    # A W compare bounds the low half. The addressing register needs an X
    # compare or a W write that clears the high half before the load.
    full_index = compare.reg_name(register).startswith('x') or index_write is not None or upper_zero
    indices = {index: full_index}
    if index_copy is not None:
        indices[register_name(index_copy, index_copy.operands[0].reg)] = True
    definitions = {}
    bases = {}
    tables = {}
    dispatches = {}

    def operand_definition(insn, operand):
        return definitions.get(register_name(insn, operand.reg)) if operand.type == ARM64_OP_REG else None

    for insn in block:
        operands = insn.operands
        if insn.mnemonic == 'adr':
            bases[insn.address] = operands[1].imm
        if insn.mnemonic == 'add' and len(operands) == 3 and operands[2].type == ARM64_OP_IMM:
            page = operand_definition(insn, operands[1])
            offset = immediate(operands[2])
            if (page is not None and page.mnemonic == 'adrp' and offset is not None and
                    insn.reg_name(operands[0].reg).startswith('x')):
                bases[insn.address] = page.operands[1].imm + offset
        if insn.mnemonic in SWITCH_OFFSETS and len(operands) == 2 and operands[1].type == ARM64_OP_MEM:
            entry, scale, _ = SWITCH_OFFSETS[insn.mnemonic]
            field = operands[1]
            reg = register_name(insn, field.mem.base)
            definition = definitions.get(reg)
            base = bases.get(definition.address) if definition is not None else None
            carried_base = carried.get(insn.address) if definition is None else None
            if carried_base:
                base = carried_base[0]
            index = register_name(insn, field.mem.index)
            bounded = index in indices if field.ext == ARM64_EXT_UXTW else not field.ext and indices.get(index, False)
            if (base is not None and not field.mem.disp and field.shift.type in (0, ARM64_SFT_LSL) and
                    field.shift.value == scale and not insn.writeback and bounded):
                table = image.read_only_at(base, entry.size * (upper + 1))
                if table is not None:
                    offsets = [offset for offset, in entry.iter_unpack(table)]
                    claim = (insn.address, reg, carried_base) if carried_base else None
                    tables[insn.address] = (offsets, claim)
        if (insn.mnemonic == 'add' and len(operands) == 3 and operands[2].type == ARM64_OP_REG and
                operands[2].shift.type in (0, ARM64_SFT_LSL) and
                insn.reg_name(operands[0].reg).startswith('x')):
            code_base = operand_definition(insn, operands[1])
            load = operand_definition(insn, operands[2])
            if (code_base is not None and code_base.mnemonic == 'adr' and load is not None and
                    load.address in tables and operands[2].shift.value == SWITCH_OFFSETS[load.mnemonic][2] and
                    (not operands[2].ext or (operands[2].ext == ARM64_EXT_SXTH and load.mnemonic == 'ldrh'))):
                offsets, claim = tables[load.address]
                if operands[2].ext == ARM64_EXT_SXTH:
                    offsets = [offset - 65536 if offset >= 32768 else offset for offset in offsets]
                targets = {code_base.operands[1].imm + (offset << operands[2].shift.value) for offset in offsets}
                dispatches[insn.address] = (targets, claim)
        checked_copy = (insn.mnemonic == 'mov' and len(operands) == 2 and
                        all(op.type == ARM64_OP_REG and insn.reg_name(op.reg).startswith('w') for op in operands) and
                        register_name(insn, operands[1].reg) in indices)
        for register in insn.regs_access()[1]:
            reg = register_name(insn, register)
            definitions[reg] = insn
            indices.pop(reg, None)
        if checked_copy:
            indices[register_name(insn, operands[0].reg)] = True
    definition = definitions.get(register_name(jump, jump.operands[0].reg))
    return dispatches.get(definition.address) if definition is not None else None


def flags_path(by_pc, predecessors, guard):
    """Trace the guard through unique predecessors and flag-preserving branches."""
    path = [guard]
    seen = {guard.address}
    while len(predecessors[path[-1].address]) == 1:
        before, = predecessors[path[-1].address]
        if before in seen:
            break
        insn = by_pc[before]
        if (CS_GRP_CALL in insn.groups or CS_GRP_RET in insn.groups or
                (CS_GRP_JUMP in insn.groups and insn.mnemonic not in ('b', 'cbnz', 'cbz', 'tbnz', 'tbz')) or
                insn.mnemonic in ('brk', 'hlt', 'hvc', 'smc', 'svc', 'udf')):
            break
        path.append(insn)
        seen.add(before)
        if ((insn.mnemonic == 'msr' and insn.op_str.startswith('nzcv,')) or
                any(insn.reg_name(reg) == 'nzcv' for reg in insn.regs_access()[1])):
            return list(reversed(path))
    return []


def switch_index_write(instructions, compare_index):
    """Find a dominating W write that clears the table index's upper half."""
    compare = instructions[compare_index]
    if compare.mnemonic != 'cmp' or compare.operands[0].type != ARM64_OP_REG:
        return None
    register = compare.operands[0].reg
    if not compare.reg_name(register).startswith('w'):
        return None
    index = register_name(compare, register)
    for i in range(compare_index - 1, -1, -1):
        insn = instructions[i]
        if (insn.address + insn.size != instructions[i + 1].address or
                any(group in insn.groups for group in (CS_GRP_CALL, CS_GRP_JUMP, CS_GRP_RET))):
            return None
        written = insn.regs_access()[1]
        if any(register_name(insn, reg) == index for reg in written):
            return i if register in written and not any(insn.reg_name(reg) == 'nzcv' for reg in written) else None
    return None


def carried_table_bases(instructions):
    """Choose the preceding literal assignment for each indexed load."""
    materializations = defaultdict(dict)
    latest = {}
    by_load = {}
    for page, add in zip(instructions, instructions[1:]):
        if page.mnemonic in SWITCH_OFFSETS and len(page.operands) == 2 and page.operands[1].type == ARM64_OP_MEM:
            reg = register_name(page, page.operands[1].mem.base)
            if reg in latest:
                by_load[page.address] = (reg, latest[reg])
        if page.mnemonic == 'adr':
            reg = register_name(page, page.operands[0].reg)
            base = page.operands[1].imm
            latest[reg] = base
            materializations[reg, base][page.address] = page.address
        if (page.mnemonic != 'adrp' or add.mnemonic != 'add' or page.address + page.size != add.address or
                len(add.operands) != 3 or add.operands[0].type != ARM64_OP_REG or
                add.operands[1].type != ARM64_OP_REG or add.operands[2].type != ARM64_OP_IMM):
            continue
        register = page.operands[0].reg
        if add.operands[0].reg == register == add.operands[1].reg:
            reg = register_name(page, register)
            offset = immediate(add.operands[2])
            if reg.isdecimal() and offset is not None:
                base = page.operands[1].imm + offset
                latest[reg] = base
                materializations[reg, base][page.address] = add.address
    # Lexical order supplies a single candidate. The control-flow proof must
    # establish that same value on every path that reaches the load.
    return {site: (base, materializations[reg, base]) for site, (reg, base) in by_load.items()}


def preserved_table_base(instructions, local_jumps, claim):
    """Check that each reachable table load has its constant base."""
    load, register, (_, pages) = claim
    adds = set(pages.values())
    by_address = {insn.address: insn for insn in instructions}
    start = instructions[0].address
    incoming = {start: {}}
    pending = [start]

    def full_register(insn, operand):
        if operand.type != ARM64_OP_REG:
            return None
        name = insn.reg_name(operand.reg)
        if name in ('fp', 'lr') or (name.startswith('x') and name[1:].isdigit()):
            return register_name(insn, operand.reg)
        return None

    while pending:
        address = pending.pop()
        before = incoming[address]
        if address == load and before.get(register) != 'base':
            return False
        insn = by_address[address]
        written = {register_name(insn, reg) for reg in insn.regs_access()[1]}
        after = {reg: definition for reg, definition in before.items() if reg not in written}
        if CS_GRP_CALL in insn.groups:
            operand = insn.operands[-1]
            if operand.type == ARM64_OP_IMM and operand.imm in by_address:
                return False
            after = {reg: definition for reg, definition in after.items() if reg in PRESERVED_REGISTERS}
        if address in pages:
            after[register] = 'base' if pages[address] == address else pages[address]
        elif address in adds and before.get(register) == address:
            after[register] = 'base'
        elif insn.mnemonic == 'mov' and len(insn.operands) == 2:
            destination, source = (full_register(insn, operand) for operand in insn.operands)
            if destination in written and source in before:
                after[destination] = before[source]
        for target in local_jumps.get(address, successors(insn)):
            if target not in by_address:
                continue
            previous = incoming.get(target)
            # Keep only register values established by every incoming path.
            merged = after if previous is None else dict(previous.items() & after.items())
            if previous != merged:
                incoming[target] = merged
                pending.append(target)
    return True


def zero_upper_half_at(instructions, local_jumps, compare):
    """Check the compared register's upper half on every incoming path."""
    register = register_name(compare, compare.operands[0].reg)
    by_address = {insn.address: insn for insn in instructions}
    pending = [(instructions[0].address, False)]
    visited = set()
    while pending:
        address, upper_zero = pending.pop()
        if (address, upper_zero) in visited:
            continue
        visited.add((address, upper_zero))
        if address == compare.address and not upper_zero:
            return False

        insn = by_address[address]
        if CS_GRP_CALL in insn.groups:
            operand = insn.operands[-1]
            if (operand.type == ARM64_OP_IMM and operand.imm in by_address and
                    operand.imm != address + insn.size):
                return False
            if register not in PRESERVED_REGISTERS:
                upper_zero = False
        elif (CS_GRP_JUMP in insn.groups and CS_GRP_RET not in insn.groups and address not in local_jumps and
              insn.operands[-1].type != ARM64_OP_IMM):
            return False
        elif insn.mnemonic not in ('cmp', 'cmn', 'ccmp', 'ccmn', 'tst'):
            # Capstone may attribute a W write to a comparison without a destination.
            for reg in insn.regs_access()[1]:
                if register_name(insn, reg) == register:
                    upper_zero = insn.reg_name(reg).startswith('w')
                    if not upper_zero:
                        break

        for target in local_jumps.get(address, successors(insn)):
            if target in by_address:
                pending.append((target, upper_zero))
    return True


def local_switches(image, instructions):
    """Prove the dispatch is range-checked and each case stays in the routine."""
    if not any(insn.mnemonic == 'br' for insn in instructions):
        return {}
    block_start = 0
    switches = {}
    upper_zero_checks = []
    transfers = set()
    indirect = set()
    positions = {insn.address: i for i, insn in enumerate(instructions)}
    by_pc = {insn.address: insn for insn in instructions}
    carried = carried_table_bases(instructions)
    taken_guards = defaultdict(list)
    predecessors = defaultdict(set)
    for i, insn in enumerate(instructions):
        if insn.mnemonic == 'b.ls':
            taken_guards[insn.operands[0].imm].append(i)
        for successor in successors(insn):
            if successor in by_pc:
                predecessors[successor].add(insn.address)
    for position, insn in enumerate(instructions):
        groups = insn.groups
        if CS_GRP_JUMP in groups and CS_GRP_CALL not in groups and CS_GRP_RET not in groups and (
                insn.operands and insn.operands[-1].type != ARM64_OP_IMM):
            indirect.add(insn.address)
        if insn.mnemonic == 'br':
            previous = instructions[block_start - 1] if block_start else None
            guard_index = None
            guard_taken = False
            if previous and previous.mnemonic == 'b.hi':
                guard_index = block_start - 1
            elif previous and (previous.mnemonic in ('b', 'br') or CS_GRP_RET in previous.groups):
                entry = instructions[block_start].address
                candidates = taken_guards[entry]
                if len(candidates) == 1:
                    guard_index, = candidates
                    guard_taken = True
            if guard_index is not None:
                flags = flags_path(by_pc, predecessors, instructions[guard_index])
                if flags:
                    compare = flags[0]
                    compare_index = positions[compare.address]
                    index_write = switch_index_write(instructions, compare_index)
                    first = index_write + 1 if index_write is not None else compare_index
                    before_compare = instructions[first:compare_index]
                    copy = instructions[compare_index - 1] if compare_index else None
                    index_copy = (copy if copy and compare.mnemonic == 'cmp' and copy.mnemonic == 'mov' and
                                  copy.address + copy.size == compare.address and len(copy.operands) == 2 and
                                  all(op.type == ARM64_OP_REG and copy.reg_name(op.reg).startswith('w')
                                      for op in copy.operands) and
                                  copy.operands[1].reg == compare.operands[0].reg else None)
                    block = instructions[block_start:position]
                    contiguous = all(a.address + a.size == b.address for part in ([*before_compare, compare], [*block, insn])
                                     for a, b in zip(part, part[1:]))
                    decoded = None
                    independent_index = False
                    needs_upper_zero_proof = False
                    if contiguous and (guard_taken or flags[-1].address + flags[-1].size ==
                                       instructions[block_start].address):
                        decoded = switch_cases(image, block, compare, None, None, insn, carried)
                        independent_index = decoded is not None
                        if not independent_index:
                            decoded = switch_cases(image, block, compare, index_write, index_copy, insn, carried)
                        if decoded is None:
                            decoded = switch_cases(image, block, compare, None, None, insn, carried, upper_zero=True)
                            needs_upper_zero_proof = decoded is not None
                    if decoded is not None and decoded[0] <= by_pc.keys():
                        targets, claim = decoded
                        register = compare.operands[0].reg
                        index = register_name(compare, register)
                        indices = {index}
                        needs_prior_instruction = not (independent_index or needs_upper_zero_proof)
                        if index_copy and needs_prior_instruction:
                            indices.add(register_name(index_copy, index_copy.operands[0].reg))
                        intervening = flags[1:-1]
                        stable = not any(register_name(step, reg) in indices for step in intervening
                                         for reg in step.regs_access()[1])
                        if stable:
                            # A block-local proof also relies on the instructions before CMP.
                            required = [*before_compare, *flags] if needs_prior_instruction else flags[1:]
                            dispatch = [*required, *block, insn]
                            guarded = {entry.address for entry in dispatch}
                            allowed = {(a.address, b.address) for a, b in zip(dispatch, dispatch[1:])}
                            switches[insn.address] = (targets, guarded, claim, allowed)
                            if needs_upper_zero_proof:
                                upper_zero_checks.append(compare)
        if CS_GRP_JUMP in groups or CS_GRP_CALL in groups or CS_GRP_RET in groups:
            block_start = position + 1
            if insn.operands and insn.operands[-1].type == ARM64_OP_IMM:
                transfers.add((insn.address, insn.operands[-1].imm))
    if not switches:
        return {}
    transfers.update((site, target) for site, (targets, _, _, _) in switches.items() for target in targets)
    if any(any(target in guarded and (site, target) not in allowed for site, target in transfers)
           for _, guarded, _, allowed in switches.values()):
        return {}
    local_jumps = {site: targets for site, (targets, _, _, _) in switches.items()}
    outgoing = indirect - local_jumps.keys()
    if outgoing:
        # Prove every other computed jump has declared targets outside this
        # body. An explicitly empty slot contributes no transfer. Include the
        # candidate switch edges when checking that the jump uses its slot.
        start = instructions[0].address
        function = image.functions.get(start)
        if function is None:
            return {}
        end = start + function.size
        slots = linked_callback_slots(image, start, instructions, local_jumps)
        for site in outgoing:
            keys = slots.get(site)
            if not keys or not keys <= image.callback_targets.keys():
                return {}
            targets = {target for key in keys for target in image.callback_targets[key]}
            if any(target not in image.functions or start <= target < end for target in targets):
                return {}
    closed_jumps = local_jumps | {site: () for site in outgoing}
    # Include the candidate case edges when checking index and base clobbers.
    if any(not zero_upper_half_at(instructions, closed_jumps, compare) for compare in upper_zero_checks):
        return {}
    if any(claim and not preserved_table_base(instructions, closed_jumps, claim)
           for _, _, claim, _ in switches.values()):
        return {}
    return local_jumps


def formed_addresses(image, function):
    """Yield each address the code forms or accesses from a constant base (adr, adrp with add or an offset, or a
    literal load), with its site."""
    constants = {}
    for insn in image.instructions(function):
        operands = insn.operands
        page = value = None
        if insn.mnemonic == 'adrp':
            page = operands[1].imm
        elif insn.mnemonic == 'adr':
            value = operands[1].imm
        elif (insn.mnemonic == 'add' and len(operands) == 3 and operands[1].type == ARM64_OP_REG
              and operands[2].type == ARM64_OP_IMM and insn.reg_name(operands[1].reg) in constants):
            offset = immediate(operands[2])
            if offset is not None:
                value = constants[insn.reg_name(operands[1].reg)] + offset
        elif insn.mnemonic == 'ldr' and len(operands) == 2 and operands[1].type == ARM64_OP_IMM:
            value = image.pointer_at(operands[1].imm)
        for operand in operands:
            if operand.type == ARM64_OP_MEM and operand.mem.base and insn.reg_name(operand.mem.base) in constants:
                accessed = constants[insn.reg_name(operand.mem.base)] + operand.mem.disp
                yield accessed, image.site(function.address, insn.address)
                if insn.mnemonic == 'ldr' and len(operands) == 2 and not operand.mem.index:
                    value = image.pointer_at(accessed)
        if value is not None:
            yield value, image.site(function.address, insn.address)
        for reg in insn.regs_access()[1]:
            name = insn.reg_name(reg)
            constants.pop(name, None)
            if name.startswith('w'):
                constants.pop('x' + name[1:], None)
        known = page if page is not None else value
        if known is not None and operands[0].type == ARM64_OP_REG and insn.reg_name(operands[0].reg).startswith('x'):
            constants[insn.reg_name(operands[0].reg)] = known


def static_targets(image, instructions, local_jumps):
    """Resolve constant addresses loaded in the same basic block as an indirect transfer."""
    starts = {destination for insn in instructions if CS_GRP_JUMP in insn.groups and CS_GRP_CALL not in insn.groups
              for destination in successors(insn) if destination is not None}
    starts.update(target for targets in local_jumps.values() for target in targets)
    constants = {}
    targets = {}
    indirect_jumps = []
    end_block = False
    for insn in instructions:
        if end_block or insn.address in starts:
            constants.clear()
        groups, operands = insn.groups, insn.operands
        transfer = CS_GRP_CALL in groups or CS_GRP_JUMP in groups
        if transfer and operands[-1].type == ARM64_OP_REG:
            if insn.mnemonic in ('br', 'blr'):
                target = constants.get(insn.reg_name(operands[0].reg))
                if target in image.functions:
                    targets[insn.address] = target
            if CS_GRP_CALL not in groups and insn.address not in local_jumps:
                indirect_jumps.append(insn.address)
        value = None
        if insn.mnemonic in ('adr', 'adrp'):
            value = operands[1].imm
        elif (insn.mnemonic in ('add', 'sub') and len(operands) == 3 and operands[1].type == ARM64_OP_REG
              and operands[2].type == ARM64_OP_IMM and insn.reg_name(operands[1].reg) in constants):
            offset = immediate(operands[2])
            if offset is not None:
                value = constants[insn.reg_name(operands[1].reg)] + (offset if insn.mnemonic == 'add' else -offset)
        elif insn.mnemonic == 'mov' and operands[1].type == ARM64_OP_REG:
            value = constants.get(insn.reg_name(operands[1].reg))
        elif insn.mnemonic == 'ldr' and len(operands) == 2 and not insn.writeback:
            field = operands[1]
            if field.type == ARM64_OP_IMM:
                value = image.pointer_at(field.imm)
            elif field.type == ARM64_OP_MEM and not field.mem.index:
                base = constants.get(insn.reg_name(field.mem.base))
                if base is not None:
                    value = image.pointer_at(base + field.mem.disp)
        for reg in insn.regs_access()[1]:
            name = insn.reg_name(reg)
            constants.pop(name, None)
            if name.startswith('w'):
                constants.pop('x' + name[1:], None)
        if value is not None and operands[0].type == ARM64_OP_REG and insn.reg_name(operands[0].reg).startswith('x'):
            constants[insn.reg_name(operands[0].reg)] = value
        end_block = transfer or CS_GRP_RET in groups
    # A computed branch to an internal label could bypass the constant load.
    if any(site not in targets for site in indirect_jumps):
        return {}
    return targets


def linked_callback_slots(image, function, instructions, local_jumps):
    """Find declarations that reach an indirect transfer on every path."""
    markers = image.callback_markers.get(function, {})
    loads = image.callback_loads.get(function, {})
    if not markers and not loads:
        return {}
    by_pc = {insn.address: insn for insn in instructions}
    predecessors = defaultdict(set)
    reachable = set()
    pending = [function]
    while pending:
        pc = pending.pop()
        if pc in reachable:
            continue
        reachable.add(pc)
        for following in local_jumps.get(pc, successors(by_pc[pc])):
            if following in by_pc:
                predecessors[following].add(pc)
                pending.append(following)

    def declarations(pc, register):
        slots = set()
        seen = set()
        work = [(pc, register)]
        while work:
            point, number = claim = work.pop()
            if claim in seen:
                continue
            seen.add(claim)
            keys = markers.get(claim)
            if point == function and keys:
                slots.update(keys)
            elif point == function or not predecessors[point]:
                return None
            for before in predecessors[point]:
                insn = by_pc[before]
                load = loads.get((before, number))
                if load:
                    if (insn.mnemonic not in ('ldr', 'ldur') or len(insn.operands) != 2 or
                            insn.reg_name(insn.operands[0].reg) != 'x' + number or
                            insn.operands[1].type != ARM64_OP_MEM):
                        raise StackError(f'{image.site(function, before)}: invalid declared callback load')
                    slots.update(load)
                    continue
                # A zero-width assembler label can share an address with a
                # later block's entry. An explicit branch to that address can
                # bypass the label, so require a preceding declaration on it.
                fallthrough = insn.address + insn.size == point and before not in local_jumps
                if CS_GRP_JUMP in insn.groups and CS_GRP_CALL not in insn.groups:
                    operand = insn.operands[-1]
                    fallthrough &= operand.type == ARM64_OP_IMM and operand.imm != point
                if keys and fallthrough:
                    slots.update(keys)
                    continue
                if CS_GRP_CALL in insn.groups and number not in PRESERVED_REGISTERS:
                    return None
                if number not in {register_name(insn, reg) for reg in insn.regs_access()[1]}:
                    work.append((before, number))
                    continue
                # Follow general-register moves and conditional selections. All
                # possible inputs to a selection must have declarations.
                if insn.mnemonic == 'mov':
                    operands = insn.operands[1:2]
                elif insn.mnemonic == 'csel':
                    operands = insn.operands[1:3]
                else:
                    return None
                for operand in operands:
                    if operand.type != ARM64_OP_REG or not insn.reg_name(operand.reg).startswith('x'):
                        return None
                    work.append((before, register_name(insn, operand.reg)))
        return slots

    result = {}
    for insn in instructions:
        if (insn.address not in reachable or insn.address in local_jumps or
                insn.mnemonic not in ('br', 'blr') or insn.operands[0].type != ARM64_OP_REG):
            continue
        slots = declarations(insn.address, register_name(insn, insn.operands[0].reg))
        if slots:
            result[insn.address] = slots
    return result


def kcfi_guard(instructions, index):
    """Read the hash and entry offset from Clang's linked AArch64 check."""
    if index < 6:
        return None
    load, low, high, compare, branch, trap, call = instructions[index - 6:index + 1]
    if (call.mnemonic not in ('br', 'blr') or
            [insn.mnemonic for insn in (load, low, high, compare, branch, trap)] !=
            ['ldur', 'movk', 'movk', 'cmp', 'b.eq', 'brk'] or
            load.address + 24 != call.address):
        return None
    target = call.operands[0].reg
    loaded, word = load.operands
    lo_register, lo_value = low.operands
    hi_register, hi_value = high.operands
    trap_code = 0x8000 | (int(register_name(low, lo_register.reg)) << 5) | int(register_name(call, target))
    displacement = -word.mem.disp
    if (word.mem.base != target or displacement < 4 or displacement % 4 or
            lo_register.reg != hi_register.reg or lo_value.shift.value or hi_value.shift.value != 16 or
            [operand.reg for operand in compare.operands] != [loaded.reg, lo_register.reg] or
            branch.operands[0].imm != call.address or trap.operands[0].imm != trap_code):
        return None
    return lo_value.imm | hi_value.imm << 16, displacement


def callback_identities(image):
    labels = defaultdict(set)
    for address, function in image.functions.items():
        labels[function.label()].add(address)

    def identity(address):
        label = image.label(address)
        if labels[label] != {address}:
            raise StackError(f'{label}: ambiguous linked callback identity')
        return label

    bindings = {slot: {identity(address) for address in targets}
                for slot, targets in image.callback_targets.items()}
    sites = set()
    hashes = defaultdict(set)
    for function in image.callback_markers.keys() | image.callback_loads.keys():
        instructions = list(image.instructions(image.functions[function]))
        transfers = linked_callback_slots(image, function, instructions, local_switches(image, instructions))
        for index, insn in enumerate(instructions):
            slots = transfers.get(insn.address, ())
            sites.update((identity(function), slot) for slot in slots)
            for slot in slots:
                hashes[slot].add(kcfi_guard(instructions, index))
    return bindings, sites, hashes


def kcfi_target_type(image, target, displacement):
    function = image.functions[target]
    marks = image.mapping[function.section]
    prefix = target - displacement
    if marks.get(prefix) is not False or marks.get(prefix + 4) is not True:
        return None
    base, data = image.sections[function.section]
    start, end = prefix - base, target - base
    if start < 0 or data[start + 4:end] != b'\x1f\x20\x03\xd5' * (displacement // 4 - 1):
        raise StackError(f'{function.label()}: malformed KCFI entry prefix')
    return struct.unpack_from('<I', data, start)[0]


def external_callback_types(paths, selected):
    """Read Clang's type IDs for explicitly referenced prebuilt implementations."""
    result = {}
    for path in paths:
        with path.open('rb') as stream:
            elf = ELFFile(stream)
            if elf['e_type'] != 'ET_REL' or elf['e_machine'] != 'EM_AARCH64' or not elf.little_endian:
                raise StackError(f'{path}: expected a little-endian AArch64 object')
            symbols = elf.get_section_by_name('.symtab')
            if symbols is None:
                raise StackError(f'{path}: expected an unstripped object')
            for symbol in symbols.iter_symbols():
                name = symbol.name.removeprefix('__kcfi_typeid_')
                if name == symbol.name or name not in selected:
                    continue
                value = symbol['st_value']
                if (symbol['st_shndx'] != 'SHN_ABS' or symbol['st_info']['bind'] != 'STB_WEAK' or
                        symbol['st_info']['type'] != 'STT_NOTYPE' or not 0 <= value < 1 << 32):
                    raise StackError(f'{path}: invalid KCFI type declaration for {name}')
                if result.setdefault(name, value) != value:
                    raise StackError(f'{path}: conflicting KCFI type declarations for {name}')
    return result


def verify_callback_types(shipping, analysis, objects=()):
    """Check each linked slot's declared targets against its analysis-build calls."""
    bindings, sites, _ = callback_identities(shipping)
    other_bindings, other_sites, hashes = callback_identities(analysis)
    if not sites or sites != other_sites or bindings != other_bindings:
        raise StackError('shipping and KCFI images have different linked callback declarations')
    external = external_callback_types(objects, {analysis.functions[target].name for slot in hashes
                                                 for target in analysis.callback_targets.get(slot, ())})
    for slot, guards in hashes.items():
        if None in guards or len(guards) != 1:
            raise StackError(f'{slot}: the analysis build needs one KCFI type at every transfer')
        if slot not in analysis.callback_targets:
            raise StackError(f'{slot}: no linked callback binding')
        (expected, displacement), = guards
        for target in analysis.callback_targets[slot]:
            observed = kcfi_target_type(analysis, target, displacement)
            if observed is None and not analysis.functions[target].file:
                observed = external.get(analysis.functions[target].name)
            if observed is None:
                raise StackError(f'{slot}: {analysis.label(target)} has no KCFI entry type')
            if observed != expected:
                raise StackError(f'{slot}: {analysis.label(target)} type {observed:#010x}, expected {expected:#010x}')
    return len(hashes)


def analyze_function(image, address, specification, exception):
    """Read transfers and frame information for one function in the current graph."""
    function = image.functions[address]
    instructions = list(image.instructions(function))
    indirect = specification.copy()
    edges = []
    errors = []
    local_jumps = local_switches(image, instructions)
    callback_slots = linked_callback_slots(image, address, instructions, local_jumps)
    inferred = static_targets(image, instructions, local_jumps) if any(
        (CS_GRP_CALL in insn.groups or CS_GRP_JUMP in insn.groups) and insn.operands[-1].type == ARM64_OP_REG
        for insn in instructions) else {}
    for insn in instructions:
        groups = insn.groups
        if CS_GRP_CALL not in groups and CS_GRP_JUMP not in groups:
            continue
        operand = insn.operands[-1]
        if operand.type == ARM64_OP_IMM:
            targets = [operand.imm]
            if address <= operand.imm < address + function.size:
                # LLD lowers a branch-and-link to an undefined weak
                # symbol to the next instruction. It has no callee.
                fallthrough = (insn.mnemonic == 'bl' and operand.imm == insn.address + insn.size and
                               operand.imm not in image.functions)
                if CS_GRP_CALL not in groups or fallthrough:
                    continue
        elif insn.address in local_jumps:
            continue
        else:
            options = indirect.pop(insn.address - address, None)
            proved = inferred.get(insn.address)
            slots = callback_slots.get(insn.address)
            if slots:
                missing = slots - image.callback_targets.keys()
                if missing:
                    errors.append(f'{image.site(address, insn.address)}: no linked callback binding for '
                                  + ', '.join(sorted(missing)))
                    continue
                declared = sorted({target for slot in slots for target in image.callback_targets[slot]})
                if options is None:
                    options = declared
            if options is not None:
                try:
                    targets = [callee for target in options for callee in image.targets(target, optional=True)]
                except StackError as error:
                    errors.append(f'{image.site(address, insn.address)}: {error}')
                    continue
                if proved is not None and proved not in targets:
                    errors.append(f'{image.site(address, insn.address)}: specified targets omit linked target '
                                  f'{image.label(proved)}')
            elif proved is not None:
                targets = [proved]
            elif address in image.external_units:
                targets = image.external_units[address]['targets']
            else:
                errors.append(f'{image.site(address, insn.address)}: unresolved {insn.mnemonic} {insn.op_str}')
                continue
        unit = image.external_units.get(address)
        for target in targets:
            entered = image.external_units.get(target)
            if entered and entered is not unit and target not in entered['entries']:
                errors.append(f'{image.site(address, insn.address)}: enters {entered["label"]} at '
                              f'{image.label(target)}, which is not a declared entry')
                continue
            if target in image.functions:
                edges.append((target, insn.address))
            else:
                errors.append(f'{image.site(address, insn.address)}: no sized function at target {target:#x}')
    if indirect:
        offsets = ', '.join(f'{offset:#x}' for offset in sorted(indirect))
        errors.append(f'{function.label()}: no indirect transfer at {offsets}')
    derived = exception or address not in image.frames
    frame = image.frames.get(address)
    if derived:
        try:
            frame = disassembled_frame(image, address, instructions, local_jumps, exception=exception)
        except StackError as error:
            errors.append(f'{function.label()}: no stack size ({error})')
            frame = None
    return edges, errors, frame, derived


def graph(image, roots, specification, exception_frames):
    nodes = {}
    problems = {}
    frames = {}
    derived = {}
    pending = list(roots)
    while pending:
        address = pending.pop()
        if address in nodes:
            continue
        indirect = specification.get(address, {})
        exception = address in exception_frames
        key = exception, json.dumps(indirect, sort_keys=True) if indirect else ''
        cached = image.function_analysis.get(address)
        if cached is None or cached[0] != key:
            cached = key, analyze_function(image, address, indirect, exception)
            image.function_analysis[address] = cached
        edges, errors, frame, from_code = cached[1]
        nodes[address] = edges
        problems[address] = errors
        if frame is not None:
            frames[address] = frame
            if from_code:
                derived[address] = frame
        pending.extend(target for target, _ in edges)
    return nodes, frames, derived, problems


def postorder(nodes, roots):
    seen = set()
    order = []
    for root in roots:
        if root in seen:
            continue
        seen.add(root)
        active = [(root, iter(nodes[root]))]
        while active:
            caller, edges = active[-1]
            edge = next(edges, None)
            if edge is None:
                order.append(caller)
                active.pop()
            elif edge[0] not in seen:
                seen.add(edge[0])
                active.append((edge[0], iter(nodes[edge[0]])))
    return order


def components(nodes):
    """Partition the linked graph into strongly connected groups."""
    reverse = {address: [] for address in nodes}
    for caller, edges in nodes.items():
        for target, pc in edges:
            reverse[target].append((caller, pc))
    seen = set()
    for root in reversed(postorder(nodes, nodes)):
        if root in seen:
            continue
        group = {root}
        pending = [root]
        while pending:
            for predecessor, _ in reverse[pending.pop()]:
                if predecessor not in seen and predecessor not in group:
                    group.add(predecessor)
                    pending.append(predecessor)
        yield group
        seen.update(group)


def bounded_transfers(image, nodes, spec):
    limits = {}
    declared = set()
    for caller, edges in nodes.items():
        for target, pc in edges:
            pair = caller, target
            if pair not in image.call_bounds:
                continue
            if pair in declared:
                raise StackError(f'{image.site(caller, pc)}: call bound matches more than one transfer to {image.label(target)}')
            declared.add(pair)
            limits[caller, target, pc] = image.call_bounds[pair]
    for caller, sites in spec.get('bounded', {}).items():
        address = image.target(caller)
        for offset, site in sites.items():
            pc = address + int(offset, 0)
            target = image.target(site['target'])
            maximum = site['max_active']
            if type(maximum) is not int or maximum < 0 or (target, pc) not in nodes.get(address, ()):
                raise StackError(f'{image.site(address, pc)}: invalid bounded transfer to {image.label(target)}')
            key = (address, target, pc)
            if key in limits:
                raise StackError(f'{image.site(address, pc)}: transfer specified twice')
            limits[key] = maximum
    return limits


def longest_paths(nodes, frames, limits):
    """Solve cycles along acyclic edges for each proven remaining nesting depth."""
    best = {}
    for group in reversed(list(components(nodes))):
        cuts = sorted(key for key in limits if key[0] in group and key[1] in group)
        indexes = {key: i for i, key in enumerate(cuts)}
        regular = {a: [(b, pc) for b, pc in nodes[a] if b in group and (a, b, pc) not in indexes] for a in group}
        order = postorder(regular, sorted(group))
        values = {}
        full = tuple(limits[key] for key in cuts)
        for remaining in product(*(range(n + 1) for n in full)):
            for caller in order:
                most, path = 0, None
                for target, pc in nodes[caller]:
                    if target not in group:
                        size, suffix = best[target]
                    else:
                        cut = indexes.get((caller, target, pc))
                        budget = remaining
                        if cut is not None:
                            if remaining[cut] == 0:
                                continue
                            budget = remaining[:cut] + (remaining[cut] - 1,) + remaining[cut + 1:]
                        size, suffix = values[target, budget]
                    if size > most:
                        most, path = size, suffix
                values[caller, remaining] = frames[caller] + most, (caller, path)
        best.update((a, values[a, full]) for a in group)
    return best


def depths(image, spec):
    resolved = {}
    for function, entries in spec.get('indirect', {}).items():
        address = image.target(function)
        if address in resolved:
            raise StackError(f'{function}: indirect transfers specified twice')
        resolved[address] = {int(offset, 0): targets for offset, targets in entries.items()}
    if not spec['roots']:
        raise StackError('no stack entries specified')
    roots = {}
    report = {}
    for name, entry in spec['roots'].items():
        try:
            if isinstance(entry, int):
                if entry not in image.functions:
                    raise StackError(f'{entry:#x} is not a sized function entry')
                roots[name] = entry
            else:
                roots[name] = image.target(entry)
        except StackError as error:
            report[name] = {'status': 'incomplete', 'errors': [str(error)]}
    exception_frames = {image.target(name) for name in spec.get('exception_frames', ())}
    nodes, frames, derived, problems = graph(image, roots.values(), resolved, exception_frames)
    limits = bounded_transfers(image, nodes, spec)
    nodes = {a: [(b, pc) for b, pc in edges if limits.get((a, b, pc), 1) > 0] for a, edges in nodes.items()}
    unbounded = {a: [(b, pc) for b, pc in edges if (a, b, pc) not in limits] for a, edges in nodes.items()}
    recursive = {}
    for group in components(unbounded):
        cycle_sites = [(caller, pc, target) for caller in sorted(group)
                       for target, pc in unbounded[caller] if target in group]
        if cycle_sites:
            sites = '\n    '.join(f'{image.site(caller, pc)} -> {image.label(target)}'
                                  for caller, pc, target in cycle_sites)
            first = cycle_sites[0][0]
            # All reachable entries for this group can reach all of its edges.
            recursive[first] = f'recursion through {sites}'

    complete = set()
    for name, root in roots.items():
        order = postorder(nodes, (root,))
        errors = [error for address in order for error in problems[address]]
        errors.extend(recursive[address] for address in order if address in recursive)
        if errors:
            report[name] = {'status': 'incomplete', 'errors': errors}
        else:
            report[name] = {'status': 'proven'}
            complete.update(order)
        report[name]['disassembled_frames'] = {image.label(a): derived[a] for a in order if a in derived}
    best = longest_paths({a: nodes[a] for a in nodes if a in complete}, frames, limits)
    for name, root in roots.items():
        if report[name]['status'] != 'proven':
            continue
        size, path = best[root]
        calls = []
        while path is not None:
            address, path = path
            calls.append([image.label(address), frames[address]])
        report[name].update(bytes=size, path=calls)
    return report


IDLE = 'prvPassiveIdleTask'
FIXED_ENTRIES = {
    IDLE: 'os_passive_idle_stack_bytes',
    'prvIdleTask': 'os_primary_idle_stack_bytes',
    'main_entry@application.c': 'os_main_app_stack_bytes',
    'peer_entry@application.c': 'os_gpu_peer_stack_bytes',
}
TASK_RECORD = struct.Struct('<QII')


def stack_context_bytes(image):
    """Bound the hardware task-context writes performed on SP_EL0."""
    function = image.symbol('vPortSaveTaskContext')
    if not function.size:
        raise ValueError('vPortSaveTaskContext has no recorded extent')
    end = function.address + function.size
    bank = 1
    banks = []
    size = 0
    for instruction in image.instructions(function):
        if instruction.mnemonic == 'msr':
            select = re.fullmatch(r'spsel, #(0x[01]|[01])', instruction.op_str)
            if select:
                bank = int(select[1], 0)
                banks.append(bank)
        change = stack_change(instruction)
        if change is None or change > 0 or (change and bank):
            raise ValueError(f'unexpected task context stack adjustment at {instruction.address:#x}')
        size -= change
        if CS_GRP_CALL in instruction.groups:
            raise ValueError(f'task context calls a function at {instruction.address:#x}')
        if CS_GRP_JUMP in instruction.groups and any(
                target is None or target <= instruction.address or target >= end
                for target in successors(instruction)):
            raise ValueError(f'task context has an unresolved branch at {instruction.address:#x}')
    if banks != [0, 1] or not size:
        raise ValueError('unexpected SP banks or empty task context')
    return size


def image_symbol(symbols, name):
    found = symbols.get_symbol_by_name(name)
    if not found or len(found) != 1:
        raise ValueError(f'expected one symbol named {name}')
    return found[0]


def guarded_tasks(elf, image):
    section = elf.get_section_by_name('sunstone_os_task_stacks')
    if section is None:
        return []
    if section['sh_flags'] & 7 != 2:
        raise ValueError('task stack records must be read-only allocated data')
    return [(f'{image.label(entry) if entry in image.functions else hex(entry)} at record {index}', entry, declared, recorded,
             section['sh_offset'] + index * TASK_RECORD.size + 12)
            for index, (entry, declared, recorded) in enumerate(TASK_RECORD.iter_unpack(section.data()))]

def recorded_size(source, elf, name):
    symbol = image_symbol(elf.get_section_by_name('.symtab'), name)
    section = elf.get_section(symbol['st_shndx'])
    offset = symbol['st_value'] - section['sh_addr']
    if symbol['st_size'] != 4 or not 0 <= offset <= section['sh_size'] - 4 or section['sh_flags'] & 7 != 2:
        raise ValueError(f'{name}: size must be an allocated four-byte read-only object')
    offset += section['sh_offset']
    source.seek(offset)
    recorded, = struct.unpack('<I', source.read(4))
    return offset, recorded


def linked_size_values(stream):
    """Locate the words written by the native stack build step."""
    elf = ELFFile(stream)
    symbols = elf.get_section_by_name('.symtab')
    if not symbols.get_symbol_by_name(FIXED_ENTRIES[IDLE]):
        return {}
    values = {}
    for name in FIXED_ENTRIES.values():
        value = image_symbol(symbols, name)
        offset, size = recorded_size(stream, elf, name)
        values[(name, value['st_value'])] = (offset, size)
    section = elf.get_section_by_name('sunstone_os_task_stacks')
    if section is not None:
        if section['sh_flags'] & 7 != 2:
            raise ValueError('task stack records must be read-only allocated data')
        for i, (entry, declared, measured) in enumerate(TASK_RECORD.iter_unpack(section.data())):
            values[(section['sh_addr'], i, entry, declared)] = (section['sh_offset'] + i * TASK_RECORD.size + 12, measured)
    return values


def carry_linked_sizes(original, relinked):
    """Restore generated size words before checking byte identity of a relink."""
    with original.open('rb') as source, relinked.open('r+b') as destination:
        old, new = linked_size_values(source), linked_size_values(destination)
        if old.keys() != new.keys() or any(size for _, size in new.values()):
            raise ValueError('relinked task stack records differ from the linked declarations')
        for key, (_, size) in old.items():
            destination.seek(new[key][0])
            destination.write(struct.pack('<I', size))

def linked_command_argument(image, caller, site, target):
    """Read AAPCS64 w1 at a command transfer with a straight-line prefix."""
    argument = None
    for insn in image.instructions(image.functions[caller]):
        if insn.address == site:
            if (insn.mnemonic in ('b', 'bl') and insn.operands[0].type == ARM64_OP_IMM
                    and insn.operands[0].imm == target):
                return argument
            return None
        if any(group in insn.groups for group in (CS_GRP_CALL, CS_GRP_JUMP, CS_GRP_RET)):
            return None
        if not any(insn.reg_name(reg) in ('w1', 'x1') for reg in insn.regs_access()[1]):
            continue
        operands = insn.operands
        if (insn.mnemonic == 'mov' and len(operands) == 2
                and operands[0].type == ARM64_OP_REG and operands[1].type == ARM64_OP_IMM):
            argument = operands[1].imm
        else:
            argument = None
    return None


@lru_cache(maxsize=4)
def scheduler_debug_facts(path, unit):
    """Read the linked scheduler command enum and cleanup inline extents."""
    commands = set()
    cleanup = []
    inlined_command = False
    saw_command = False
    with path.open('rb') as stream:
        elf = ELFFile(stream)
        if not elf.has_dwarf_info():
            return None, False, ()
        dwarf = elf.get_dwarf_info()
        for cu in dwarf.iter_CUs():
            name = cu.get_top_DIE().attributes.get('DW_AT_name')
            if name is None or Path(name.value.decode()).name != unit:
                continue
            for die in cu.iter_DIEs():
                attributes = die.attributes
                if die.tag == 'DW_TAG_enumerator':
                    if attributes['DW_AT_name'].value == b'SS_K_DELETE':
                        commands.add(attributes['DW_AT_const_value'].value)
                elif die.tag == 'DW_TAG_subprogram':
                    name = attributes.get('DW_AT_name')
                    saw_command |= bool(name and name.value == b'ssKernelCommand'
                                        and 'DW_AT_low_pc' in attributes)
                elif die.tag == 'DW_TAG_inlined_subroutine':
                    origin = die.get_DIE_from_attribute('DW_AT_abstract_origin')
                    name = origin.attributes.get('DW_AT_name')
                    if name and name.value == b'ssKernelCommand':
                        inlined_command = True
                    if not name or name.value != b'ssKernelWaitCleanup':
                        continue
                    if ('DW_AT_low_pc' not in attributes or 'DW_AT_high_pc' not in attributes
                            or 'DW_AT_ranges' in attributes):
                        continue
                    start = attributes['DW_AT_low_pc'].value
                    high = attributes['DW_AT_high_pc']
                    end = start + high.value if describe_form_class(high.form) == 'constant' else high.value
                    if end > start:
                        cleanup.append((start, end))
    if len(commands) != 1:
        return None, False, ()
    return commands.pop(), saw_command and not inlined_command, tuple(cleanup)


def linked_application_slots(image, used):
    """Read the native ABI's existing constructor and peer declarations."""
    constructors = set()
    start_name, end_name = '__app_task_init_start', '__app_task_init_end'
    if 'app_task_init.call' in used and (start_name in image.names or end_name in image.names):
        start = image.symbol(start_name).address
        end = image.symbol(end_name).address
        if start > end or (start | end) % 8:
            raise ValueError('invalid linked task constructor range')
        if start != end:
            data = image.read_only_at(start, end - start)
            if data is None:
                raise ValueError('task constructors are not read-only')
            constructors.update(address for address, in struct.iter_unpack('<Q', data))

    peers = set()
    single = 'ss_gpu_share' in image.names
    counted = 'ss_gpu_shares' in image.names
    if 'app_gpu_peer.main' in used and single and not counted:
        peers.update(image.targets({'table': 'ss_gpu_share', 'field': 'main'}))
    elif 'app_gpu_peer.main' in used and counted and not single:
        table = image.immutable_table('ss_gpu_shares')
        if table.size != 16:
            raise ValueError('invalid GPU peer set extent')
        address, count = struct.unpack('<QI4x', image.read(table, 0, 16))
        if address and count:
            arrays = {symbol for symbols in image.names.values() for symbol in symbols
                      if symbol.address == address and symbol.kind == 'STT_OBJECT'
                      and symbol.section in image.read_only}
            if len(arrays) != 1:
                raise ValueError('expected one immutable linked GPU peer array')
            array, = arrays
            fields = image.field_offsets(array, 'main', True)
            if count > len(fields):
                raise ValueError('GPU peer declaration exceeds its linked array')
            for offset in fields[:count]:
                peers.update(image.targets({'table': array.label(), 'offset': offset}))
    if not (constructors | peers) <= image.functions.keys():
        raise ValueError('application callback is not a sized linked function')
    return {key: targets for key, targets in (('app_task_init.call', constructors), ('app_gpu_peer.main', peers))
            if key in used}


def linked_task_count(image):
    """Read the same task declarations that admit the per-image registry."""
    if 'os_stack_task_base' not in image.names:
        return None
    base = image.immutable_table('os_stack_task_base')
    if base.size != 4:
        raise ValueError('the linked scheduler task base must be one 32-bit count')
    count, = struct.unpack('<I', image.read(base, 0, 4))
    start = image.symbol('__start_sunstone_task_counts').address
    end = image.symbol('__stop_sunstone_task_counts').address
    if not start <= end or (start | end) % 4:
        raise ValueError('invalid linked scheduler task counts')
    if start != end:
        data = image.read_only_at(start, end - start)
        if data is None:
            raise ValueError('scheduler task counts are not read-only')
        count += sum(value for value, in struct.iter_unpack('<I', data))
    peer = image.names.get('ss_gpu_share')
    peers = image.names.get('ss_gpu_shares')
    if peer and peers:
        raise ValueError('both GPU peer declaration forms are linked')
    if peer:
        count += 1
    elif peers:
        table = image.immutable_table('ss_gpu_shares')
        if table.size != 16:
            raise ValueError('invalid GPU peer set extent')
        _, added = struct.unpack('<QI4x', image.read(table, 0, 16))
        count += added
    if not 0 < count < 1 << 32:
        raise ValueError('linked scheduler task count exceeds the task index')
    return count


def scheduler_linked_limits(image, graph, entry, task_count):
    """Translate scheduler state invariants to per-root call-site quotas."""
    commands = [(caller, site, target)
                for caller, edges in graph.items() for target, site in edges
                if image.functions[target].name == 'ssKernelCommand']
    command_symbols = [a for a, f in image.functions.items() if f.name == 'ssKernelCommand']
    no_delete = False
    cleanup_ranges = ()
    if len(command_symbols) == 1:
        command, = command_symbols
        unit = image.functions[command].file
        delete, out_of_line, cleanup_ranges = scheduler_debug_facts(image.path, unit)
        no_delete = out_of_line and all(
            (argument := linked_command_argument(image, caller, site, command)) is not None
            and argument != delete and command == target
            for caller, site, target in commands
        )
        no_delete &= command not in graph or (entry != command and bool(commands))
    names = {image.functions[caller].name for caller in graph}
    if names & {'vTaskDelete', 'ss_kernel_test_request'}:
        no_delete = False
    primary = image.functions[entry].name == 'prvIdleTask' and 'vApplicationIdleHook' not in names

    result = {}
    for caller, edges in graph.items():
        function = image.functions[caller]
        for target, site in edges:
            callee = image.functions[target]
            relation = function.name, callee.name
            maximum = None
            if relation == ('ssKernelTaskMask', 'platform_panic'):
                # The task mask is raised before the assertion. The prior API
                # mask makes a nested ssKernelTaskMask return before asserting.
                maximum = 1
            elif relation == ('failure_claim', 'a733_qualification_worker_done'):
                # The terminal is prescheduler-only and the failure claim is
                # published before the call, so a nested claim returns early.
                maximum = 0 if primary else 1
            elif no_delete and relation in {
                    ('ssKernelCommand', 'ssKernelWaitCleanup'),
                    ('ssKernelCommandsFinish', 'ssKernelWaitCleanup')}:
                # The sole command producer is absent from the root's graph
                # or every transfer passes a command other than SS_K_DELETE.
                maximum = 0
            elif no_delete and relation == ('ssKernelCommandsFinish', 'ssKernelCleanup'):
                if any(start <= site < end for start, end in cleanup_ranges):
                    # The task owns its deletion batch. ISR/self commands do
                    # not contribute. An ordinary lock exit cannot create it.
                    maximum = 0
            elif not no_delete and relation == ('ssKernelCleanup', '_reclaim_reent'):
                # A pending claim is cleared before its destructor runs. The
                # registry reserves its slot until that destructor returns.
                maximum = task_count
            if maximum is not None:
                result.setdefault(function.label(), {})[hex(site - caller)] = {
                    'target': callee.label(), 'max_active': maximum,
                }
    return result

def native_stack_proofs(image, roots):
    exception_frames = ['FreeRTOS_IRQ_Handler'] if image.names.get('FreeRTOS_IRQ_Handler') else []
    spec = {'roots': roots, 'exception_frames': exception_frames}
    active = [entry for entry in roots.values() if entry in image.functions]
    nodes, _, _, _ = graph(image, active, {}, {image.target(name) for name in exception_frames})
    count = linked_task_count(image)
    groups = {}
    for name, entry in roots.items():
        closure = {address: nodes[address] for address in postorder(nodes, (entry,))} if entry in nodes else {}
        limits = scheduler_linked_limits(image, closure, entry, count) if closure else {}
        key = json.dumps(limits, sort_keys=True)
        groups.setdefault(key, {})[name] = entry
    report = {}
    for limits, group in groups.items():
        report.update(depths(image, {**spec, 'roots': group, 'bounded': json.loads(limits)}))
    return report

def write_native_sizes(image, verify, task_report=None, require_complete=False):
    path = image.path
    address = image.target(IDLE)
    if address not in image.frames:
        raise ValueError(f'no compiler stack frame for {IDLE}')
    context = stack_context_bytes(image)

    with path.open('rb' if verify else 'r+b') as source:
        elf = ELFFile(source)
        tasks = guarded_tasks(elf, image)
        roots = {name: image.target(name) for name in FIXED_ENTRIES if name in image.names}
        roots.update({name: entry for name, entry, *_ in tasks})
        graph = native_stack_proofs(image, roots)
        results = graph[IDLE]
        if results['status'] != 'proven':
            raise ValueError('\n  '.join(['incomplete passive idle call path', *results['errors']]))
        if require_complete:
            incomplete = [f'{name}: {error}' for name, result in graph.items()
                          if result['status'] != 'proven' for error in result['errors']]
            if incomplete:
                raise ValueError('\n  '.join(['incomplete native task call paths', *incomplete]))
        symbols = elf.get_section_by_name('.symtab')
        values = {name: image_symbol(symbols, name)['st_value'] for name in
                  ('__tdata_start', '__tbss_end', '__tls_align', 'os_task_stack_alignment', 'os_task_stack_check_bytes')}
        alignment = values['os_task_stack_alignment']
        stack_check = values['os_task_stack_check_bytes']
        tls = values['__tbss_end'] - values['__tdata_start']
        tls_alignment = max(alignment, values['__tls_align'])
        if alignment != 16 or tls < 0 or tls_alignment & (tls_alignment - 1):
            raise ValueError('unexpected task alignment or linked TLS segment')
        # FreeRTOS rounds down the address of the last 8-byte word, so an
        # aligned stack end leaves one 16-byte alignment unit unused. TLS
        # takes an aligned TCB and the template, then can round down by up
        # to tls_alignment - alignment bytes after rounding the template.
        tls_reservation = (2 * tls_alignment - alignment +
                           (tls + alignment - 1) // alignment * alignment) if tls else 0
        reserved = context + alignment + tls_reservation + stack_check

        def stack_bytes(call_bytes):
            return (call_bytes + reserved + alignment - 1) // alignment * alignment

        size = stack_bytes(results['bytes'])

        writes = []
        for name, symbol in FIXED_ENTRIES.items():
            offset, recorded = recorded_size(source, elf, symbol)
            result = graph.get(name)
            measured = stack_bytes(result['bytes']) if result and result['status'] == 'proven' else 0
            if result:
                result['minimum_stack_bytes'] = measured
            writes.append((name, offset, recorded, measured))
        for name, entry, declared, recorded, offset in tasks:
            result = graph[name]
            if not declared or declared * 8 < reserved:
                raise ValueError(f'{name}: declared stack cannot hold the {reserved}-byte port reservation')
            words = stack_bytes(result['bytes']) // 8 if result['status'] == 'proven' else 0
            result['declared_bytes'] = declared * 8
            result['allocated_bytes'] = (words or declared) * 8
            writes.append((name, offset, recorded, words))
        for name, offset, recorded, expected in writes:
            if recorded != expected and (recorded or verify):
                raise ValueError(f'{name}: written stack size is {recorded}, expected {expected}')
        if not verify:
            for _, offset, recorded, expected in writes:
                if recorded != expected:
                    source.seek(offset)
                    source.write(struct.pack('<I', expected))
    if task_report is not None:
        task_report.write_text(json.dumps({'port_reservation_bytes': reserved, 'tasks': graph}, indent=2) + '\n')
    return {
        'stack_bytes': size,
        'call_bytes': results['bytes'],
        'call_path': results['path'],
        'context_bytes': context,
        'stack_alignment_bytes': alignment,
        'stack_check_bytes': stack_check,
        'tls_reservation_bytes': tls_reservation,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image', type=Path)
    parser.add_argument('--spec', type=Path)
    parser.add_argument('--output', type=Path)
    parser.add_argument('--diagnostics', type=Path, help='write per-task results including incomplete proofs')
    parser.add_argument('--native', action='store_true', help='derive and write the native image stack sizes')
    parser.add_argument('--report', type=Path, help='write the native passive idle proof')
    parser.add_argument('--task-report', type=Path, help='write native task paths and allocation sizes')
    parser.add_argument('--verify', action='store_true', help='check native size words without modifying the image')
    parser.add_argument('--require-complete', action='store_true', help='reject every incomplete native task proof')
    parser.add_argument('--kcfi-image', type=Path, help='type-check registrations using a matching Clang KCFI build')
    parser.add_argument('--kcfi-object', type=Path, action='append', default=[],
                        help='KCFI object declaring the C ABI of a linked assembly or prebuilt target')
    parser.add_argument('--kcfi-objects', type=Path,
                        help='read KCFI object paths from a newline-delimited build manifest')
    args = parser.parse_args()
    if not args.spec and not args.kcfi_image and not args.native:
        parser.error('--spec, --native or --kcfi-image is required')
    if args.spec and args.native:
        parser.error('--spec and --native are mutually exclusive')
    if args.spec and not args.output:
        parser.error('--spec requires --output')
    if args.require_complete and not args.native:
        parser.error('--require-complete requires --native')
    if (args.kcfi_object or args.kcfi_objects) and not args.kcfi_image:
        parser.error('KCFI objects require --kcfi-image')
    try:
        image = Image(args.image)
        if args.kcfi_image:
            objects = args.kcfi_object
            if args.kcfi_objects:
                objects = [*objects, *(Path(line) for line in args.kcfi_objects.read_text().splitlines() if line)]
            count = verify_callback_types(image, Image(args.kcfi_image), objects)
            print(f'PASS linked callback types: {count} slots')
        if args.native:
            result = write_native_sizes(image, args.verify, args.task_report, args.require_complete)
            if args.report:
                args.report.write_text(json.dumps(result, indent=2) + '\n')
            print(f'PASS passive idle stack: {result["stack_bytes"]} bytes')
            return
        if not args.spec:
            return
        report = depths(image, json.loads(args.spec.read_text()))
    except (ValueError, OSError, KeyError, TypeError) as error:
        parser.exit(1, f'{args.image}: {error}\n')
    if args.diagnostics:
        args.diagnostics.write_text(json.dumps(report, indent=2) + '\n')
    errors = dict.fromkeys(error for entry in report.values() for error in entry.get('errors', ()))
    if errors:
        parser.exit(1, f'{args.image}: ' + '\n  '.join(['incomplete stack graph', *errors]) + '\n')
    results = {name: {k: entry[k] for k in ('bytes', 'path')} for name, entry in report.items()}
    args.output.write_text(json.dumps(results, indent=2) + '\n')


if __name__ == '__main__':
    main()
