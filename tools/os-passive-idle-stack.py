#!/usr/bin/env python3
"""Compute the native passive idle stack size from the linked image."""

import argparse
import json
from pathlib import Path
import re
import runpy
import struct

from capstone import CS_GRP_CALL, CS_GRP_JUMP
from elftools.elf.elffile import ELFFile

ANALYZER = runpy.run_path(str(Path(__file__).with_name('task-stack-depth.py')))
IDLE = 'prvPassiveIdleTask'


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
        change = ANALYZER['stack_change'](instruction)
        if change is None or change > 0 or (change and bank):
            raise ValueError(f'unexpected task context stack adjustment at {instruction.address:#x}')
        size -= change
        if CS_GRP_CALL in instruction.groups:
            raise ValueError(f'task context calls a function at {instruction.address:#x}')
        if CS_GRP_JUMP in instruction.groups and any(
                target is None or target <= instruction.address or target >= end
                for target in ANALYZER['successors'](instruction)):
            raise ValueError(f'task context has an unresolved branch at {instruction.address:#x}')
    if banks != [0, 1] or not size:
        raise ValueError('unexpected SP banks or empty task context')
    return size


def image_symbol(symbols, name):
    found = symbols.get_symbol_by_name(name)
    if not found or len(found) != 1:
        raise ValueError(f'expected one symbol named {name}')
    return found[0]


def run(path, verify):
    image = ANALYZER['Image'](path)
    address = image.target(IDLE)
    if address not in image.frames:
        raise ValueError(f'no compiler stack frame for {IDLE}')
    results = ANALYZER['depths'](image, {'roots': {IDLE: IDLE}})[IDLE]
    if results['status'] != 'proven':
        raise ValueError('\n  '.join(['incomplete passive idle call path', *results['errors']]))
    context = stack_context_bytes(image)

    with path.open('rb' if verify else 'r+b') as source:
        elf = ELFFile(source)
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
        total = results['bytes'] + context + alignment + tls_reservation + stack_check
        size = (total + alignment - 1) // alignment * alignment

        symbol = image_symbol(symbols, 'os_passive_idle_stack_bytes')
        section = elf.get_section(symbol['st_shndx'])
        offset = symbol['st_value'] - section['sh_addr']
        if symbol['st_size'] != 4 or not 0 <= offset <= section['sh_size'] - 4 or section['sh_flags'] & 7 != 2:
            raise ValueError('passive idle size must be an allocated four-byte read-only object')
        source.seek(section['sh_offset'] + offset)
        recorded, = struct.unpack('<I', source.read(4))
        if verify:
            if recorded != size:
                raise ValueError(f'passive idle size is {recorded}, expected {size}')
        else:
            if recorded not in (0, size):
                raise ValueError(f'passive idle size was already written as {recorded}')
            source.seek(section['sh_offset'] + offset)
            source.write(struct.pack('<I', size))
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
    parser.add_argument('--report', type=Path)
    parser.add_argument('--verify', action='store_true')
    args = parser.parse_args()
    try:
        report = run(args.image, args.verify)
        if args.report:
            args.report.write_text(json.dumps(report, indent=2) + '\n')
    except (ValueError, OSError, struct.error) as error:
        parser.exit(1, f'{args.image}: {error}\n')
    print(f'PASS passive idle stack: {report["stack_bytes"]} bytes')


if __name__ == '__main__':
    main()
