#!/usr/bin/env python3
"""Resolve the native NPU client, service, and controller stack calls."""

from pathlib import Path
import re

from capstone import CS_GRP_CALL, CS_GRP_JUMP
from capstone.arm64 import ARM64_OP_IMM, ARM64_OP_MEM, ARM64_OP_REG


ROOT = Path(__file__).resolve().parents[1]
CALL = re.compile(r'(.+)\+(0x[0-9a-f]+)(?: \(([^:()]+):(\d+)\))?: unresolved (?:br|blr) ')
LOCATION = re.compile(r' \(([^:()]+):(\d+)\)')
CLIENT = 'apps/os/npu-client.c'
QUEUE = 'apps/os/npu-queue.c'
APP = 'runtime/npu_app.c'
APP_QUEUE = 'runtime/npu_app_queue.c'
CONTROLLER = 'drivers/npu/a733_npu_controller.c'
SERVICE = 'drivers/npu/npu_service.c'
RUNTIME = 'drivers/npu/a733_npu_runtime.c'
OS_NPU = 'apps/os/npu.c'
STARTUP = 'drivers/npu/a733_npu_startup.c'
STARTUP_INIT = 'a733_npu_startup_init'
PLL_WAIT = 'pll_wait@a733_npu_startup.c'
IRQ = 'platform/a733/npu_irq.c'
OBSERVER = 'apps/os/npu-observe.c'
NATIVE = 'platform/a733/npu_native.c'
MEMORY = 'drivers/npu/a733_npu_memory.c'
RUNTIME_QUEUE = 'drivers/npu/npu_runtime_queue.c'
POOL = 'include/npu_pool.h'
START = 'apps/os/start.c'
OBSERVE_APPLICATION = 'apps/cpu-npu-concurrency/main.c'

REGISTRATIONS = {
    'ss_npu_service_bind': (CLIENT,),
    'ss_npu_service_bind_fault': (CLIENT,),
    'ss_npu_service_bind_register': (CLIENT,),
    'ss_npu_service_bind_register_refusal': (CLIENT,),
    'ss_npu_service_bind_event': (OS_NPU,),
    'ss_npu_queue_service_bind': (QUEUE,),
    'npu_service_init_deferred': (RUNTIME,),
    'npu_service_init': (),
    'npu_service_runtime': (RUNTIME,),
    'npu_service_bind_irq': (RUNTIME,),
    'npu_runtime_bind_irq': (IRQ,),
    'npu_service_restart_enable': (RUNTIME,),
    'npu_runtime_restart_enable': (OS_NPU,),
    'npu_service_observe': (OBSERVER,),
    'a733_npu_open': (SERVICE, CONTROLLER),
    'a733_npu_memory_init': (NATIVE,),
    'a733_npu_native_init': (RUNTIME,),
    'npu_runtime_prepare': (OS_NPU,),
    'npu_runtime_queue_power_start': (QUEUE,),
    'ss_npu_observe': (OBSERVE_APPLICATION,),
    STARTUP_INIT: (OS_NPU,),
    PLL_WAIT: (STARTUP,),
}


def source_file(filename, path):
    return filename == Path(path).name or filename.endswith(path)


def registration_sites(image):
    """Reject any linked provider besides the constructors used by the OS."""
    constructors = {image.target(name): name for name in REGISTRATIONS if name in image.names}
    observed = {}
    for function in image.functions.values():
        for instruction in image.instructions(function):
            if CS_GRP_CALL not in instruction.groups and CS_GRP_JUMP not in instruction.groups:
                continue
            operand = instruction.operands[-1]
            constructor = constructors.get(operand.imm) if operand.type == ARM64_OP_IMM else None
            if not constructor:
                continue
            match = LOCATION.fullmatch(image.location(instruction.address))
            source = next((path for path in REGISTRATIONS[constructor] if match and source_file(match[1], path)), None)
            if not source:
                raise ValueError(f'Unknown NPU provider at {image.site(function.address, instruction.address)}')
            observed.setdefault(constructor, set()).add((source, int(match[2])))
    return observed


def unique(source, pattern):
    matches = re.findall(pattern, source)
    if len(matches) != 1:
        raise ValueError(f'Expected one NPU registration for {pattern}')
    return matches[0]


