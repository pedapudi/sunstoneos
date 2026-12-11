#!/usr/bin/env python3
"""Resolve the native PMIC and power-domain service registrations."""

from collections import defaultdict
from pathlib import Path
import re
import runpy

from capstone import CS_GRP_CALL, CS_GRP_JUMP
from capstone.arm64 import ARM64_OP_IMM, ARM64_OP_MEM, ARM64_OP_REG
from elftools.elf.elffile import ELFFile


ROOT = Path(__file__).resolve().parents[1]
PMIC = 'drivers/power/a733_pmic.c'
BUS = 'drivers/power/a733_pmic_native.c'
DOMAINS = 'drivers/power/a733_power_domains.c'
DOMAIN_NATIVE = 'drivers/power/a733_power_domains_native.c'
RAIL = 'drivers/power/a733_rail_leases.c'
RAIL_CONSUMER = 'drivers/power/a733_pmic_consumer.c'
PMIC_HEADER = 'include/a733_pmic.h'
NATIVE_HEADER = 'include/a733_pmic_native.h'
ROW_HEADER = 'include/a733_power_domain_row.h'
SHARED = 'platform/a733/native_usb.c'
MAIN = 'apps/board/main.c'
ROW_SOURCES = {
    'apps/os/gpu.c': 'gpu.power.power.row',
    'apps/os/g2d.c': 'g2d.row',
    'apps/os/video_decode.c': 'vd.row',
    'apps/os/video_encode.c': 've.row',
    'drivers/npu/a733_npu_startup.c': 's->row',
}
CONSTRUCTORS = {
    'a733_rail_leases_init': ('native_usb_init@native_usb.c', SHARED, r'a733_rail_leases_init\(&n->rails,&rb,rail_holders,rail_holder_count\)'),
    'a733_pmic_native_init': ('a733_native_usb_bind', SHARED, r'a733_pmic_native_init\(&n->pmic_native,&n->locks,pmic\)'),
    'a733_pmic_init': ('a733_native_usb_bind', NATIVE_HEADER, r'a733_pmic_init\(p,c,&n->pmic_bus_ops,n,clocks,rails,pins\)'),
    'a733_pmic_bind_service': ('a733_power_domains_init', DOMAINS, r'a733_pmic_bind_service\(p,ops.notify,context,d\)'),
    'a733_power_domains_native_init': ('a733_smp_diagnostic_start', MAIN, r'a733_power_domains_native_init\(&providers.domains_native,board.handles\[0\]\)'),
    'a733_power_domains_init': ('a733_smp_diagnostic_start', MAIN, r'a733_power_domains_init\(&providers.domains,&providers.shared.pmic,&providers.domains_native.operations,'),
}
LOCATION = re.compile(r' \(([^:()]+):(\d+)\)')
CALL = re.compile(r'(.+)\+(0x[0-9a-f]+)(?: \(([^:()]+):(\d+)\))?: unresolved (br|blr) ')


def targets_from_constructors(image, root, files):
    expected = {image.target(name): rule for name, rule in CONSTRUCTORS.items() if name in image.names}
    if len(expected) != len(CONSTRUCTORS):
        return {}
    for _, file, pattern in expected.values():
        if len(re.findall(pattern, '\n'.join(files[file]))) != 1:
            raise ValueError(f'{file}: PMIC registration changed')

    seen = set()
    for function in image.functions.values():
        for insn in image.instructions(function):
            if CS_GRP_CALL not in insn.groups and CS_GRP_JUMP not in insn.groups:
                continue
            operand = insn.operands[-1]
            if operand.type != ARM64_OP_IMM or operand.imm not in expected:
                continue
            caller, file, _ = expected[operand.imm]
            location = LOCATION.fullmatch(image.location(insn.address))
            if (image.label(function.address) != caller or not location or
                    Path(location[1]).name != Path(file).name):
                raise ValueError(f'Unrecognized PMIC installer at {image.site(function.address, insn.address)}')
            seen.add(operand.imm)
    if seen != expected.keys():
        raise ValueError('The native PMIC initialization path is incomplete')

    provider_table = runpy.run_path(str(root / 'tools/os-stack-gpu-worker-spec.py'))['provider_table']
    bus = provider_table(root, '\n'.join(files[BUS]), r'\(struct a733_pmic_ops\)\{([^}]+)\}', 'a733_pmic_ops')
    domain = provider_table(root, '\n'.join(files[DOMAIN_NATIVE]), r'\.operations\s*=\s*\{([^}]+)\}',
                            'a733_power_domain_ops', 'a733_power_domains')
    rail = re.findall(r'\bstruct a733_rail_binding rb\s*=\s*\{\s*&n->clocks\s*,\s*&n->gpu\s*,\s*b->identity\s*,'
                      r'\s*(\w+)\s*,\s*&n->counter\s*\};', '\n'.join(files[SHARED]))
    if len(rail) != 1:
        raise ValueError('The native rail clock registration changed')
    callbacks = {
        'bus': {field: [image.label(image.target(f'{name}@{Path(BUS).name}'))] for field, name in bus.items()},
        'domain': {field: [image.label(image.target(f'{name}@{Path(DOMAIN_NATIVE).name}'))] for field, name in domain.items()},
        'rail': {'now': [image.label(image.target(rail[0]))]},
    }
    wakes = []
    # Row initialization clears wake. Each native consumer with a callback
    # installs it before the scheduler starts. Rows without a wake are skipped.
    for file, row in ROW_SOURCES.items():
        observed = re.findall(rf'{re.escape(row)}\.wake\s*=(?!=)\s*(\w+)\s*;', '\n'.join(files[file]))
        if len(observed) != 1:
            raise ValueError(f'{file}: unrecognized power-row wake storage')
        name = f'{observed[0]}@{Path(file).name}'
        if name in image.names:
            wakes.append(image.label(image.target(name)))
    callbacks['row'] = {'wake': sorted(set(wakes))}
    return callbacks


