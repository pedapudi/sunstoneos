#!/usr/bin/env python3
"""Resolve the native GPU ring callbacks and the NPU retirement notification."""

import re
from pathlib import Path

from capstone import CS_GRP_CALL, CS_GRP_JUMP
from capstone.arm64 import ARM64_OP_IMM


ROOT = Path(__file__).resolve().parents[1]
CALL = re.compile(r'(.+)\+(0x[0-9a-f]+) \(([^:()]+):(\d+)\): unresolved (?:br|blr) ')
CCB = 'drivers/gpu/pvr_ccb.c'
CCCB = 'drivers/gpu/pvr_cccb.c'
BACKEND = 'platform/a733/gpu_backend.c'
SERVICE = 'drivers/gpu/pvr_gpu_service.c'
COMPUTE = 'drivers/gpu/pvr_compute_queue.c'
OS_GPU = 'apps/os/gpu.c'
OS_NPU = 'apps/os/npu.c'
NPU_API = 'runtime/npu_app.c'
CCCB_CALLERS = (COMPUTE, 'drivers/gpu/pvr_compute_service.c', 'drivers/gpu/pvr_render_service.c',
                'platform/a733/gpu_render.c')
REGISTRATIONS = {
    'pvr_ccb_init': {SERVICE: r'\bpvr_ccb_init\(&s->queue,\s*&c->queue,'},
    'pvr_cccb_init': dict.fromkeys(CCCB_CALLERS, r'\bpvr_cccb_init\([^,]+,\s*&(\w+)\s*,'),
    'a733_gpu_backend_bind': {OS_GPU: r'\ba733_gpu_backend_bind\(&gpu\.backend,'},
    'pvr_gpu_service_init': {OS_GPU: r'\bpvr_gpu_service_init\(&gpu\.service,\s*&gpu\.firmware\.config,'},
    'ss_npu_service_bind_event': {OS_NPU: r'\bss_npu_service_bind_event\(\s*(\w+)\s*,'},
}


def one_match(pattern, source):
    values = re.findall(pattern, source, flags=re.S)
    if len(values) != 1:
        raise ValueError(f'Expected one provider registration matching {pattern}')
    return values[0]


def targets(image, file, names):
    result = []
    for name in names:
        local = f'{name}@{Path(file).name}'
        label = local if local in image.names else name
        result.append(image.label(image.target(label)))
    return sorted(set(result))


def ops_fields(root, name):
    source = (root / 'include' / f'{name.removesuffix("_ops")}.h').read_text()
    body = one_match(rf'\bstruct {name}\s*\{{([^}}]+)\}};', source)
    return re.findall(r'\(\*(\w+)\)\(', body)


def positional_ops(initializer, fields):
    names = [name.strip() for name in initializer.split(',')]
    if len(fields) != len(names) or any(not re.fullmatch(r'\w+', name) for name in names):
        raise ValueError(f'Unexpected callback initializer {{{initializer}}}')
    return dict(zip(fields, names))


def source_at(filename, number, files):
    path = next((path for path in files if filename == path or filename.endswith('/' + path)), None)
    if path and 0 < number <= len(files[path]):
        return path, files[path][number - 1]
    return '', ''


def linked_registrations(image, files):
    constructors = {image.target(name): name for name in REGISTRATIONS if name in image.names}
    registrations = {name: set() for name in constructors.values()}
    for function in image.functions.values():
        for insn in image.instructions(function):
            if CS_GRP_CALL not in insn.groups and CS_GRP_JUMP not in insn.groups:
                continue
            operand = insn.operands[-1]
            name = constructors.get(operand.imm) if operand.type == ARM64_OP_IMM else None
            if not name:
                continue
            location = image.location(insn.address)
            match = re.fullmatch(r' \((.+):(\d+)\)', location)
            file, line = source_at(match[1], int(match[2]), files) if match else ('', '')
            pattern = REGISTRATIONS[name].get(file)
            registration = re.search(pattern, line) if pattern else None
            if not registration:
                raise ValueError(f'Unknown {name} registration at {image.site(function.address, insn.address)}')
            registrations[name].add((file, registration[1] if registration.lastindex else ''))
    if any(not entries for entries in registrations.values()):
        raise ValueError('A native GPU or NPU constructor has no verified linked registration')
    return registrations


