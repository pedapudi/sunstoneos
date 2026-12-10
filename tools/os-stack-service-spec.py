#!/usr/bin/env python3
"""Resolve native service callbacks installed before task execution."""

from collections import defaultdict
from pathlib import Path
import re

from capstone import CS_GRP_CALL, CS_GRP_JUMP
from capstone.arm64 import ARM64_OP_IMM, ARM64_OP_REG


ROOT = Path(__file__).resolve().parents[1]
CALL = re.compile(r'(.+)\+(0x[0-9a-f]+) \(([^:()]+):(\d+)\): unresolved (?:br|blr) ')
LOCATION = re.compile(r' \(([^:()]+):(\d+)\)')
LOCKS = 'platform/a733/shared_locks.c'
QUIESCE = 'apps/os/quiesce.c'
SOCKRING = 'network/sockring.c'
NET = 'network/net.c'
RETURN = 'apps/os/cpu-return.c'
LARGE_LOAD = 'apps/os/large_load.c'
LARGE_SD = 'apps/os/large_sd.c'
SD_OWNER = 'apps/os/sd_owner.c'
FAT32 = 'drivers/storage/fat32_ro.c'
PINS = 'drivers/pinctrl/a733_pins.c'
NATIVE_PINS = 'drivers/pinctrl/a733_pins_native.c'
CLOCK_LEASES = 'drivers/clock/a733_clock_leases.c'
NATIVE_USB = 'platform/a733/native_usb.c'
NATIVE_TYPEC = 'platform/a733/typec_native.c'
RTC = 'drivers/rtc/a733_rtc.c'

REGISTRATIONS = {
    'os_quiesce_register': r'\bos_quiesce_register\(\s*&(\w+)\s*\)',
    'os_quiesce_step': r'\bos_quiesce_step\(\s*(\w+)\s*\)',
    'os_quiesce_note_faults': r'\bos_quiesce_note_faults\(\s*(\w+)\s*\)',
    'a733_platform_locks_init': r'\ba733_platform_locks_init\([^,]+,\s*(\w+)\s*,',
    'ss_sock_attach': r'\bss_sock_attach\((?:[^,]*,){4}\s*(\w+)\s*,',
    'net_create': r'\bnet_create\(\s*&(\w+)\s*,',
    'a733_clock_leases_init': r'\ba733_clock_leases_init\([^,]+,\s*(\w+)\s*,',
    'a733_pins_init_banks': r'\ba733_pins_init_banks\([^,]+,\s*&([\w.>\-]+)\.operations\s*,\s*&\1\s*,',
    'a733_pins_native_init': r'\ba733_pins_native_init\([^,]+,\s*&(\w+)\s*\)',
    'a733_native_usb_init': r'\ba733_native_usb_init\([^,]+,[^,]+,\s*(\w+)\s*,',
    **dict.fromkeys(('a733_rtc_open', 'a733_rtc_open_rc', 'a733_rtc_open_readonly', 'a733_rtc_quiet_alarm'),
                     r'\ba733_rtc_\w+\([^,]+,\s*&(\w+)\s*,'),
    'a733_rtc_select_crystal': r'\ba733_rtc_select_crystal\([^,]+,\s*(\w+)\s*,',
    'a733_rtc_set_time': r'\ba733_rtc_set_time\((?:[^,]+,){3}\s*(\w+)\s*\)',
}


def path_of(root, filename, *, image_build=None):
    path = Path(filename)
    if path.parts[0] == 'src':
        path = Path(*path.parts[1:])
    elif image_build is not None and path.parts[0] == 'build':
        return image_build.joinpath(*path.parts[1:])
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
            path = path_of(root, match[1], image_build=image.path.parent) if match else None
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


