#!/usr/bin/env python3
"""Resolve native service callbacks installed before task execution."""

from collections import defaultdict
from pathlib import Path
import re

from capstone import CS_GRP_CALL, CS_GRP_JUMP
from capstone.arm64 import ARM64_OP_IMM


ROOT = Path(__file__).resolve().parents[1]
CALL = re.compile(r'(.+)\+(0x[0-9a-f]+) \(([^:()]+):(\d+)\): unresolved (?:br|blr) ')
LOCATION = re.compile(r' \(([^:()]+):(\d+)\)')
LOCKS = 'platform/a733/shared_locks.c'
QUIESCE = 'apps/os/quiesce.c'
SOCKRING = 'network/sockring.c'
NET = 'network/net.c'
RETURN = 'apps/os/cpu-return.c'

REGISTRATIONS = {
    'os_quiesce_register': r'\bos_quiesce_register\(\s*&(\w+)\s*\)',
    'os_quiesce_step': r'\bos_quiesce_step\(\s*(\w+)\s*\)',
    'os_quiesce_note_faults': r'\bos_quiesce_note_faults\(\s*(\w+)\s*\)',
    'a733_platform_locks_init': r'\ba733_platform_locks_init\([^,]+,\s*(\w+)\s*,',
    'ss_sock_attach': r'\bss_sock_attach\((?:[^,]*,){4}\s*(\w+)\s*,',
    'net_create': r'\bnet_create\(\s*&(\w+)\s*,',
}


def path_of(root, filename):
    path = Path(filename)
    if path.parts[0] == 'src':
        path = Path(*path.parts[1:])
    return root / path


def label(image, name, path):
    qualified = f'{name}@{path.name}'
    return image.label(image.target(qualified if qualified in image.names else name))


def installed_callbacks(image, root):
    """Verify every linked constructor call points to a named registration."""
    constructors = {image.target(name): name for name in REGISTRATIONS if name in image.names}
    direct = defaultdict(set)
    files = {}
    for function in image.functions.values():
        for instruction in image.instructions(function):
            if CS_GRP_CALL not in instruction.groups and CS_GRP_JUMP not in instruction.groups:
                continue
            operand = instruction.operands[-1]
            constructor = constructors.get(operand.imm) if operand.type == ARM64_OP_IMM else None
            if not constructor:
                continue
            match = LOCATION.fullmatch(image.location(instruction.address))
            path = path_of(root, match[1]) if match else None
            if path is not None and path.is_file():
                if path not in files:
                    files[path] = path.read_text().splitlines()
                line = int(match[2])
                if 0 < line <= len(files[path]):
                    names = re.findall(REGISTRATIONS[constructor], files[path][line - 1])
                    if names:
                        direct[constructor].update((path, name) for name in names)
                        continue
            raise ValueError(f'Unknown registration for {constructor} at {image.site(function.address, instruction.address)}')
    return direct


def service_callbacks(image, root):
    direct = installed_callbacks(image, root)
    quiesce = defaultdict(set)
    for path, object_name in direct['os_quiesce_register']:
        source = path.read_text()
        match = re.search(rf'\bstruct os_quiesce\s+{object_name}\s*=\s*\{{([^}}]+)\}};', source)
        if not match:
            raise ValueError(f'{path}: unrecognised quiesce registration {object_name}')
        fields = dict(re.findall(r'\.(step|expired)\s*=\s*(\w+)', match[1]))
        if 'step' not in fields:
            raise ValueError(f'{path}: quiesce registration {object_name} has no named step')
        for field, callback in fields.items():
            if callback != 'NULL':
                quiesce[field].add(label(image, callback, path))
    # os_quiesce_step forwards note to os_quiesce_note_faults unchanged.
    notes = direct['os_quiesce_step'] | {(path, name) for path, name in direct['os_quiesce_note_faults']
                                        if path != root / QUIESCE or name != 'note'}
    quiesce['note'].update(label(image, name, path) for path, name in notes if name != 'NULL')

    lock_now = {label(image, name, path) for path, name in direct['a733_platform_locks_init']}
    # Native initialisation clears p->deadline. CPU return is the only writer
    # after the shared lock constructor and publishes the deadline before use.
    lock_deadline = {label(image, name, Path(RETURN)) for name in re.findall(
        r'\bproviders\.shared\.locks\.deadline\s*=(?!=)\s*(\w+)\s*;', (root / RETURN).read_text())
        if name in image.names}
    sockets = {label(image, name, path) for path, name in direct['ss_sock_attach'] if name != 'NULL'}
    wakes = set()
    for path, environment in direct['net_create']:
        source = path.read_text()
        match = re.search(rf'\bstruct net_env\s+{environment}\s*=\s*\{{([^}}]+)\}};', source)
        if not match:
            raise ValueError(f'{path}: unrecognised network environment {environment}')
        wakes.update(label(image, name, path) for name in re.findall(r'\.wake_task\s*=\s*(\w+)', match[1])
                     if name != 'NULL')
    return {
        QUIESCE: {r'\bp->step\s*\(': quiesce['step'], r'\bp->expired\s*\(': quiesce['expired'],
                  r'\bnote\s*\(': quiesce['note']},
        LOCKS: {r'\bp->now\s*\(': lock_now, r'\bp->deadline\s*\(': lock_deadline},
        SOCKRING: {r'\bs->kernel_call\s*\(': sockets},
        NET: {r'\b\w+->env\.wake_task\s*\(': wakes},
    }


def service_site(root, error):
    match = CALL.match(error)
    if not match:
        return None
    caller, offset, filename, lineno = match.groups()
    path = path_of(root, filename)
    if not path.is_relative_to(root):
        return None
    return caller, offset, path.relative_to(root).as_posix(), int(lineno)


def complete_service_spec(image, spec, depths, *, root=ROOT):
    """Add the registrations used at unresolved linked service call sites."""
    files = {source: (root / source).read_text().splitlines() for source in (LOCKS, QUIESCE, SOCKRING, NET)}
    callbacks = None
    mappings = spec.setdefault('indirect', {})
    while True:
        report = depths(image, spec)
        resolved = False
        for error in dict.fromkeys(e for entry in report.values() for e in entry.get('errors', ())):
            site = service_site(root, error)
            if not site:
                continue
            caller, offset, filename, lineno = site
            lines = files.get(filename, ())
            if not 0 < lineno <= len(lines):
                continue
            if callbacks is None:
                callbacks = service_callbacks(image, root)
            for field, targets in callbacks[filename].items():
                if re.search(field, lines[lineno - 1]) and offset not in mappings.setdefault(caller, {}):
                    mappings[caller][offset] = sorted(targets)
                    resolved = True
        if not resolved:
            return spec, report
