#!/usr/bin/env python3
"""Compute native task stack sizes from the linked image."""

import argparse
import json
from pathlib import Path
import re
import runpy
import struct

from capstone import CS_GRP_CALL, CS_GRP_JUMP
from elftools.elf.elffile import ELFFile

TOOLS = Path(__file__).resolve().parent
ANALYZER = runpy.run_path(str(TOOLS / 'task-stack-depth.py'))
SCHEDULER = runpy.run_path(str(TOOLS / 'os-stack-scheduler-spec.py'))
SSH = runpy.run_path(str(TOOLS / 'os-stack-ssh-spec.py'))
IRQ = runpy.run_path(str(TOOLS / 'os-stack-irq-spec.py'))
GPU = runpy.run_path(str(TOOLS / 'os-stack-gpu-spec.py'))
GPU_WORKER = runpy.run_path(str(TOOLS / 'os-stack-gpu-worker-spec.py'))
SERVICES = runpy.run_path(str(TOOLS / 'os-stack-service-spec.py'))
UMEM = runpy.run_path(str(TOOLS / 'os-stack-umem-spec.py'))
NPU = runpy.run_path(str(TOOLS / 'os-stack-npu-spec.py'))
DMA = runpy.run_path(str(TOOLS / 'os-stack-dma-spec.py'))
IOMMU = runpy.run_path(str(TOOLS / 'os-stack-iommu-spec.py'))
PMIC = runpy.run_path(str(TOOLS / 'os-stack-pmic-spec.py'))
TYPEC = runpy.run_path(str(TOOLS / 'os-stack-typec-spec.py'))
THERMAL = runpy.run_path(str(TOOLS / 'os-stack-thermal-spec.py'))
USB0 = runpy.run_path(str(TOOLS / 'os-stack-usb0-spec.py'))
SD = runpy.run_path(str(TOOLS / 'os-stack-sd-spec.py'))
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
    return [(f'{image.label(entry) if entry in image.functions else hex(entry)} at record {index}', entry, declared, recorded,
             section['sh_offset'] + index * TASK_RECORD.size + 12)
            for index, (entry, declared, recorded) in enumerate(TASK_RECORD.iter_unpack(section.data()))]


def linked_graph(image, spec):
    indirect = {image.target(caller): {int(offset, 0): entries for offset, entries in sites.items()}
                for caller, sites in spec.get('indirect', {}).items()}
    roots = [entry for entry in spec['roots'].values() if entry in image.functions]
    exception_frames = {image.target(name) for name in spec.get('exception_frames', ())}
    return ANALYZER['graph'](image, roots, indirect, exception_frames)[0]


def stack_proofs(image, roots, source_cache):
    depths = ANALYZER['depths']
    ssh_entry = next((name for name, entry in roots.items() if entry in image.functions and
                      image.label(entry) == 'task@ssh.c'), None)
    spec = {'roots': roots}
    if ssh_entry:
        spec = SSH['add_providers'](image, spec)
    # A provider can expose a call belonging to the other resolver.
    previous = -1
    while previous != sum(len(sites) for sites in spec.get('indirect', {}).values()):
        previous = sum(len(sites) for sites in spec.get('indirect', {}).values())
        spec, _ = SCHEDULER['complete_scheduler_spec'](image, spec, depths, source_cache=source_cache)
        spec, _ = IRQ['complete_irq_spec'](image, spec, depths)
        spec, _ = GPU['complete_gpu_spec'](image, spec, depths)
        spec, _ = SERVICES['complete_service_spec'](image, spec, depths)
        spec, _ = UMEM['complete_umem_spec'](image, spec, depths)
        spec, _ = NPU['complete_npu_spec'](image, spec, depths)
        spec, _ = GPU_WORKER['complete_gpu_worker_spec'](image, spec, depths)
        spec, _ = DMA['complete_dma_spec'](image, spec, depths)
        spec, _ = IOMMU['complete_iommu_spec'](image, spec, depths)
        spec, _ = PMIC['complete_pmic_spec'](image, spec, depths)
        spec, _ = TYPEC['complete_typec_spec'](image, spec, depths)
        spec, _ = THERMAL['complete_thermal_spec'](image, spec, depths)
        spec, _ = USB0['complete_usb0_spec'](image, spec, depths, source_cache=source_cache)
        spec, _ = SD['complete_sd_spec'](image, spec, depths)
    graph = linked_graph(image, spec)
    shared = {}
    report = {}
    for name, entry in roots.items():
        if entry not in graph:
            shared[name] = entry
            continue
        closure = {caller: graph[caller] for caller in ANALYZER['postorder'](graph, (entry,))}
        primary = name == 'prvIdleTask'
        overrides = (SSH['ssh_bounds'](image, closure) if name == ssh_entry else
                     SERVICES['service_bounds'](image, closure))
        if not (primary or overrides):
            shared[name] = entry
            continue
        limits = SCHEDULER['scheduler_bounds'](image, closure, primary_idle=primary)
        for caller, sites in overrides.items():
            limits.setdefault(caller, {}).update(sites)
        report.update(depths(image, {**spec, 'roots': {name: entry}, 'bounded': limits}))
    if shared:
        group = {**spec, 'roots': shared}
        group['bounded'] = SCHEDULER['scheduler_bounds'](image, linked_graph(image, group))
        report.update(depths(image, group))
    return report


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


def run(path, verify, task_report=None, *, source_cache=SCHEDULER['SOURCE_CACHE']):
    image = ANALYZER['Image'](path)
    address = image.target(IDLE)
    if address not in image.frames:
        raise ValueError(f'no compiler stack frame for {IDLE}')
    context = stack_context_bytes(image)

    with path.open('rb' if verify else 'r+b') as source:
        elf = ELFFile(source)
        tasks = guarded_tasks(elf, image)
        roots = {name: image.target(name) for name in FIXED_ENTRIES if name in image.names}
        roots.update({name: entry for name, entry, *_ in tasks})
        graph = stack_proofs(image, roots, source_cache)
        results = graph[IDLE]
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
    parser.add_argument('--report', type=Path)
    parser.add_argument('--task-report', type=Path)
    parser.add_argument('--source-cache', type=Path, default=SCHEDULER['SOURCE_CACHE'])
    parser.add_argument('--verify', action='store_true')
    args = parser.parse_args()
    try:
        report = run(args.image, args.verify, args.task_report, source_cache=args.source_cache)
        if args.report:
            args.report.write_text(json.dumps(report, indent=2) + '\n')
    except (ValueError, OSError, struct.error) as error:
        parser.exit(1, f'{args.image}: {error}\n')
    print(f'PASS passive idle stack: {report["stack_bytes"]} bytes')


if __name__ == '__main__':
    main()
