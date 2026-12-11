#!/usr/bin/env python3
"""Resolve native Type-C and camera TWI stack callbacks from linked registrations."""

from collections import defaultdict
from pathlib import Path
import re

from capstone import CS_GRP_CALL, CS_GRP_JUMP
from capstone.arm64 import ARM64_OP_IMM


ROOT = Path(__file__).resolve().parents[1]
CALL = re.compile(r'(.+)\+(0x[0-9a-f]+) \(([^:()]+):(\d+)\): unresolved (?:br|blr) ')
LOCATION = re.compile(r' \(([^:()]+):(\d+)\)')
TYPEC = 'drivers/usb/a733_typec.c'
TYPEC_NATIVE = 'platform/a733/typec_native.c'
TWI = 'drivers/i2c/a733_twi.c'
TWI_NATIVE = 'drivers/i2c/a733_twi_native.c'
CAMERA = 'drivers/camera/a733_camera_native.c'

# Each low-level engine copies the operation record before any task can
# dispatch through it. The camera and Type-C buses share the TWI engine.
INSTALLERS = {
    'a733_typec_init': {
        TYPEC_NATIVE: r'\ba733_typec_init\(&n->provider,\s*&cfg\)',
    },
    'a733_twi_init_controller': {
        TYPEC_NATIVE: r'\ba733_twi_init_controller\(&n->bus,\s*&n->bus_ops,\s*n,',
        CAMERA: r'\ba733_twi_init_controller\(&n->twi,\s*&n->twi_native\.operations,\s*&n->twi_native,',
    },
}
OPERATIONS = {
    (TYPEC, TYPEC_NATIVE): ('a733_typec_ops', 'include/a733_typec.h', TYPEC_NATIVE, 'cfg.ops'),
    (TWI, TYPEC_NATIVE): ('a733_twi_ops', 'include/a733_twi.h', TYPEC_NATIVE, 'n->bus_ops'),
    (TWI, CAMERA): ('a733_twi_ops', 'include/a733_twi.h', TWI_NATIVE, 'n->operations'),
}
ENGINES = {
    TYPEC: ('a733_typec_init', r'->config\.ops\.(\w+)\s*\('),
    TWI: ('a733_twi_init_controller', r'->ops\.(\w+)\s*\('),
}


def source_path(filename, paths):
    return next((path for path in paths if filename == path or filename.endswith('/' + path)), None)


def linked_installers(image, files):
    constructors = {image.target(name): name for name in INSTALLERS if name in image.names}
    installed = defaultdict(set)
    for function in image.functions.values():
        for instruction in image.instructions(function):
            if CS_GRP_CALL not in instruction.groups and CS_GRP_JUMP not in instruction.groups:
                continue
            target = instruction.operands[-1]
            name = constructors.get(target.imm) if target.type == ARM64_OP_IMM else None
            if not name:
                continue
            location = LOCATION.fullmatch(image.location(instruction.address))
            providers = INSTALLERS[name]
            file = source_path(location[1], providers) if location else None
            number = int(location[2]) if location else 0
            if not file or not 0 < number <= len(files[file]) or not re.search(providers[file], files[file][number - 1]):
                raise ValueError(f'Unknown {name} registration at {image.site(function.address, instruction.address)}')
            installed[name].add(file)
    return installed


def operation_fields(image, root, engine, installer):
    record, header, owner, member = OPERATIONS[engine, installer]
    declaration = (root / header).read_text()
    fields = re.findall(rf'\bstruct {record}\s*\{{([^}}]+)\}};', declaration)
    source = (root / owner).read_text()
    initializers = re.findall(rf'{re.escape(member)}\s*=\s*\(struct {record}\)\{{([^}}]+)\}}', source)
    if len(fields) != 1 or len(initializers) != 1:
        raise ValueError(f'{owner}: expected one native registration in {member}')
    pointers = re.findall(r'\(\*(\w+)\)\(', fields[0])
    names = [name.strip() for name in initializers[0].split(',')]
    if len(names) != len(pointers) or any(not re.fullmatch(r'\w+', name) for name in names):
        raise ValueError(f'{owner}: unexpected callbacks for {record}')
    result = {}
    for field, name in zip(pointers, names, strict=True):
        qualified = f'{name}@{Path(owner).name}'
        result[field] = image.label(image.target(qualified))
    return result


def complete_typec_spec(image, spec, depths, *, root=ROOT):
    """Resolve calls backed by the exact Type-C and TWI installers in the ELF."""
    files = {file: (root / file).read_text().splitlines()
             for file in {*ENGINES, *(file for providers in INSTALLERS.values() for file in providers)}}
    mappings = spec.setdefault('indirect', {})
    callbacks = None
    while True:
        report = depths(image, spec)
        changed = False
        for error in dict.fromkeys(error for row in report.values() for error in row.get('errors', ())):
            call = CALL.match(error)
            if not call:
                continue
            caller, offset, filename, number = call.groups()
            engine = source_path(filename, ENGINES)
            if not engine or not 0 < int(number) <= len(files[engine]):
                continue
            fields = set(re.findall(ENGINES[engine][1], files[engine][int(number) - 1]))
            if len(fields) != 1 or offset in mappings.get(caller, {}):
                continue
            if callbacks is None:
                installed = linked_installers(image, files)
                callbacks = {
                    file: [operation_fields(image, root, file, provider) for provider in sorted(installed[constructor])]
                    for file, (constructor, _) in ENGINES.items()
                }
            field, = fields
            records = callbacks[engine]
            if records and all(field in record for record in records):
                mappings.setdefault(caller, {})[offset] = sorted({record[field] for record in records})
                changed = True
        if not changed:
            return spec, report
