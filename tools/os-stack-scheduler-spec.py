#!/usr/bin/env python3
"""Resolve scheduler and internal application-wait callbacks for a native OS ELF."""

import argparse
from copy import deepcopy
import json
from pathlib import Path
import re
import runpy
import struct

from elftools.elf.elffile import ELFFile


ROOT = Path(__file__).resolve().parents[1]
SOURCE_CACHE = Path.home() / '.cache/sunstoneos/sources'
SCHEDULER = 'kernel/scheduler/'
APPLICATION = 'apps/os/application.c'
# Diagnostics describe inlined call sites using the original C source line.
CALL = re.compile(r'(.+)\+(0x[0-9a-f]+) \(([^:()]+):(\d+)\): unresolved (?:br|blr) ')
FILE_CALLBACK = r'_(?:read|write|seek(?:64)?|close)'


def linked(image, name, file=None):
    """Select the linked, sized code for a registration, when its profile links it."""
    qualified = f'{name}@{file}' if file else name
    candidates = image.names.get(qualified, ())
    if not candidates and file:
        candidates = [s for s in image.names.get(name, ()) if not s.file]
    if len(candidates) > 1:
        raise ValueError(f'{qualified}: ambiguous callback in linked image')
    return [s.label() for s in candidates if s.address in image.functions and
            (s.kind == 'STT_FUNC' and s.size)]


def required(image, name, file='tasks.c'):
    targets = linked(image, name, file)
    if not targets:
        raise ValueError(f'missing linked scheduler callback {name}')
    return targets


def one_registration(text, pattern):
    names = set(re.findall(pattern, text))
    if len(names) != 1:
        raise ValueError(f'expected one scheduler callback registration for {pattern}: {sorted(names)}')
    return names.pop()


def backend(field):
    return [{'table': 'ssKernelBackend', 'field': field, 'nullable': True}]


def scheduler_callbacks(root):
    """Read the production scheduler's one registry, control and notification composition."""
    source = (root / (SCHEDULER + 'freertos.c')).read_text()
    ops = one_registration(source, r'\bstruct ss_control_ops ops\s*=\s*\{([^}]+)\};')
    return {
        'ops': dict(re.findall(r'\.(\w+)\s*=\s*(\w+)', ops)),
        'register': one_registration(source, r'ss_kernel_handle_register\(&ssKernelRegistry,\s*\w+,\s*(\w+),'),
        'retire': one_registration(source, r'ss_kernel_registry_init_retirement\(&ssKernelRegistry,\s*NULL,\s*(\w+),'),
        'wake': one_registration(source, r'\bowner_wake\s*=\s*(\w+)\s*;'),
        'inspect': one_registration(source, r'ss_owner_drain\([^,]+,\s*(\w+),'),
        'expired': one_registration(source, r'ss_deadline_expire\([^,]+,[^,]+,[^,]+,\s*(\w+),'),
        'mutate': one_registration(source, r'ss_control_publish\([^,]+,[^,]+,\s*(\w+),'),
    }


def application_callbacks(image, root):
    """Collect private wait predicates from the source calls that pass them."""
    out = {key: [] for key in ('application_wait_event', 'call_unless', 'application_wait_for')}
    calls = {
        'application_wait_event': r'\b(?:os_application_wait_ready|application_wait_event)\([^,\n]+,\s*(\w+)\s*,',
        'call_unless': r'\b(?:os_application_wait_unless|application_wait_until_unless)\([^,\n]+,\s*(\w+)\s*\)',
        'application_wait_for': r'\bapplication_wait_for\(\s*(\w+)\s*,',
    }
    for source in sorted((root / 'apps/os').glob('*.c')):
        text = source.read_text()
        forwarded = {'NULL'}
        if source.name == 'application.c':
            forwarded.update(('ready', 'unless', 'done'))
        for function, pattern in calls.items():
            for name in set(re.findall(pattern, text)) - forwarded:
                out[function].extend(linked(image, name, source.name))
    out['application_wait_event'].extend(linked(image, 'call_unless', 'application.c'))
    out['call_unless'].extend(out['application_wait_for'])
    out['application_wait_until_unless'] = out['call_unless']
    return {name: sorted(set(targets)) for name, targets in out.items()}


def gpu_peer_callbacks(image):
    """Read the immutable declaration selected by peer_declarations."""
    if image.names.get('ss_gpu_share'):
        if image.names.get('ss_gpu_shares'):
            return []  # Admission refuses two declaration forms.
        return [{'table': 'ss_gpu_share', 'field': 'main'}]
    if not image.names.get('ss_gpu_shares'):
        return []
    declaration = image.immutable_table('ss_gpu_shares')
    # ss_gpu_share_set stores one AArch64 pointer and an unsigned count.
    address, count = struct.unpack('<QI4x', image.read(declaration, 0, 16))
    if not address or not count:
        return []
    records = {symbol for symbols in image.names.values() for symbol in symbols
               if symbol.address == address and symbol.kind == 'STT_OBJECT' and
               symbol.section in image.read_only}
    if len(records) != 1:
        return None
    table, = records
    offsets = image.field_offsets(table, 'main', True)
    if count > len(offsets):
        raise ValueError('GPU peer declaration exceeds its linked array')
    return [{'table': table.label(), 'offset': offset} for offset in offsets[:count]]


