#!/usr/bin/env python3
"""Resolve the native GPU worker and shared GPU resource operation tables."""

import re
import runpy
from pathlib import Path

from capstone import CS_GRP_CALL, CS_GRP_JUMP
from capstone.arm64 import ARM64_OP_IMM


ROOT = Path(__file__).resolve().parents[1]
GPU = runpy.run_path(str(Path(__file__).with_name('os-stack-gpu-spec.py')))
BACKEND, SERVICE, OS = (GPU[name] for name in ('BACKEND', 'SERVICE', 'OS_GPU'))
COMPUTE = 'drivers/gpu/pvr_compute_service.c'
COMPUTE_RESERVED = 'platform/a733/gpu_compute_reserved.c'
QUEUE = 'platform/a733/gpu_queue.c'
GRAPHICS = 'platform/a733/gpu_graphics_memory.c'
GPOWER = 'drivers/gpu/a733_gpu_power.c'
GPLATFORM = 'drivers/gpu/a733_gpu_platform.c'
GPLATFORM_NATIVE = 'drivers/gpu/a733_gpu_platform_native.c'
GPERFORMANCE = 'drivers/gpu/a733_gpu_performance.c'
RESOURCES = 'drivers/gpu/a733_gpu_resources.c'
RESOURCES_NATIVE = 'drivers/gpu/a733_gpu_resources_native.c'
DOMAINS = 'drivers/power/a733_power_domains.c'
DOMAINS_NATIVE = 'drivers/power/a733_power_domains_native.c'
DOMAIN_ROW = 'include/a733_power_domain_row.h'
PMIC = 'drivers/power/a733_pmic.c'
PMIC_NATIVE = 'drivers/power/a733_pmic_native.c'
RAILS = 'drivers/power/a733_rail_leases.c'
PMIC_CONSUMER = 'drivers/power/a733_pmic_consumer.c'
CLOCKS = 'drivers/clock/a733_clock_leases.c'
SHARED = 'platform/a733/native_usb.c'
LOCKS = 'platform/a733/shared_locks.c'
POWER_FILES = {GPOWER, GPLATFORM, GPLATFORM_NATIVE, GPERFORMANCE, RESOURCES,
               RESOURCES_NATIVE, DOMAINS, DOMAINS_NATIVE, DOMAIN_ROW, PMIC,
               PMIC_NATIVE, RAILS, PMIC_CONSUMER, CLOCKS, SHARED, LOCKS}
FILES = {
    'pvr_gpu_start', 'pvr_gpu_stop', 'pvr_gpu_control', 'pvr_gpu_flush', 'pvr_gpu_clock',
    'pvr_free_list', 'pvr_compute_job', 'pvr_compute_programs', 'pvr_gpu_events',
}


RESOURCE_CALLS = {
    'a733_gpu_resources_native_init': r'\ba733_gpu_resources_native_init\(&n->gpu_native,\s*&n->locks\.callbacks\)',
    **{name: rf'\b{name}\(&n->gpu,\s*&n->gpu_native\.operations,\s*&n->gpu_native(?:,|\))'
       for name in ('a733_gpu_resources_init', 'a733_gpu_resources_init_clients')},
}
RESOURCE_CONSTRUCTORS = {'a733_platform_locks_init', *RESOURCE_CALLS}


CONSTRUCTORS = {
    SERVICE: ('pvr_gpu_start_init', 'pvr_gpu_stop_init', 'pvr_gpu_stop_init_unacknowledged',
              'pvr_gpu_control_init', 'pvr_gpu_control_count_executed', 'pvr_gpu_flush_init',
              'pvr_gpu_clock_hold', 'pvr_free_lists_init', 'pvr_gpu_events_init'),
    OS: ('a733_gpu_queue_prepare', 'a733_gpu_platform_init', 'a733_gpu_platform_native_init'),
    GPLATFORM: ('a733_gpu_power_init',),
    COMPUTE: ('pvr_compute_job_init',),
    SHARED: (*RESOURCE_CALLS, 'a733_pmic_native_init', 'a733_platform_locks_init',
             'a733_rail_leases_init', 'a733_clock_leases_init'),
    'include/a733_pmic_native.h': ('a733_pmic_init',),
    DOMAINS: ('a733_pmic_bind_service',),
    'apps/board/main.c': ('a733_power_domains_init', 'a733_power_domains_native_init'),
}