def positional(source, record, name):
    body = unique(source, rf'\bstruct {record}\s+{name}\s*=\s*\{{([^}}]+)\}};')
    return tuple(name.strip() for name in re.split(r',\s*(?![^()]*\))', body))


def linked(image, path, name):
    local = f'{name}@{Path(path).name}'
    return image.label(image.target(local if local in image.names else name))


def startup_callbacks(image, root, observed):
    ops, pll = {}, {}
    if STARTUP_INIT in observed:
        for file, line in observed[STARTUP_INIT]:
            # The driver's initializer copies a caller-supplied ops table if
            # present. Every linked OS initializer must choose the native one.
            unique((root / file).read_text().splitlines()[line - 1],
                   r'\ba733_npu_startup_init\((?:[^,]+,){3}\s*NULL\s*,\s*NULL\s*\)')
        source = (root / STARTUP).read_text()
        registers, rest = unique(source, r'\bstruct a733_npu_startup_ops native\s*=\s*\{\{([^}]+)\},([^}]+)\};')
        fields = ('registers.read', 'registers.write', 'now', 'spin_us', 'enter', 'leave', 'retain', 'wake')
        ops = {field: [linked(image, STARTUP, name.strip())] for field, name in
               zip(fields, (registers + ',' + rest).split(','), strict=True)}
    for file, line in observed.get(PLL_WAIT, ()):
        # Read only the compiled calls to pll_wait. A retune may inline the
        # loop and leave no out-of-line registration in this image.
        names = unique((root / file).read_text().splitlines()[line - 1],
                       r'\bpll_wait\(\s*(\w+)\s*,\s*(\w+)\s*,')
        for field, name in zip(('read', 'now'), names, strict=True):
            pll.setdefault(field, set()).add(linked(image, STARTUP, name))
    return ops, pll