def pin_callbacks(image, root, direct):
    """Find the operations and locks installed in the native pin controller."""
    operations = ('enter', 'leave', 'now', 'read', 'write')
    pin_fields = {}
    if direct['a733_pins_init_banks']:
        source = (root / NATIVE_PINS).read_text()
        match = re.search(r'n->operations\s*=\s*\(struct a733_pins_operations\)\{([^}]+)\}', source)
        names = [name.strip() for name in match[1].split(',')] if match else []
        if len(names) != len(operations):
            raise ValueError('Native pin operations have changed')
        pin_fields = {rf'->operations\.{field}\s*\(': {label(image, name, Path(NATIVE_PINS))}
                      for field, name in zip(operations, names)}
    locks = {field: set() for field in operations[:3]}
    for path, registration in direct['a733_pins_native_init']:
        source = path.read_text()
        match = re.search(rf'\bstruct a733_pins_locks\s+{registration}\s*=\s*\{{([^}}]+)\}}', source)
        names = [name.strip() for name in match[1].split(',')] if match else []
        if len(names) != len(locks) + 1:
            raise ValueError(f'{path}: unrecognised pin lock registration')
        for field, name in zip(locks, names):
            locks[field].add(label(image, name, path))
    source = (root / RETURN).read_text()
    locks['now'].update(label(image, name, Path(RETURN)) for name in re.findall(
        r'providers\.shared\.pin_native\.locks\.now\s*=\s*(\w+)\s*;', source) if name in image.names)
    return {
        PINS: pin_fields,
        NATIVE_PINS: {rf'->locks\.{field}\s*\(': targets for field, targets in locks.items() if targets},
    }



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
    rtc = {name: set() for name in ('now_us', 'read', 'write')}
    for constructor in ('a733_rtc_open', 'a733_rtc_open_rc', 'a733_rtc_open_readonly', 'a733_rtc_quiet_alarm'):
        for path, registration in direct[constructor]:
            source = path.read_text()
            initializers = re.findall(rf'\bstruct a733_rtc_ops\s+{registration}\s*=\s*\{{([^}}]+)\}}', source)
            names = {tuple(name.strip() for name in initializer.split(',')) for initializer in initializers}
            if not names or any(len(row) != len(rtc) for row in names):
                raise ValueError(f'{path}: unrecognised RTC operation registration')
            for row in names:
                for field, name in zip(rtc, row):
                    if name != 'NULL':
                        rtc[field].add(label(image, name, path))
    rtc_pause = {label(image, name, path) for function in ('a733_rtc_select_crystal', 'a733_rtc_set_time')
                 for path, name in direct[function]}
    return {
        **pin_callbacks(image, root, direct),
        CLOCK_LEASES: {r'\bm->now\s*\(': {label(image, name, path)
                                             for path, name in direct['a733_clock_leases_init']}},
        RTC: {**{rf'->ops\.{field}\s*\(': targets for field, targets in rtc.items()}, r'\bpause\s*\(': rtc_pause},
        NATIVE_USB: {r'->live\s*\(': {label(image, name, path) for path, name in direct['a733_native_usb_init']}},
        QUIESCE: {r'\bp->step\s*\(': quiesce['step'], r'\bp->expired\s*\(': quiesce['expired'],
                  r'\bnote\s*\(': quiesce['note']},
        LOCKS: {r'\bp->now\s*\(': lock_now, r'\bp->deadline\s*\(': lock_deadline},
        NATIVE_TYPEC: {r'\blocks->now\s*\(': lock_now, r'\blocks->deadline\s*\(': lock_deadline},
        SOCKRING: {r'\bs->kernel_call\s*\(': sockets},
        NET: {r'\b\w+->env\.wake_task\s*\(': wakes},
    }