def task_init_callbacks(image):
    """Read the constructors in the linker-defined application task array."""
    first = '__app_task_init_start'
    last = '__app_task_init_end'
    if not image.names.get(first) and not image.names.get(last):
        return []  # An image with neither weak symbol has no constructor array.
    start, end = image.symbol(first).address, image.symbol(last).address
    if start == end:
        return []
    if start > end or start % 8 or end % 8:
        raise ValueError('invalid task constructor array extent')
    array = image.read_only_at(start, end - start)
    if array is None:
        raise ValueError('task constructor array must be read-only')
    return sorted({image.label(address) for address, in struct.iter_unpack('<Q', array)})


def newlib_stdio(image, root, source_cache):
    """Collect linked FILE operations installed by the pinned newlib constructors."""
    lock = json.loads((root / 'sources.lock.json').read_text())['newlib']
    libc = source_cache / lock['directory'] / 'newlib/libc'
    files = {}
    callbacks = {}
    for directory in (libc / 'stdio', libc / 'stdio64'):
        for path in sorted(directory.glob('*.c')):
            source = path.read_text()
            files[path.name] = source.splitlines()
            for field, expression in re.findall(rf'(?:->|\.)({FILE_CALLBACK})\s*=(?!=)\s*([^;]+);', source):
                if re.fullmatch(rf'\s*\w+->{field}\s*', expression):
                    continue  # vfprintf copies the operation from the original FILE.
                assignment = re.fullmatch(r'\s*(?:[^?]+\?\s*)?(\w+)\s*(?::\s*NULL\s*)?', expression)
                if assignment is None:
                    raise ValueError(f'{path.name}: unrecognised FILE operation {expression!r}')
                name, = assignment.groups()
                if name != 'NULL':
                    callbacks.setdefault(field, set()).update(linked(image, name, path.name))
    return files, callbacks


def targets(image, caller, path, line, callbacks, application):
    if path == SCHEDULER + 'owner.c':
        if field := re.search(r'\bb->(barrier|wait|event|publish|sgi)\s*\(', line):
            return backend(field[1])
        if 'd->retirement.notify(' in line:
            return required(image, callbacks['retire'])
        if 'inspect(ctx,' in line:
            return required(image, callbacks['inspect'])
    elif path == SCHEDULER + 'freertos_control.c':
        if 'c->backend->sgi(' in line:
            return backend('sgi')
        if field := re.search(r'\bc->ops\.(\w+)\s*\(', line):
            return required(image, callbacks['ops'][field[1]])
        if 'mutate(context,' in line:
            return required(image, callbacks['mutate'])
    elif path == SCHEDULER + 'freertos_registry.c' and 'initialize(context,' in line:
        return required(image, callbacks['register'])
    elif path == SCHEDULER + 'notification.c' and 'n->owner_wake(' in line:
        return required(image, callbacks['wake'])
    elif path == SCHEDULER + 'deadline.c' and 'callback(ctx,' in line:
        return required(image, callbacks['expired'])
    elif path == APPLICATION:
        if 'peer->declaration->main(' in line:
            return gpu_peer_callbacks(image)
        function = caller.split('@', 1)[0]
        if function == 'main_entry' and '(*entry)();' in line:
            return task_init_callbacks(image)
        if function in application:
            return application[function] or None
    elif path == 'reent.c' and caller == '_reclaim_reent':
        # _REENT_INIT_PTR clears __cleanup. The pinned AArch64 newlib installs
        # cleanup_stdio via __sinit (newlib/libc/stdio/findfp.c). An image without
        # either symbol has no installer for that field.
        cleanup = linked(image, 'cleanup_stdio')
        if cleanup or not image.names.get('__sinit'):
            return cleanup
    return None