def callbacks(image, root, observed):
    client = (root / CLIENT).read_text()
    fields = ('run', 'close', 'models', 'count', 'info')
    backend = dict(zip(fields, positional(client, 'ss_npu_backend', 'backend'), strict=True))
    mailbox = {field: [linked(image, CLIENT, backend[field])] for field in ('run', 'close', 'info')
               if 'ss_npu_service_bind' in observed}
    for field, installer in (('describe_fault', 'fault'), ('register_graph', 'register'),
                             ('register_refusal', 'register_refusal')):
        name = f'ss_npu_service_bind_{installer}'
        mailbox[field] = [linked(image, CLIENT, unique(client, rf'\b{name}\(\s*(\w+)\s*\)'))] if name in observed else []
    install_notify = 'ss_npu_service_bind_event'
    mailbox['notify'] = [linked(image, OS_NPU, unique((root / OS_NPU).read_text(),
                         rf'\b{install_notify}\(\s*(\w+)\s*,'))] if install_notify in observed else []

    queue = {}
    if 'ss_npu_queue_service_bind' in observed:
        header = (root / 'include/sunstone_npu_queue_service.h').read_text()
        body = unique(header, r'\bstruct ss_npu_queue_backend\s*\{([^}]+)\};')
        fields = re.findall(r'\(\*(\w+)\)', body)
        names = positional((root / QUEUE).read_text(), 'ss_npu_queue_backend', 'b')
        queue = {field: [linked(image, QUEUE, name)] for field, name in zip(fields, names, strict=True)}

    if 'npu_service_init_deferred' in observed:
        image.immutable_table('operations@a733_npu_runtime.c')
    if 'npu_runtime_bind_irq' in observed:
        image.immutable_table('ops@npu-irq.c')
    runtime, service = {}, {}
    if 'npu_service_runtime' in observed:
        runtime_source = (root / RUNTIME).read_text()
        names = positional(runtime_source, 'npu_service_runtime', 'hooks')
        runtime = {field: [linked(image, RUNTIME, name)] for field, name in
                   zip(('request', 'step', 'finished', 'closed'), names[:4], strict=True)}
        service['loop'] = [linked(image, SERVICE, unique((root / SERVICE).read_text(), r'\bstate\.loop\s*=\s*(\w+)\s*;'))]
    else:
        service['loop'] = []
    restart = 'npu_runtime_restart_enable'
    service['restart_irq'] = [linked(image, 'apps/os/npu-irq.c', unique((root / OS_NPU).read_text(),
                             rf'\b{restart}\(\s*&RT,\s*(\w+)\s*\)'))] if restart in observed else []
    service['restart_ready'] = [linked(image, RUNTIME, unique((root / RUNTIME).read_text(),
                               r'\bnpu_service_restart_enable\([^,]+,\s*irq,\s*(\w+)\s*\)'))] if restart in observed else []
    # The observer adapter binds only after a linked application installs a
    # callback. The package data cannot install code into this native image.
    if 'ss_npu_observe' not in image.names:
        service['observe'] = []
    elif 'npu_service_observe' in observed:
        service['observe'] = [linked(image, OBSERVER, unique((root / OBSERVER).read_text(),
                              r'\bnpu_service_observe\([^,]+,\s*(\w+)\s*,'))]
    service['prepared'] = [linked(image, RUNTIME, positional((root / RUNTIME).read_text(),
                           'npu_service_activation', 'activation')[1])] if 'npu_service_init_deferred' in observed else []
    native = {}
    if 'a733_npu_memory_init' in observed:
        names = positional((root / NATIVE).read_text(), 'a733_npu_memory_ops', 'ops')
        native['memory'] = {field: [linked(image, NATIVE, name)] for field, name in
                            zip(('translate', 'cache', 'barrier'), names, strict=True)}
    if 'npu_runtime_prepare' in observed:
        source = (root / OS_NPU).read_text()
        name = unique(source, r'\.register_physical=[^,]+,\s*\.fatal\s*=\s*(\w+)\s*,')
        native['fatal'] = [linked(image, OS_NPU, name)]
        native['meta'] = {field: [linked(image, OS_NPU, unique(source, rf'\bmeta_state\.meta\.{field}\s*=\s*(\w+)\s*;'))]
                          for field in ('allocate', 'release')}
    if 'npu_runtime_queue_power_start' in observed:
        quiet = unique((root / QUEUE).read_text(), r'\.quiet\s*=\s*(\w+)')
        native['quiet'] = [linked(image, 'apps/os/npu-irq.c', quiet)]
    if 'ss_npu_observe' in observed:
        name = unique((root / OBSERVE_APPLICATION).read_text(), r'\bss_npu_observe\(\s*(\w+)\s*,')
        native['observe'] = [linked(image, OBSERVE_APPLICATION, name)]
    native['startup'], native['pll_wait'] = startup_callbacks(image, root, observed)
    return mailbox, queue, runtime, service, native


def field_targets(line, pattern, entries):
    fields = set(re.findall(pattern, line))
    if fields and fields <= entries.keys():
        return sorted({target for field in fields for target in entries[field]})
    return None


def table_targets(line, pattern, table):
    fields = set(re.findall(pattern, line))
    if fields:
        return [{'table': table, 'field': field} for field in sorted(fields)]
    return None


def source_targets(caller, file, line, observed, providers):
    mailbox, queue, runtime, service, native = providers
    if file == APP:
        return field_targets(line, r'\bbox\.(?:backend\.)?(\w+)\s*\(', mailbox)
    if file == APP_QUEUE:
        return field_targets(line, r'\bq->backend\.(\w+)\s*\(', queue)
    if file in (CONTROLLER, SERVICE, OBSERVER) and 'npu_service_init_deferred' in observed:
        targets = table_targets(line, r'(?:\w+->ops\.|\bops->)(\w+)\s*\(', 'operations@a733_npu_runtime.c')
        if targets:
            return targets
    if file == SERVICE:
        if 'call(s->irq_cookie)' in line and 'npu_runtime_bind_irq' in observed:
            # The wrapper accepts only the three slots in s->irq_ops.
            return [{'table': 'ops@npu-irq.c', 'field': field} for field in ('mask', 'rearm', 'stop')]
        return (field_targets(line, r'\b\w+->(?:runtime->)?hooks\.(\w+)\s*\(', runtime) or
                field_targets(line, r'\bs->(?:(?:runtime->|activation\.))?(\w+)\s*\(', service))
    if file == MEMORY:
        return field_targets(line, r'\bm->ops\.(\w+)\s*\(', native.get('memory', {}))
    if file == STARTUP:
        if caller == PLL_WAIT:
            targets = field_targets(line, r'\b(read|now)\s*\(\s*cookie\s*,', native['pll_wait'])
            if targets is not None:
                return targets
        return field_targets(line, r'->ops\.((?:registers\.)?\w+)\s*\(', native['startup'])
    if file == NATIVE and 'n->fatal(' in line:
        return native.get('fatal')
    if file == POOL and caller == 'npu_runtime_register':
        return field_targets(line, r'\bm->(allocate|release)\s*\(', native.get('meta', {}))
    if file == RUNTIME_QUEUE:
        if 'npu_runtime_bind_irq' in observed:
            targets = table_targets(line, r'(?:\.|->)irq_ops\.(\w+)\s*\(', 'ops@npu-irq.c')
            if targets:
                return targets
        if 'config->quiet(' in line:
            return native.get('quiet')
    if file == START and 'os_applications[i].task_privileged(' in line:
        return [{'table': 'os_applications', 'field': 'task_privileged', 'array': True}]
    if file == OBSERVER and re.search(r'\bcallback\s*\(', line):
        return native.get('observe')
    return None


