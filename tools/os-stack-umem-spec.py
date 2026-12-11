#!/usr/bin/env python3
"""Resolve callbacks from the native OS memory ledger and mapping tables."""

import re
from pathlib import Path

from capstone import CS_GRP_CALL, CS_GRP_JUMP
from capstone.arm64 import ARM64_OP_IMM


ROOT = Path(__file__).resolve().parents[1]
CALL = re.compile(r'(.+)\+(0x[0-9a-f]+) \(([^:()]+):(\d+)\): unresolved (?:br|blr) ')
LARGE = 'apps/os/large.c'
LEDGER = 'kernel/umem/umem.c'
POLICY = 'kernel/umem/umem_policy.c'
ACCESS = 'kernel/appmem/app_region.c'
FIRMWARE_HEAP = 'drivers/gpu/pvr_fw_heap.c'
SPACES = (LARGE, 'platform/a733/gpu_space.c', FIRMWARE_HEAP)
REGISTER = {
    'umem_init': {LARGE: r'\bumem_init\(&ledger,\s*&umem_boot_hooks,'},
    'umem_policy_init': {LARGE: r'\bumem_policy_init\(&policy_map,\s*&umem_cpu_el1,'},
    'app_space_set_access': {LARGE: r'\bapp_space_set_access\(s,\s*&arena,\s*&umem_cpu_el1,'},
    'umem_map': dict.fromkeys(SPACES, r'\bumem_map\([^,]+,[^,]+,\s*&(\w+)\s*,'),
    'umem_unmap': dict.fromkeys(SPACES, r'\bumem_unmap\([^,]+,[^,]+,\s*&(\w+)\s*,'),
}


def source_at(filename, number, files):
    file = next((path for path in files if filename == path or filename.endswith('/' + path)), None)
    return (file, files[file][number - 1]) if file and 0 < number <= len(files[file]) else (None, '')


def registrations(image, sources):
    constructors = {image.target(name): name for name in REGISTER if name in image.names}
    result = {name: set() for name in constructors.values()}
    for function in image.functions.values():
        for instruction in image.instructions(function):
            if CS_GRP_CALL not in instruction.groups and CS_GRP_JUMP not in instruction.groups:
                continue
            operand = instruction.operands[-1]
            name = constructors.get(operand.imm) if operand.type == ARM64_OP_IMM else None
            if not name:
                continue
            location = re.fullmatch(r' \((.+):(\d+)\)', image.location(instruction.address))
            file, line = source_at(location[1], int(location[2]), sources) if location else (None, '')
            pattern = REGISTER[name].get(file)
            match = re.search(pattern, line) if pattern else None
            if not match:
                raise ValueError(f'Unknown {name} provider at {image.site(function.address, instruction.address)}')
            result[name].add((file, match[1] if match.lastindex else ''))
    if any(not entries for entries in result.values()):
        raise ValueError('A linked memory ledger constructor has no verified provider')
    return result


def space_tables(image, sources, spaces, *, cpu_only=False):
    result = []
    for file, name in sorted(spaces):
        declaration = re.findall(rf'\bstruct umem_space_ops\s+{name}\s*=\s*\{{\s*(?:\.kind\s*=\s*)?(\w+)',
                                 '\n'.join(sources[file]))
        if declaration not in (['UMEM_SPACE_CPU'], ['UMEM_SPACE_DEVICE']):
            raise ValueError(f'{file}: unknown memory mapping kind for {name}')
        if not cpu_only or declaration == ['UMEM_SPACE_CPU']:
            label = f'{name}@{Path(file).name}'
            image.immutable_table(label)
            result.append(label)
    return result


def callback_tables(image, sources):
    registered = registrations(image, sources)
    tables = {}
    if 'umem_init' in registered:
        image.immutable_table('umem_boot_hooks@large.c')
        tables[LEDGER] = [('->hooks\\.', ['umem_boot_hooks@large.c'])]
        tables[FIRMWARE_HEAP] = tables[LEDGER]
    if 'umem_policy_init' in registered:
        image.immutable_table('umem_cpu_el1')
        tables[POLICY] = [('->cpu\\.', ['umem_cpu_el1'])]
        tables[LARGE] = [('\\bumem_cpu_el1\\.', ['umem_cpu_el1'])]
    if 'app_space_set_access' in registered:
        tables[ACCESS] = [('\\bcpu->', ['umem_cpu_el1'])]
    return tables, registered


def complete_umem_spec(image, spec, depths, *, root=ROOT):
    """Map only callback fields that the linked OS installs in the ledger."""
    mappings = spec.setdefault('indirect', {})
    sources = {file: (root / file).read_text().splitlines() for file in (*SPACES, LEDGER, POLICY, ACCESS)}
    tables, registered = None, None
    spaces = {}
    while True:
        report = depths(image, spec)
        resolved = False
        for error in dict.fromkeys(error for row in report.values() for error in row.get('errors', ())):
            call = CALL.match(error)
            if not call:
                continue
            caller, offset, filename, number = call.groups()
            file, line = source_at(filename, int(number), sources)
            if file not in {LEDGER, POLICY, LARGE, ACCESS, FIRMWARE_HEAP}:
                continue
            if tables is None:
                tables, registered = callback_tables(image, sources)
            bindings = list(tables.get(file, ()))
            if file == LEDGER and caller in ('umem_map', 'umem_unmap', 'umem_free'):
                registration = 'umem_map' if caller == 'umem_free' else caller
                if registration in registered:
                    if caller not in spaces:
                        # umem_free refuses an extent with a device-space record
                        # before invoking the unmap or flush of any map on it.
                        spaces[caller] = space_tables(image, sources, registered[registration],
                                                      cpu_only=caller == 'umem_free')
                    expression = r'\.ops->' if caller == 'umem_free' else r'\bops->'
                    bindings.append((expression, spaces[caller]))
            targets = [{'table': table, 'field': field, 'nullable': True}
                       for expression, names in bindings
                       for field in sorted(set(re.findall(expression + r'(\w+)\s*\(', line)))
                       for table in names]
            if targets and offset not in mappings.setdefault(caller, {}):
                mappings[caller][offset] = targets
                resolved = True
        if not resolved:
            return spec, report