def complete_scheduler_spec(image, spec, depths, *, root=ROOT, source_cache=SOURCE_CACHE):
    """Add only known registrations, retaining any existing site annotations."""
    spec = deepcopy(spec)
    callbacks = scheduler_callbacks(root)
    application = application_callbacks(image, root)
    libc, stdio = newlib_stdio(image, root, source_cache)
    files = {path.relative_to(root).as_posix(): path.read_text().splitlines()
             for path in (root / SCHEDULER).glob('*.c')}
    files[APPLICATION] = (root / APPLICATION).read_text().splitlines()
    mappings = spec.setdefault('indirect', {})
    while True:
        resolved = False
        diagnostics = depths(image, spec)
        errors = dict.fromkeys(e for item in diagnostics.values() for e in item.get('errors', ()))
        for error in errors:
            call = CALL.match(error)
            if not call:
                continue
            caller, offset, filename, number = call.groups()
            path = next((p for p in files if filename == p or filename.endswith('/' + p)), None)
            path = path or filename
            if path not in files and path not in libc and path != 'reent.c':
                continue
            lines = files.get(path, libc.get(path, ()))
            number = int(number)
            line = lines[number - 1] if 0 < number <= len(lines) else ''
            if path in libc:
                field = re.search(rf'->({FILE_CALLBACK})\s*\(', line)
                target = (sorted(stdio.get(field[1], ())) or None) if field else None
            else:
                target = targets(image, caller, path, line, callbacks, application)
            if target is not None:
                sites = mappings.setdefault(caller, {})
                if offset not in sites:
                    sites[offset] = target
                    resolved = True
        if not resolved:
            return spec, diagnostics


def retirement_slots(image, root):
    """Use the count of completion incarnations in the linked registry."""
    source = (root / (SCHEDULER + 'freertos.c')).read_text()
    if not re.search(r'static\s+_Atomic\s+uint64_t\s+ssKernelCleanupCompleted\[SS_OWNER_SLOTS\]', source):
        raise ValueError('the scheduler no longer declares one completion incarnation per registry slot')
    with image.path.open('rb') as stream:
        symbol = ELFFile(stream).get_section_by_name('.symtab').get_symbol_by_name('ssKernelCleanupCompleted')
        if not symbol or len(symbol) != 1 or symbol[0]['st_info']['type'] != 'STT_OBJECT':
            raise ValueError('the image has no unique linked retirement table')
        size = symbol[0]['st_size']
    if not size or size % 8:
        raise ValueError('the retirement table is not a set of 64-bit completion incarnations')
    return size // 8


def scheduler_bounds(image, graph, *, primary_idle=False, root=ROOT):
    """Return linked transfer quotas for native scheduler recursion.

    The primary-idle case applies to a separately closed graph rooted at the
    linked primary idle entry. The idle task has no application idle hook and
    executes no deletion request. A waitable command is detached into its
    creator's task batch before unlock permits a context switch. From-ISR and
    self requests never enter that batch. The idle entry does ordinary cleanup
    but cannot reenter it through a wait on its own batch.
    """
    if primary_idle:
        names = {image.functions[caller].name for caller in graph}
        # A linked hook or a task-mode delete path invalidates the idle proof.
        if 'prvIdleTask' not in names or names & {'vApplicationIdleHook', 'vTaskDelete', 'ss_kernel_test_request'}:
            raise ValueError('primary idle can reach a task deletion or a user idle hook')
    quotas = {
        # The assertion runs after raising the API mask. A nested call sees
        # that mask and returns before the assertion.
        ('ssKernelTaskMask', 'platform_panic'): 1,
        # The claim sets failing before taking the pre-scheduler terminal.
        # A nested panic sees failing. Idle itself starts after the scheduler.
        ('failure_claim', 'a733_qualification_worker_done'): 0 if primary_idle else 1,
    }
    if primary_idle:
        quotas['ssKernelCommandsFinish', 'ssKernelCleanup'] = 0
    result = {}
    slots = None
    for caller, edges in graph.items():
        function = image.functions[caller]
        for target, site in edges:
            callee = image.functions[target]
            key = function.name, callee.name
            if key == ('ssKernelCleanup', '_reclaim_reent'):
                # Every live destructor has cleared its own pending bit. The
                # registry continues to reserve that slot until it returns.
                if primary_idle:
                    limit = 1
                else:
                    if slots is None:
                        slots = retirement_slots(image, root)
                    limit = slots
            elif key in quotas:
                limit = quotas[key]
            else:
                continue
            result.setdefault(function.label(), {})[hex(site - caller)] = {
                'target': callee.label(), 'max_active': limit,
            }
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image', type=Path)
    parser.add_argument('--spec', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--diagnostics', type=Path)
    parser.add_argument('--source-cache', type=Path, default=SOURCE_CACHE)
    args = parser.parse_args()
    # Keep analysis and symbol lookup on the same Image/StackError types.
    analyzer = runpy.run_path(str(ROOT / 'tools/task-stack-depth.py'))
    image = analyzer['Image'](args.image)
    spec, report = complete_scheduler_spec(image, json.loads(args.spec.read_text()), analyzer['depths'],
                                           source_cache=args.source_cache)
    args.output.write_text(json.dumps(spec, indent=2) + '\n')
    if args.diagnostics:
        args.diagnostics.write_text(json.dumps(report, indent=2) + '\n')


if __name__ == '__main__':
    main()