def callback_load(image, function, offset):
    """Recover the field displacement when Clang merged equivalent loads."""
    instructions = list(image.instructions(function))
    index = next(i for i, instruction in enumerate(instructions) if instruction.address == function.address + offset)
    register = instructions[index].operands[-1].reg
    for instruction in reversed(instructions[:index]):
        if CS_GRP_CALL in instruction.groups or CS_GRP_JUMP in instruction.groups:
            break
        if register not in instruction.regs_access()[1]:
            continue
        operands = instruction.operands
        if (instruction.mnemonic == 'ldr' and len(operands) == 2 and operands[0].type == ARM64_OP_REG and
                operands[1].type == ARM64_OP_MEM and operands[0].reg == register and
                not operands[1].mem.index and not instruction.writeback):
            return operands[1].mem.disp
        break
    return None


def complete_npu_spec(image, spec, depths, *, root=ROOT):
    """Resolve reachable NPU indirections from linked native registrations."""
    files = {file: (root / file).read_text().splitlines() for file in
             (APP, APP_QUEUE, CONTROLLER, SERVICE, OBSERVER, NATIVE, MEMORY, RUNTIME_QUEUE, POOL, START, STARTUP)}
    providers = None
    mappings = spec.setdefault('indirect', {})
    while True:
        report = depths(image, spec)
        pending = {}
        for error in dict.fromkeys(e for entry in report.values() for e in entry.get('errors', ())):
            match = CALL.match(error)
            if not match:
                continue
            caller, offset, filename, number = match.groups()
            file = next((p for p in files if filename and source_file(filename, p)), None)
            merged = {'sample@npu-observe.c', 'ss_npu_queue_service_step'}
            if file is None and not (filename is None and caller in merged):
                continue
            if providers is None:
                observed = registration_sites(image)
                providers = callbacks(image, root, observed)
            if file and 0 < int(number) <= len(files[file]):
                targets = source_targets(caller, file, files[file][int(number) - 1], observed, providers)
                if targets is not None:
                    pending.setdefault(caller, {})[offset] = targets
            elif not filename and caller == 'sample@npu-observe.c':
                function = image.functions[image.target(caller)]
                jump = next(i for i in image.instructions(function) if i.address == function.address + int(offset, 0))
                if jump.mnemonic == 'br' and 'observe' in providers[-1]:
                    pending.setdefault(caller, {})[offset] = providers[-1]['observe']
            elif not filename:
                # Every indirect call in this function is to a member of the
                # same q->backend. Its field offset also identifies a merged
                # call whose DWARF line was discarded by the compiler.
                function = image.functions[image.target(caller)]
                field = callback_load(image, function, int(offset, 0))
                annotated = {**mappings.get(caller, {}), **pending.get(caller, {})}
                matches = {tuple(targets) for site, targets in annotated.items() if field is not None and
                           callback_load(image, function, int(site, 0)) == field}
                if len(matches) == 1:
                    pending.setdefault(caller, {})[offset] = list(matches.pop())
        if not pending:
            return spec, report
        for caller, entries in pending.items():
            mappings.setdefault(caller, {}).update(entries)