def gpu_callbacks(image, root, files):
    registrations = linked_registrations(image, files)
    callbacks = {}
    if 'a733_gpu_backend_bind' in registrations:
        if not {'pvr_ccb_init', 'pvr_gpu_service_init'} <= registrations.keys():
            raise ValueError('The native backend does not have a verified GPU service and ring')
        backend = '\n'.join(files[BACKEND])
        queue = positional_ops(one_match(r'c->queue\s*=\s*\(struct pvr_ccb_ops\)\{([^}]+)\}', backend),
                               ops_fields(root, 'pvr_ccb_ops'))
        start_now = one_match(r'c->start\s*=\s*\(struct pvr_gpu_start_ops\)\{\s*(\w+)\s*,', backend)
        job_now = one_match(r'c->job_now\s*=\s*(\w+)\s*;', backend)
        job_kick = one_match(r'c->job_kick\s*=\s*(\w+)\s*;', backend)
        # The direct CCB view takes its doorbell from the same service configuration.
        one_match(r'\(struct pvr_ccb_direct\)\{[^}]*,\s*c->job_kick,\s*c->context\s*\}', '\n'.join(files[COMPUTE]))
        # The native composition passes the one external provider at backend bind.
        os_gpu = '\n'.join(files[OS_GPU])
        one_match(r'\ba733_gpu_backend_bind\([^;]+,\s*&external\s*\)', os_gpu)
        external = one_match(r'struct a733_gpu_backend_external external\s*=\s*\{([^}]+)\}', os_gpu)
        live = one_match(r'\.live\s*=\s*(\w+)', external)
        callbacks.update({
            CCB: {**{f'->ops.{field}(': targets(image, BACKEND, (name,)) for field, name in queue.items()},
                  '->direct.doorbell(': targets(image, BACKEND, (job_kick,))},
            SERVICE: {'->config.start.now(': targets(image, BACKEND, (start_now,))},
            COMPUTE: {'->config.job_now(': targets(image, BACKEND, (job_now,)),
                      '->config.job_kick(': targets(image, BACKEND, (job_kick,))},
            BACKEND: {'->external.live(': targets(image, OS_GPU, (live,))},
        })

    if 'pvr_cccb_init' in registrations:
        fields = ops_fields(root, 'pvr_cccb_ops')
        client_ops = {f'->ops.{field}(': set() for field in fields}
        for file, variable in registrations['pvr_cccb_init']:
            declarations = re.findall(r'\bstruct pvr_cccb_ops\s+([^;]+);', '\n'.join(files[file]))
            initializers = {body for declaration in declarations
                            for body in re.findall(rf'\b{variable}\s*=\s*\{{([^}}]+)\}}', declaration)}
            if len(initializers) != 1:
                raise ValueError(f'{file}: expected one {variable} initializer for a linked client ring')
            for field, name in positional_ops(next(iter(initializers)), fields).items():
                client_ops[f'->ops.{field}('].update(targets(image, file, (name,)))
        callbacks[CCCB] = {expression: sorted(names) for expression, names in client_ops.items()}

    if 'ss_npu_service_bind_event' in registrations:
        callbacks[NPU_API] = {'box.notify(': sorted({label for file, name in registrations['ss_npu_service_bind_event']
                                                     for label in targets(image, file, (name,))})}
    return callbacks


def complete_gpu_spec(image, spec, depths, *, root=ROOT):
    """Map calls whose targets come from the linked native GPU and NPU constructors."""
    mappings = spec.setdefault('indirect', {})
    sources = set(REGISTRATIONS['pvr_cccb_init']) | {CCB, CCCB, BACKEND, SERVICE, OS_GPU, OS_NPU, NPU_API}
    files = {file: (root / file).read_text().splitlines() for file in sorted(sources)}
    callbacks = None
    while True:
        report = depths(image, spec)
        resolved = False
        for error in dict.fromkeys(error for row in report.values() for error in row.get('errors', ())):
            call = CALL.match(error)
            if not call:
                continue
            caller, offset, filename, number = call.groups()
            file, line = source_at(filename, int(number), files)
            if file not in {CCB, CCCB, SERVICE, COMPUTE, BACKEND, NPU_API}:
                continue
            if callbacks is None:
                callbacks = gpu_callbacks(image, root, files)
            names = sorted({target for expression, targets in callbacks.get(file, {}).items()
                            if expression in line for target in targets})
            if names and offset not in mappings.setdefault(caller, {}):
                mappings[caller][offset] = names
                resolved = True
        if not resolved:
            return spec, report