def source_fields(file, line):
    if file in (PMIC, PMIC_HEADER):
        fields = {('bus', field) for field in re.findall(r'->pmic_bus_ops\.(\w+)\s*\(', line)}
        return fields | ({('domain', 'notify')} if re.search(r'->kick\s*\(', line) else set())
    if file == DOMAINS:
        fields = {('domain', field) for field in re.findall(r'->ops\.(\w+)\s*\(', line)}
        if re.search(r'\br->wake\s*\(', line):
            fields.add(('row', 'wake'))
        return fields
    if file == ROW_HEADER and re.search(r'\br->notify\s*\(', line):
        return {('domain', 'notify')}
    if file in (RAIL, RAIL_CONSUMER) and re.search(r'->binding\.now\s*\(', line):
        return {('rail', 'now')}
    return set()


def writes_register(instruction, name):
    # A W write also replaces the corresponding X register.
    return any(instruction.reg_name(reg).lstrip('wx') == name.lstrip('wx') for reg in instruction.regs_access()[1])


def callback_load(image, function, offset):
    instructions = list(image.instructions(function))
    address = function.address + offset
    index = next(i for i, insn in enumerate(instructions) if insn.address == address)
    call = instructions[index]
    register = call.operands[0].reg
    name = call.reg_name(register)
    for insn in reversed(instructions[:index]):
        if CS_GRP_CALL in insn.groups or CS_GRP_JUMP in insn.groups:
            # An optional callback's null check only skips past this call.
            if insn.mnemonic != 'cbz' or insn.operands[0].reg != register or insn.operands[1].imm <= address:
                return None
        if not writes_register(insn, name):
            continue
        if (insn.mnemonic != 'ldr' or insn.operands[0].reg != register or insn.operands[1].type != ARM64_OP_MEM or
                insn.writeback or insn.operands[1].mem.index):
            return None
        # No direct transfer may reach a later instruction and bypass the load.
        if any(CS_GRP_JUMP in other.groups and other.operands[-1].type == ARM64_OP_IMM and
               insn.address < other.operands[-1].imm <= address for other in instructions):
            return None
        return insn
    return None


def member_offsets(image, file, structures):
    found = defaultdict(set)
    with image.path.open('rb') as stream:
        dwarf = ELFFile(stream).get_dwarf_info()
        for unit in dwarf.iter_CUs():
            die = unit.get_top_DIE()
            if not die.attributes['DW_AT_name'].value.decode().endswith('/' + file):
                continue
            for die in unit.iter_DIEs():
                name = die.attributes.get('DW_AT_name')
                if die.tag != 'DW_TAG_structure_type' or not name or name.value.decode() not in structures:
                    continue
                for member in die.iter_children():
                    if member.tag == 'DW_TAG_member' and 'DW_AT_data_member_location' in member.attributes:
                        found[(name.value.decode(), member.attributes['DW_AT_name'].value.decode())].add(
                            member.attributes['DW_AT_data_member_location'].value)
    if not found or any(len(offsets) != 1 for offsets in found.values()):
        raise ValueError('The linked PMIC member offsets are missing or ambiguous')
    return {field: next(iter(offsets)) for field, offsets in found.items()}


def merged_bus_fields(image, function, load, offsets, fields):
    # Clang drops the line on two copies of fault(): its provider pointer
    # remains the saved argument, so use the linked layout to identify the field.
    base = load.operands[1].mem.base
    base_name = load.reg_name(base)
    copies = []
    for insn in image.instructions(function):
        if insn.address >= load.address:
            break
        if writes_register(insn, base_name):
            copies.append(insn)
    if (len(copies) != 1 or not re.fullmatch(r'x(?:19|2[0-8])', base_name) or
            copies[0].mnemonic != 'mov' or copies[0].op_str != f'{base_name}, x0'):
        return set()
    bus = offsets[('a733_pmic', 'pmic_bus_ops')]
    return {('bus', field) for field in fields if bus + offsets[('a733_pmic_ops', field)] == load.operands[1].mem.disp}