def verify_constructors(image, files, worker):
    # Service, platform and PMIC drivers can also link with standalone providers.
    # Check that this executable installs only the native OS records below.
    expected = {image.target(name): (name, file) for file, names in CONSTRUCTORS.items()
                for name in names if name in image.names and (worker or name in RESOURCE_CONSTRUCTORS)}
    seen = set()
    for function in image.functions.values():
        for instruction in image.instructions(function):
            if CS_GRP_CALL not in instruction.groups and CS_GRP_JUMP not in instruction.groups:
                continue
            operand = instruction.operands[-1]
            target = operand.imm if operand.type == ARM64_OP_IMM else 0
            if target not in expected:
                continue
            location = re.fullmatch(r' \((.+):(\d+)\)', image.location(instruction.address))
            name, source = expected[target]
            verified = location and Path(location[1]).name == Path(source).name
            if verified and name in RESOURCE_CALLS:
                file, line = GPU['source_at'](location[1], int(location[2]), files)
                verified = file == source and re.search(RESOURCE_CALLS[name], line)
            if not verified:
                raise ValueError(f'Another provider calls {name} at {image.site(function.address, instruction.address)}')
            seen.add(target)
    if seen != expected.keys():
        missing = sorted(image.label(target) for target in expected.keys() - seen)
        raise ValueError(f'No checked constructor call for {missing}')
    return {expected[target][0] for target in seen}


def provider_table(root, source, pattern, record, header=None, *, optional=None):
    header = header or record.removesuffix('_ops')
    structure = GPU['one_match'](rf'\bstruct {record}\s*\{{([^}}]+)\}};', (root / 'include' / f'{header}.h').read_text())
    fields = re.findall(r'\(\*(\w+)\)\(', structure)
    initializers = {tuple(value.strip() for value in row.split(',')) for row in re.findall(pattern, source, re.S)}
    if len(initializers) != 1:
        raise ValueError(f'Expected one native initializer for {record}')
    values = next(iter(initializers))
    if len(values) != len(fields):
        raise ValueError(f'Expected {len(fields)} native callbacks in {record}')
    if optional:
        values = tuple(optional.get(value, value) for value in values)
    if any(not re.fullmatch(r'\w+', value) for value in values):
        raise ValueError(f'Unexpected native callback in {record}: {values}')
    return dict(zip(fields, values))


