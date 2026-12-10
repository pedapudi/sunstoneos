#!/usr/bin/env python3
"""Resolve scheduler and internal application-wait callbacks for a native OS ELF."""

import argparse
from copy import deepcopy
import json
from pathlib import Path
import re
import runpy


ROOT = Path(__file__).resolve().parents[1]
SCHEDULER = 'kernel/scheduler/'
APPLICATION = 'apps/os/application.c'
# Diagnostics describe inlined call sites using the original C source line.
CALL = re.compile(r'(.+)\+(0x[0-9a-f]+) \(([^:()]+):(\d+)\): unresolved (?:br|blr) ')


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
    return {name: sorted(set(targets)) for name, targets in out.items()}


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
        function = caller.split('@', 1)[0]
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


def complete_scheduler_spec(image, spec, depths, *, root=ROOT):
    """Add only known registrations, retaining any existing site annotations."""
    spec = deepcopy(spec)
    callbacks = scheduler_callbacks(root)
    application = application_callbacks(image, root)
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
            if path is None and filename != 'reent.c':
                continue
            lines = files.get(path, ())
            number = int(number)
            line = lines[number - 1] if 0 < number <= len(lines) else ''
            target = targets(image, caller, path or filename, line, callbacks, application)
            if target is not None:
                sites = mappings.setdefault(caller, {})
                if offset not in sites:
                    sites[offset] = target
                    resolved = True
        if not resolved:
            return spec, diagnostics


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image', type=Path)
    parser.add_argument('--spec', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--diagnostics', type=Path)
    args = parser.parse_args()
    # Keep analysis and symbol lookup on the same Image/StackError types.
    analyzer = runpy.run_path(str(ROOT / 'tools/task-stack-depth.py'))
    image = analyzer['Image'](args.image)
    spec, report = complete_scheduler_spec(image, json.loads(args.spec.read_text()), analyzer['depths'])
    args.output.write_text(json.dumps(spec, indent=2) + '\n')
    if args.diagnostics:
        args.diagnostics.write_text(json.dumps(report, indent=2) + '\n')


if __name__ == '__main__':
    main()
