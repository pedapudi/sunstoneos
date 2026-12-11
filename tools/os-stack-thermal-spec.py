#!/usr/bin/env python3
"""Resolve the native thermal, CPU clock and performance callbacks."""

from collections import defaultdict
from pathlib import Path
import re
import runpy

from capstone import CS_GRP_CALL, CS_GRP_JUMP
from capstone.arm64 import ARM64_OP_IMM


ROOT = Path(__file__).resolve().parents[1]
THERMAL = 'apps/os/thermal.c'
DRIVER = 'drivers/thermal/a733_thermal.c'
CPU = 'apps/os/cpu.c'
CLOCK = 'drivers/clock/a733_cpu_clock.c'
PERF = 'apps/os/perf.c'
PERF_MODE = 'drivers/power/a733_perf_mode.c'
ENTRY = 'apps/os/cpu-return-entry.c'

REGISTRATIONS = {
    'a733_thermal_init': ((THERMAL, r'a733_thermal_init\(&thermal.driver,&thermal.config,&ops,&thermal,', 'thermal'),),
    'a733_thermal_policy_init': ((THERMAL, r'a733_thermal_policy_init\(&thermal.policy,t,(\w+),&thermal\)', 'policy'),),
    'a733_cpu_clock_init': ((CPU, r'a733_cpu_clock_init\(c,&config,&clock_ops,&owner,', 'clock'),),
    'a733_perf_init': ((PERF, r'a733_perf_init\(&perf.engine,cpu->report.sid_word,owned,&ops,&perf\)', 'perf'),),
    'os_cpu_return_entry_guard': ((CPU, r'os_cpu_return_entry_guard\(c,policy,now,(\w+),NULL\)', 'entry'),),
    'a733_cpu_clock_report': (
        (CPU, r'a733_cpu_clock_report\((\w+),NULL,&\w+\)', 'direct'),
        (PERF, r'a733_cpu_clock_report\((\w+),0,&perf.report\)', 'direct'),
        (CLOCK, r'a733_cpu_clock_report\(c->ops.read,c->cookie,r\)', 'clock'),
        (ENTRY, r'a733_cpu_clock_report\(read,cookie,&live\)', 'entry'),
    ),
}
LOCATION = re.compile(r' \(([^:()]+):(\d+)\)')
CALL = re.compile(r'(.+)\+(0x[0-9a-f]+) \(([^:()]+):(\d+)\): unresolved (?:br|blr) ')


def linked_registrations(image, files):
    constructors = {image.target(name): name for name in REGISTRATIONS if name in image.names}
    seen = defaultdict(set)
    for function in image.functions.values():
        for instruction in image.instructions(function):
            if CS_GRP_CALL not in instruction.groups and CS_GRP_JUMP not in instruction.groups:
                continue
            operand = instruction.operands[-1]
            name = constructors.get(operand.imm) if operand.type == ARM64_OP_IMM else None
            if not name:
                continue
            location = LOCATION.fullmatch(image.location(instruction.address))
            if location:
                line = int(location[2])
                for file, pattern, mode in REGISTRATIONS[name]:
                    if location[1].endswith(file) and 0 < line <= len(files[file]):
                        match = re.search(pattern, files[file][line - 1])
                        if match:
                            seen[name].add((mode, file, match[1] if match.lastindex else None))
                            break
                else:
                    raise ValueError(f'Unknown thermal registration at {image.site(function.address, instruction.address)}')
            else:
                raise ValueError(f'Missing thermal registration source at {image.site(function.address, instruction.address)}')
    return seen


def bound_callbacks(image, root, files):
    observed = linked_registrations(image, files)

    def label(file, name):
        local = f'{name}@{Path(file).name}'
        return image.label(image.target(local if local in image.names else name))

    callbacks = {}
    if observed['a733_thermal_init']:
        provider_table = runpy.run_path(str(root / 'tools/os-stack-gpu-worker-spec.py'))['provider_table']
        fields = provider_table(root, '\n'.join(files[THERMAL]), r'\bstruct a733_thermal_ops ops\s*=\s*\{([^}]+)\}',
                                'a733_thermal_ops', 'a733_thermal')
        callbacks[DRIVER] = {field: [label(THERMAL, name)] for field, name in fields.items()}
    if observed['a733_thermal_policy_init']:
        callbacks.setdefault(DRIVER, {})['notify'] = sorted({label(file, name) for _, file, name in observed['a733_thermal_policy_init']})

    for name, file, table, fields in (
        ('a733_cpu_clock_init', CLOCK, 'clock_ops@cpu.c', ('now', 'read', 'write')),
        ('a733_perf_init', PERF_MODE, 'ops@perf.c', ('now', 'admit', 'act')),
    ):
        if observed[name]:
            image.immutable_table(table)
            callbacks[file] = {field: [{'table': table, 'field': field}] for field in fields}
    if observed['os_cpu_return_entry_guard']:
        callbacks[ENTRY] = {'reader': sorted({label(file, name) for _, file, name in observed['os_cpu_return_entry_guard']})}
    readers = []
    for mode, file, name in sorted(observed['a733_cpu_clock_report']):
        targets = ([label(file, name)] if mode == 'direct' else callbacks.get(CLOCK, {}).get('read')
                   if mode == 'clock' else callbacks.get(ENTRY, {}).get('reader'))
        if not targets:
            break
        for target in targets:
            if target not in readers:
                readers.append(target)
    else:
        if readers:
            callbacks.setdefault(CLOCK, {})['reader'] = readers
    return callbacks


def complete_thermal_spec(image, spec, depths, *, root=ROOT):
    """Add checked native targets, leaving other unresolved operations visible."""
    files = {file: (root / file).read_text().splitlines()
             for file in (THERMAL, DRIVER, CPU, CLOCK, PERF, PERF_MODE, ENTRY)}
    scopes = (DRIVER, CLOCK, PERF_MODE, ENTRY)
    callbacks = None
    mappings = spec.setdefault('indirect', {})
    while True:
        report = depths(image, spec)
        changed = False
        for error in dict.fromkeys(error for row in report.values() for error in row.get('errors', ())):
            call = CALL.match(error)
            if not call:
                continue
            caller, offset, filename, number = call.groups()
            file = next((file for file in scopes if filename.endswith(file)), None)
            if not file or not 0 < int(number) <= len(files[file]) or offset in mappings.get(caller, {}):
                continue
            line = files[file][int(number) - 1]
            fields = set(re.findall(r'->ops\.(\w+)\s*\(', line))
            if file == DRIVER and re.search(r'->notify\s*\(', line):
                fields.add('notify')
            if caller in ('a733_cpu_clock_report', 'os_cpu_return_entry_guard') and re.search(r'\bread\(cookie,', line):
                fields.add('reader')
            if not fields:
                continue
            if callbacks is None:
                callbacks = bound_callbacks(image, root, files)
            table = callbacks.get(file, {})
            if not fields <= table.keys():
                continue
            targets = []
            for field in sorted(fields):
                targets.extend(target for target in table[field] if target not in targets)
            mappings.setdefault(caller, {})[offset] = targets
            changed = True
        if not changed:
            return spec, report