def storage_callbacks(image, root):
    """Find the loader's linked card provider and the sink it passes to FAT32."""
    loader = (root / LARGE_LOAD).read_text()
    sink = re.findall(r'struct fat32_sink sink\s*=\s*\{\s*NULL,\s*(\w+)\s*\}', loader)
    if len(sink) != 1 or 'struct fat32_device dev = d->sync;' not in loader:
        return {}
    provider = image.functions[image.target('os_large_device')]
    origin = LOCATION.fullmatch(image.location(provider.address))
    file = Path(provider.file or (origin[1] if origin else '')).name
    instructions = [(insn.mnemonic, insn.op_str) for insn in image.instructions(provider)]
    if instructions == [('mov', 'x0, xzr'), ('ret', '')]:
        # With a null provider, the loader cannot enter a card path.
        read, submit, poll = [], [], []
    else:
        file = next((candidate for candidate in (LARGE_SD, SD_OWNER) if Path(candidate).name == file), None)
        if not file:
            return {}
        source = (root / file).read_text()
        registration = re.findall(
            r'\(struct os_large_device\)\s*\{\s*\{\s*NULL,\s*(\w+),[^}]+\},'
            r'\s*\{\s*NULL,\s*(\w+),\s*(\w+)\s*\}', source)
        if len(registration) != 1:
            return {}
        read, submit, poll = ([label(image, function, Path(file))] for function in registration[0])

    # Only the loader may forward these bindings to the linked FAT32 library.
    library = {image.target(name) for name in ('fat32_mount', 'fat32_stream') if name in image.names}
    for function in image.functions.values():
        if Path(function.file).name == Path(LARGE_LOAD).name or Path(function.file).name == Path(FAT32).name:
            continue
        for instruction in image.instructions(function):
            if CS_GRP_CALL in instruction.groups or CS_GRP_JUMP in instruction.groups:
                operand = instruction.operands[-1]
                if operand.type == ARM64_OP_IMM and operand.imm in library:
                    return {}
    consume = [label(image, sink[0], Path(LARGE_LOAD))]
    return {
        LARGE_LOAD: {r'->sync\.read\(': read, r'->async\.submit\(': submit, r'->async\.poll\(': poll,
                     r'->consume\(': consume},
        FAT32: {r'->device\.read\(': read, r'\ba->submit\(': submit, r'\ba->poll\(': poll, r'->consume\(': consume},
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
    sources = (LOCKS, QUIESCE, SOCKRING, NET, LARGE_LOAD, FAT32,
               PINS, NATIVE_PINS, CLOCK_LEASES, NATIVE_USB, NATIVE_TYPEC, RTC)
    files = {source: (root / source).read_text().splitlines() for source in sources}
    callbacks = None
    storage = None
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
            if filename in (LARGE_LOAD, FAT32):
                if storage is None:
                    storage = storage_callbacks(image, root)
                registrations = storage.get(filename, {})
            else:
                if callbacks is None:
                    callbacks = service_callbacks(image, root)
                registrations = callbacks[filename]
            for field, targets in registrations.items():
                if re.search(field, lines[lineno - 1]) and offset not in mappings.setdefault(caller, {}):
                    mappings[caller][offset] = sorted(targets)
                    resolved = True
        if not resolved:
            return spec, report


def suspend_command(image, caller, site, command):
    """Verify the linked suspend wrapper passes SS_K_SUSPEND in AAPCS64 w1."""
    wrapper = image.functions[caller]
    if wrapper.name != 'vTaskSuspend':
        return False
    argument = None
    for instruction in image.instructions(wrapper):
        if instruction.address == site:
            return argument == command
        if CS_GRP_CALL in instruction.groups or CS_GRP_JUMP in instruction.groups:
            return False
        if not any(instruction.reg_name(reg) in ('w1', 'x1') for reg in instruction.regs_access()[1]):
            continue
        operands = instruction.operands
        if instruction.mnemonic != 'mov' or len(operands) != 2 or operands[0].type != ARM64_OP_REG:
            return False
        argument = operands[1].imm if operands[1].type == ARM64_OP_IMM else None
    return False


def service_bounds(image, graph, *, root=ROOT):
    """Exclude deletion waits for a task with no command or only suspend."""
    scheduler = (root / 'kernel/scheduler/freertos.c').read_text()
    names = re.search(r'enum ssKernelCommand\s*\{([^}]+)\}', scheduler)
    if not names:
        return {}
    fields = [field.strip() for field in names[1].split(',')]
    if 'SS_K_SUSPEND' not in fields or not all(re.fullmatch(r'SS_K_\w+', field) for field in fields):
        return {}
    commands = [(caller, site) for caller, edges in graph.items() for target, site in edges
                if image.functions[target].name == 'ssKernelCommand']
    command_name = 'ssKernelCommand@tasks.c'
    if command_name not in image.names:
        return {}
    command = image.functions[image.target(command_name)]
    if command.address in graph and (not commands or any(
            not suspend_command(image, caller, site, fields.index('SS_K_SUSPEND'))
            for caller, site in commands)):
        return {}

    source = scheduler.splitlines()
    producer = 'cpu->command_delete[slot] |= command == SS_K_DELETE;'
    detach = 'if (cpu->command_delete[slot]) batch->deletion[w] |= bit;'
    clear = 'cpu->command_delete[slot] = false;'
    deletion_writes = [line.strip() for line in source if '->command_delete[' in line]
    waits = [(index, line.strip()) for index, line in enumerate(source, 1)
             if line.strip().endswith('ssKernelWaitCleanup(slot, incarnation);')]
    if deletion_writes != [producer, detach, clear, clear] or len(waits) != 2:
        return {}
    (direct, direct_wait), (_, batch_wait) = waits
    if (source[direct - 2].strip() != 'if (!from_isr && changed && command == SS_K_DELETE)' or
            direct_wait != 'ssKernelWaitCleanup(slot, incarnation);' or
            batch_wait != 'if (deletion) ssKernelWaitCleanup(slot, incarnation);'):
        return {}
    if 'bool deletion = (batch->deletion[w] & bit) != 0;' not in scheduler:
        return {}
    cleanup_body = re.search(r'static void ssKernelWaitCleanup\([^\n]+\)\n\{[^}]+', scheduler)
    cleanup_call = re.search(r'\bssKernelCleanup\(\);', cleanup_body[0]) if cleanup_body else None
    if not cleanup_call:
        return {}
    cleanup = scheduler.count('\n', 0, cleanup_body.start() + cleanup_call.start()) + 1

    # Reject an inlined producer outside the checked command wrapper.
    producer_line = next(index for index, line in enumerate(source, 1) if line.strip() == producer)
    image.location(command.address)
    producer_extents = [(start, end) for start, end, filename, line in image.source
                        if Path(filename).name == 'freertos.c' and line == producer_line]
    if not producer_extents or any(start < command.address or end > command.address + command.size
                                   for start, end in producer_extents):
        return {}

    # The direct wait is conditional on the command kind. The deferred wait
    # consumes deletion bits created by the task in its own compatibility
    # section. The scheduler detaches these into its batch before allowing a
    # context switch. ISR commands cannot issue a task deletion.
    result = {}
    for caller, edges in graph.items():
        function = image.functions[caller]
        for target, site in edges:
            callee = image.functions[target]
            expected = {('ssKernelCommand', 'ssKernelWaitCleanup'): direct,
                        ('ssKernelCommandsFinish', 'ssKernelCleanup'): cleanup}.get((function.name, callee.name))
            location = LOCATION.fullmatch(image.location(site)) if expected is not None else None
            if location and Path(location[1]).name == 'freertos.c' and int(location[2]) == expected:
                result.setdefault(function.label(), {})[hex(site - caller)] = {
                    'target': callee.label(), 'max_active': 0,
                }
    return result
