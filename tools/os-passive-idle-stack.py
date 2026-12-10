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


def guarded_tasks(elf, image):
    section = elf.get_section_by_name('sunstone_os_task_stacks')
    if section is None:
        return []
    if section['sh_flags'] & 7 != 2:
        raise ValueError('task stack records must be read-only allocated data')
    return [(f'{image.label(entry)} at record {index}', entry, declared, recorded,
             section['sh_offset'] + index * TASK_RECORD.size + 12)
            for index, (entry, declared, recorded) in enumerate(TASK_RECORD.iter_unpack(section.data()))]


def run(path, verify, task_report=None):
    image = ANALYZER['Image'](path)
    address = image.target(IDLE)
    if address not in image.frames:
        raise ValueError(f'no compiler stack frame for {IDLE}')
    context = stack_context_bytes(image)

    with path.open('rb' if verify else 'r+b') as source:
        elf = ELFFile(source)
        tasks = guarded_tasks(elf, image)
        roots = {IDLE: IDLE, **{name: entry for name, entry, *_ in tasks}}
        graph = ANALYZER['depths'](image, {'roots': roots})
        results = graph.pop(IDLE)
        if results['status'] != 'proven':
            raise ValueError('\n  '.join(['incomplete passive idle call path', *results['errors']]))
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

        symbol = image_symbol(symbols, 'os_passive_idle_stack_bytes')
        section = elf.get_section(symbol['st_shndx'])
        offset = symbol['st_value'] - section['sh_addr']
        if symbol['st_size'] != 4 or not 0 <= offset <= section['sh_size'] - 4 or section['sh_flags'] & 7 != 2:
            raise ValueError('passive idle size must be an allocated four-byte read-only object')
        offset += section['sh_offset']
        source.seek(offset)
        recorded, = struct.unpack('<I', source.read(4))
        writes = [(IDLE, offset, recorded, size)]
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
    parser.add_argument('--report', type=Path)
    parser.add_argument('--task-report', type=Path)
    parser.add_argument('--verify', action='store_true')
    args = parser.parse_args()
    try:
        report = run(args.image, args.verify, args.task_report)
        if args.report:
            args.report.write_text(json.dumps(report, indent=2) + '\n')
    except (ValueError, OSError, struct.error) as error:
        parser.exit(1, f'{args.image}: {error}\n')
    print(f'PASS passive idle stack: {report["stack_bytes"]} bytes')


if __name__ == '__main__':
    main()
