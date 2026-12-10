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

A pointer field with "nullable": true can be zero at an indirect call. The
specification must enumerate every installed target at each site. A missing
stack record, unresolved transfer or recursion prevents writing any sizes.
"""

import argparse
from bisect import bisect_right
from collections import defaultdict
from dataclasses import dataclass
import json
from pathlib import Path
import struct

from capstone import Cs, CS_ARCH_ARM64, CS_MODE_ARM, CS_GRP_CALL, CS_GRP_JUMP
from capstone.arm64 import ARM64_OP_IMM
from elftools.elf.elffile import ELFFile


class StackError(ValueError):
    pass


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
        self.names = defaultdict(set)
        self.functions = {}
        self.sections = {}
        self.read_only = set()
        self.mapping = defaultdict(dict)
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
                entry = Symbol(symbol.name, file if symbol['st_info']['bind'] == 'STB_LOCAL' else '',
                               address, symbol['st_size'], section, kind)
                self.names[entry.name].add(entry)
                if entry.file:
                    self.names[entry.label()].add(entry)
                if kind == 'STT_FUNC' and entry.size and section in executable:
                    existing = self.functions.get(address)
                    if existing is None or existing.size < entry.size:
                        self.functions[address] = entry
        self.disassembler = Cs(CS_ARCH_ARM64, CS_MODE_ARM)
        self.disassembler.detail = True
        self.marks = {section: sorted(marks) for section, marks in self.mapping.items()}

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

    def target(self, spec, optional=False):
        if isinstance(spec, str):
            address = self.symbol(spec).address
        else:
            table = self.symbol(spec['table'])
            offset = spec['offset']
            if table.kind != 'STT_OBJECT' or table.section not in self.read_only:
                raise StackError(f'{table.label()}: expected a read-only object')
            if (table.address + offset) % 8:
                raise StackError(f'{table.label()}+{offset:#x}: unaligned pointer field')
            address, = struct.unpack('<Q', self.read(table, offset, 8))
            if not address and optional and spec.get('nullable') is True:
                return None
        if address not in self.functions:
            raise StackError(f'{spec}: {address:#x} is not a sized function entry')
        return address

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


def depths(image, spec):
    resolved = {}
    errors = []
    for function, entries in spec.get('indirect', {}).items():
        address = image.target(function)
        if address in resolved:
            raise StackError(f'{function}: indirect transfers specified twice')
        resolved[address] = {int(offset, 0): targets for offset, targets in entries.items()}

    def edges(address):
        function = image.functions[address]
        indirect = resolved.get(address, {}).copy()
        for instruction in image.instructions(function):
            groups = instruction.groups
            if CS_GRP_CALL not in groups and CS_GRP_JUMP not in groups:
                continue
            offset = instruction.address - address
            operand = instruction.operands[-1]
            if operand.type != ARM64_OP_IMM:
                options = indirect.pop(offset, None)
                if not options:
                    errors.append(f'{function.label()}+{offset:#x}: unresolved {instruction.mnemonic} '
                                  f'{instruction.op_str}')
                else:
                    for target in options:
                        callee = image.target(target, optional=True)
                        if callee is not None:
                            yield callee
                continue
            target = operand.imm
            if CS_GRP_CALL not in groups and function.address <= target < function.address + function.size:
                continue
            if target not in image.functions:
                errors.append(f'{function.label()}+{offset:#x}: no sized function at target {target:#x}')
            else:
                yield target
        if indirect:
            offsets = ', '.join(f'{offset:#x}' for offset in sorted(indirect))
            errors.append(f'{function.label()}: no indirect transfer at {offsets}')

    memo = {}
    active = {}

    def peak(address):
        if address in memo:
            return memo[address]
        if address in active:
            cycle = list(active)[active[address]:] + [address]
            errors.append('recursion through ' + ' -> '.join(map(image.label, cycle)))
            return 0, []
        active[address] = len(active)
        frame = image.frames.get(address)
        if frame is None:
            errors.append(f'{image.label(address)}: no stack size')
            frame = 0
        size, path = max((peak(callee) for callee in sorted(set(edges(address)))), default=(0, []))
        del active[address]
        memo[address] = frame + size, [(image.label(address), frame), *path]
        return memo[address]

    roots = spec['roots']
    if not roots:
        raise StackError('no stack entries specified')
    results = {name: dict(zip(('bytes', 'path'), peak(image.target(entry)))) for name, entry in roots.items()}
    if errors:
        raise StackError('\n  '.join(['incomplete stack graph', *errors]))
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image', type=Path)
    parser.add_argument('--spec', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    try:
        results = depths(Image(args.image), json.loads(args.spec.read_text()))
    except (ValueError, OSError, KeyError, TypeError) as error:
        parser.exit(1, f'{args.image}: {error}\n')
    args.output.write_text(json.dumps(results, indent=2) + '\n')


if __name__ == '__main__':
    main()