def registrations(image, root, files, *, worker):
    installed = verify_constructors(image, files, worker)

    def read(file):
        return '\n'.join(files[file])

    callbacks = {}

    def register(file, expression, providers):
        callbacks.setdefault(file, {})[expression] = providers

    def table(file, fields, *, prefix='->ops.', owner=BACKEND):
        for field, name in fields.items():
            register(file, f'{prefix}{field}(', [] if name == 'NULL' else [(owner, name)])

    if ('a733_gpu_resources_native_init' in installed and
            installed & {'a733_gpu_resources_init', 'a733_gpu_resources_init_clients'}):
        operations = provider_table(root, read(RESOURCES_NATIVE), r'\.operations\s*=\s*\{([^}]+)\}',
                                    'a733_gpu_resource_ops', 'a733_gpu_resources')
        # native_usb_init replaces the raw clock between creating its
        # adapter and passing it to either resource manager constructor.
        shared = read(SHARED)
        clock = GPU['one_match'](
            r'\bn->gpu_native\.operations\.now\s*=\s*(\w+);\s*'
            r'int pck_ok\s*=\s*pck_clients\s*\?\s*a733_gpu_resources_init_clients\(',
            shared)
        del operations['now']
        table(RESOURCES, operations, owner=RESOURCES_NATIVE)
        table(GPERFORMANCE, operations, prefix='->manager->ops.', owner=RESOURCES_NATIVE)
        register(RESOURCES, '->ops.now(', [(SHARED, clock)])
        register(GPERFORMANCE, '->manager->ops.now(', [(SHARED, clock)])

    if 'a733_platform_locks_init' in installed:
        locks = provider_table(root, read(LOCKS), r'\(struct a733_gpu_resource_locks\)\{([^}]+),\s*p\}',
                               'a733_gpu_resource_locks', 'a733_gpu_resources_native')
        for receiver in (GPLATFORM_NATIVE, RESOURCES_NATIVE):
            table(receiver, locks, prefix='->locks.', owner=LOCKS)
    if not worker:
        return callbacks

    linked = GPU['linked_registrations'](image, files)
    if not {'a733_gpu_backend_bind', 'pvr_gpu_service_init'} <= linked.keys():
        raise ValueError('The GPU worker must use the verified native backend and service')
    backend = read(BACKEND)
    service = read(SERVICE)

    def from_backend(name, member, header=None, *, optional=None):
        record = name + '_ops'
        return provider_table(root, backend, rf'c->{re.escape(member)}\s*=\s*\(struct {record}\)\{{([^}}]+)\}}',
                              record, header, optional=optional)

    start = from_backend('pvr_gpu_start', 'start')
    stop = from_backend('pvr_gpu_stop', 'stop', optional={'external->isolate ? NULL : isolate_poll': 'isolate_poll'})
    control = from_backend('pvr_gpu_control', 'control')
    performance = from_backend('pvr_gpu_clock', 'performance_clock')
    free_list = from_backend('pvr_free_list', 'free_lists.ops')
    power = from_backend('pvr_gpu_service_enable', 'power', 'pvr_gpu_service')
    irq = from_backend('pvr_gpu_service_irq', 'irq', 'pvr_gpu_service')
    for record, fields in (('pvr_gpu_start', start), ('pvr_gpu_stop', stop),
                           ('pvr_gpu_control', control), ('pvr_gpu_clock', performance),
                           ('pvr_free_list', free_list)):
        table(f'drivers/gpu/{record}.c', fields)
    table(SERVICE, power, prefix='->power.')
    table(SERVICE, power, prefix='->config.power.')
    table(SERVICE, irq, prefix='->config.irq.')

    # The service copies these native records and replaces their clock and event
    # handlers before passing them to the driver constructors.
    for record, position in (('pvr_gpu_start', 'start_ops'), ('pvr_gpu_stop', 'ops'), ('pvr_gpu_control', 'ops')):
        clocks = set(re.findall(rf'struct {record}_ops {position}\s*=[^;]+;\s*{position}\.now\s*=\s*(\w+)\s*;',
                                service))
        if len(clocks) != 1:
            raise ValueError(f'Expected one native clock for {record}')
        register(f'drivers/gpu/{record}.c', '->ops.now(', [(SERVICE, next(iter(clocks)))])
    event = GPU['one_match'](r'\bops\.event\s*=\s*(\w+)\s*;', service)
    ack = GPU['one_match'](r'\bops\.write32\s*=\s*(\w+)\s*;', service)
    register('drivers/gpu/pvr_gpu_control.c', '->ops.event(', [(SERVICE, event)])
    register('drivers/gpu/pvr_gpu_control.c', '->ops.write32(', [(BACKEND, control['write32']), (SERVICE, ack)])

    flush = provider_table(root, service, r'struct pvr_gpu_flush_ops ops\s*=\s*\{([^}]+)\}', 'pvr_gpu_flush_ops')
    table('drivers/gpu/pvr_gpu_flush.c', flush, owner=SERVICE)
    job = provider_table(root, read(COMPUTE), r'struct pvr_compute_job_ops ops\s*=\s*\{([^}]+)\}', 'pvr_compute_job_ops')
    table('drivers/gpu/pvr_compute_job.c', job, owner=COMPUTE)
    memory = provider_table(root, read(GRAPHICS), r'struct pvr_free_list_ops operations\s*=\s*\{([^}]+)\}',
                            'pvr_free_list_ops')
    GPU['one_match'](r'g->config.free_lists\s*=\s*\(struct pvr_gpu_service_free_list_config\)\{[^}]+\boperations\s*,',
                     read(GRAPHICS))
    # The graphics-memory constructors install the underlying list handlers.
    # The native compute and render queues use their own object leases. When
    # the graphics-memory constructors are absent, this callback record is empty.
    graphics_installer = {'a733_gpu_graphics_memory_rebuild', f'prepare@{Path(GRAPHICS).name}'}
    graphics_installer.update(name for name in image.names if name.startswith('a733_gpu_graphics_memory_prepare'))
    if not graphics_installer & image.names.keys():
        memory = dict.fromkeys(memory, 'NULL')
    table(BACKEND, memory, prefix='->free_list_ops.', owner=GRAPHICS)

    for field in ('enable', 'compute_mode', 'executed', 'performance_begin', 'performance_poll',
                  'performance_rate', 'next_wait', 'recovery_begin'):
        if field == 'recovery_begin':
            pattern = r'c->recovery_begin\s*=\s*external->recovery_limit\s*&&\s*!external->isolate\s*\?\s*(\w+)\s*:\s*NULL\s*;'
        else:
            pattern = rf'c->{field}\s*=\s*(\w+)\s*;'
        name = GPU['one_match'](pattern, backend)
        targets = [] if name == 'NULL' else [(BACKEND, name)]
        register(SERVICE, f'->config.{field}(', targets)
        register(SERVICE, f'->{field}(', targets)
        if field == 'compute_mode':
            register(COMPUTE, '->config.compute_mode(', targets)
        if field == 'executed':
            for file in ('drivers/gpu/pvr_gpu_control.c', 'drivers/gpu/pvr_gpu_flush.c'):
                register(file, '->executed(', targets)

    park = GPU['one_match'](r'gpu\.firmware\.config\.park\s*=\s*(\w+)\s*;', read(OS))
    register(SERVICE, '->config.park(', [(OS, park)])
    external = GPU['one_match'](r'struct a733_gpu_backend_external external\s*=\s*\{([^}]+)\}', read(OS))
    recovery = GPU['one_match'](r'\.recovery_limit\s*=\s*(\w+)', external)
    register(BACKEND, '->external.recovery_limit(', [(OS, recovery)])
    for field in ('isolate', 'event'):
        selected = re.findall(rf'\.{field}\s*=\s*(\w+)', external)
        if len(selected) > 1:
            raise ValueError(f'Multiple external GPU callbacks for {field}')
        register(BACKEND, f'->external.{field}(', [(OS, name) for name in selected if name != 'NULL'])

    lease, drop = GPU['one_match'](r'a733_gpu_queue_prepare\([^;]+,\s*(\w+)\s*,\s*(\w+)\s*\)', read(OS))
    register(QUEUE, '->lease_of(', [(OS, lease)])
    register(QUEUE, '->lease_drop(', [(OS, drop)])
    programs = [(file, GPU['one_match'](r'\.admit\s*=\s*(\w+)\s*\}', read(file)))
                for file in (QUEUE, COMPUTE_RESERVED)]
    register('drivers/gpu/pvr_compute_programs.c', '->admit(', programs)
    admit = GPU['one_match'](r'->job\.admit\s*=\s*(\w+)\s*;', read(COMPUTE_RESERVED))
    register(COMPUTE, '->job->admit(', [(COMPUTE_RESERVED, admit)])
    table(SERVICE, control, prefix='->config.control.')
    event_handlers = {name for initializer in re.findall(r'struct pvr_gpu_event_handlers \w+\s*=\s*\{([^}]+)\}', service)
                      for name in re.findall(r'\.\w+\s*=\s*(\w+)', initializer)}
    if not event_handlers:
        raise ValueError('The native GPU service has no event handlers')
    register('drivers/gpu/pvr_gpu_events.c', 'handler(s->context,', [(SERVICE, name) for name in sorted(event_handlers)])
    lookup = GPU['one_match'](r'->free_list_events\.lookup_free_list\s*=\s*(\w+)\s*;', service)
    register('drivers/gpu/pvr_gpu_events.c', '->lookup_free_list(', [('drivers/gpu/pvr_free_list.c', lookup)])

    # The OS uses the native platform, clock manager, PMIC bus and power-domain
    # adapters. The GPU platform supplies a separate delegated power record.
    power_ops = provider_table(root, read(GPLATFORM), r'struct a733_gpu_power_ops power_ops\s*=\s*\{([^}]+)\}',
                               'a733_gpu_power_ops')
    table(GPOWER, power_ops, owner=GPLATFORM)
    platform_ops = provider_table(root, read(GPLATFORM_NATIVE), r'\.operations\s*=\s*\{([^}]+)\}',
                                  'a733_gpu_platform_ops')
    for receiver in (GPLATFORM, GPERFORMANCE, BACKEND):
        prefix = '->power->ops.' if receiver == BACKEND else '->ops.'
        table(receiver, platform_ops, prefix=prefix, owner=GPLATFORM_NATIVE)
    domain_ops = provider_table(root, read(DOMAINS_NATIVE), r'\.operations\s*=\s*\{([^}]+)\}',
                                'a733_power_domain_ops', 'a733_power_domains')
    table(DOMAINS, domain_ops, owner=DOMAINS_NATIVE)
    register(DOMAIN_ROW, '->notify(', [(DOMAINS_NATIVE, domain_ops['notify'])])
    register(PMIC, '->kick(', [(DOMAINS_NATIVE, domain_ops['notify'])])
    bus = provider_table(root, read(PMIC_NATIVE), r'\(struct a733_pmic_ops\)\{([^}]+)\}', 'a733_pmic_ops')
    table(PMIC, bus, prefix='->pmic_bus_ops.', owner=PMIC_NATIVE)
    clock = GPU['one_match'](r'a733_clock_leases_init\(&n->clocks,\s*(\w+),', read(SHARED))
    rail_clock = GPU['one_match'](r'struct a733_rail_binding rb\s*=\s*\{[^,]+,[^,]+,[^,]+,\s*(\w+),', read(SHARED))
    register(CLOCKS, '->now(', [(SHARED, clock)])
    for receiver in (RAILS, PMIC_CONSUMER):
        register(receiver, '->binding.now(', [(SHARED, rail_clock)])
    return callbacks