def merged_domain_fields(image, function, offset, lines, layout, successors):
    """Read each reaching load when Clang shares one row wake call between cases."""
    instructions = {insn.address: insn for insn in image.instructions(function)}
    if any(insn.mnemonic == 'br' for insn in instructions.values()):
        return set()
    address = function.address + offset
    call = instructions[address]
    register = call.operands[0].reg
    name = call.reg_name(register)
    predecessors = defaultdict(list)
    for insn in instructions.values():
        for target in successors(insn):
            if target in instructions:
                predecessors[target].append(insn)
    pending = list(predecessors[address])
    visited, loads = set(), []
    while pending:
        insn = pending.pop()
        if insn.address in visited:
            continue
        visited.add(insn.address)
        if CS_GRP_CALL in insn.groups:
            return set()
        if writes_register(insn, name):
            if (insn.mnemonic != 'ldr' or insn.operands[0].reg != register or insn.operands[1].type != ARM64_OP_MEM or
                    insn.operands[1].mem.index or insn.writeback):
                return set()
            loads.append(insn)
        else:
            if insn.address == function.address or not predecessors[insn.address]:
                return set()
            pending.extend(predecessors[insn.address])
    if not loads:
        return set()
    signatures = {(insn.operands[1].mem.base, insn.operands[1].mem.disp) for insn in loads}
    if len(signatures) != 1:
        return set()
    _, displacement = next(iter(signatures))
    annotations = set()
    for insn in loads:
        location = LOCATION.fullmatch(image.location(insn.address))
        if location and Path(location[1]).name == Path(DOMAINS).name and 0 < int(location[2]) <= len(lines):
            annotations.update(source_fields(DOMAINS, lines[int(location[2]) - 1]))
    if annotations == {('row', 'wake')} and displacement == layout[('a733_power_domain_row', 'wake')]:
        return annotations
    if function.name == 'level_before':
        read = layout[('a733_power_domains', 'ops')] + layout[('a733_power_domain_ops', 'read')]
        expected = 'return f->gates_after_on ? bits(d,R_CCU+0x1ac,1,1) : level(d,f);'
        if displacement == read and any(expected in line for line in lines):
            return {('domain', 'read')}
    return set()


def complete_pmic_spec(image, spec, depths, *, root=ROOT):
    """Close the PMIC's function callbacks while leaving local switches to the analyzer."""
    paths = set(ROW_SOURCES) | {PMIC, BUS, DOMAINS, DOMAIN_NATIVE, PMIC_HEADER, NATIVE_HEADER, ROW_HEADER,
                               MAIN, SHARED, RAIL, RAIL_CONSUMER}
    files = {path: (root / path).read_text().splitlines() for path in paths}
    names = {Path(path).name: path for path in paths}
    callbacks = None
    bus_layout = domain_layout = successors = None
    indirect = spec.setdefault('indirect', {})
    while True:
        report = depths(image, spec)
        changed = False
        for error in dict.fromkeys(error for row in report.values() for error in row.get('errors', ())):
            call = CALL.match(error)
            if not call:
                continue
            caller, offset, filename, lineno, opcode = call.groups()
            file = names.get(Path(filename).name) if filename else None
            fields = source_fields(file, files[file][int(lineno) - 1]) if file and 0 < int(lineno) <= len(files[file]) else set()
            if not fields and file == DOMAINS and opcode == 'blr':
                function = image.functions[image.target(caller)]
                if domain_layout is None:
                    domain_layout = member_offsets(image, DOMAINS, ('a733_power_domains', 'a733_power_domain_ops',
                                                                    'a733_power_domain_row'))
                    successors = runpy.run_path(str(root / 'tools/task-stack-depth.py'))['successors']
                fields = merged_domain_fields(image, function, int(offset, 0), files[DOMAINS], domain_layout, successors)
            elif not fields and not file and caller == 'transfer@a733_pmic.c' and opcode == 'blr':
                function = image.functions[image.target(caller)]
                load = callback_load(image, function, int(offset, 0))
                if load is None:
                    continue
                if bus_layout is None:
                    bus_layout = member_offsets(image, PMIC, ('a733_pmic', 'a733_pmic_ops'))
                fields = merged_bus_fields(image, function, load, bus_layout, ('current', 'retain'))
            if not fields or offset in indirect.get(caller, {}):
                continue
            if callbacks is None:
                callbacks = targets_from_constructors(image, root, files)
            targets = sorted({target for kind, field in fields for target in callbacks.get(kind, {}).get(field, ())})
            if targets and all(callbacks.get(kind, {}).get(field) for kind, field in fields):
                indirect.setdefault(caller, {})[offset] = targets
                changed = True
        if not changed:
            return spec, report