def complete_gpu_worker_spec(image, spec, depths, *, root=ROOT):
    """Add targets installed by the linked GPU or shared resource constructors."""
    worker = 'worker@pvr_gpu_service.c' in image.names
    if not worker and 'a733_gpu_resources_native_init' not in image.names:
        return spec, depths(image, spec)
    mappings = spec.setdefault('indirect', {})
    selected = {RESOURCES, RESOURCES_NATIVE}
    sources = {SHARED, LOCKS}
    if worker:
        sources.update(file for providers in GPU['REGISTRATIONS'].values() for file in providers)
        sources.update((BACKEND, SERVICE, OS, COMPUTE, COMPUTE_RESERVED, QUEUE, GRAPHICS))
        selected.update(f'drivers/gpu/{name}.c' for name in FILES)
        selected.update({SERVICE, BACKEND, COMPUTE, QUEUE} | POWER_FILES)
    sources.update(selected)
    files = {file: (root / file).read_text().splitlines() for file in sorted(sources)}
    callbacks = None
    while True:
        report = depths(image, spec)
        resolved = False
        for error in dict.fromkeys(error for row in report.values() for error in row.get('errors', ())):
            call = GPU['CALL'].match(error)
            if call:
                caller, offset, filename, line_number = call.groups()
                file, line = GPU['source_at'](filename, int(line_number), files)
                if not file and DOMAIN_ROW in selected and filename == Path(DOMAIN_ROW).name:
                    file, line = DOMAIN_ROW, files[DOMAIN_ROW][int(line_number) - 1]
                if file not in selected:
                    continue
            else:
                # Clang can merge callback instructions after distinct C cases.
                merged = re.match(r'(.+)\+(0x[0-9a-f]+): unresolved blr ', error)
                if not merged:
                    continue
                caller, offset = merged.groups()
                file = {
                    'pvr_gpu_start_poll': 'drivers/gpu/pvr_gpu_start.c',
                    'update_reg@a733_gpu_platform_native.c': GPLATFORM_NATIVE,
                    'native_update@a733_gpu_resources_native.c': RESOURCES_NATIVE,
                }.get(caller)
                if file not in selected:
                    continue
                line = ''
            if callbacks is None:
                callbacks = registrations(image, root, files, worker=worker)
            fields = callbacks.get(file, {})
            providers = [names for expression, names in fields.items() if expression in line]
            if not line:
                providers = [names for expression, names in fields.items()
                             if caller == 'pvr_gpu_start_poll' or expression.startswith('->locks.register_')]
            if not providers or offset in mappings.setdefault(caller, {}):
                continue
            try:
                targets = sorted({label for names in providers for source, name in names
                                  for label in GPU['targets'](image, source, (name,))})
            except ValueError:
                # A provider not present in this composition cannot prove a call.
                continue
            mappings[caller][offset] = targets
            resolved = True
        if not resolved:
            return spec, report
