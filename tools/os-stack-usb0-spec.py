#!/usr/bin/env python3
"""Resolve USB0 stack calls from the native registration and TinyUSB tables."""

import hashlib
import json
from functools import lru_cache
from pathlib import Path
import re
import struct

from capstone import CS_GRP_CALL, CS_GRP_JUMP
from capstone.arm64 import ARM64_OP_IMM, ARM64_OP_MEM, ARM64_OP_REG, ARM64_REG_SP, ARM64_REG_X1
from elftools.elf.elffile import ELFFile


ROOT = Path(__file__).resolve().parents[1]
SOURCE_CACHE = Path.home() / '.cache/sunstoneos/sources'
PLATFORM = 'drivers/usb/a733_usb_platform.c'
NATIVE = 'platform/a733/native_usb.c'
USBD = 'src/device/usbd.c'
OSAL = 'src/osal/osal_none.h'
DCD = 'src/device/dcd.h'
CALL = re.compile(r'(.+)\+(0x[0-9a-f]+) \(([^:()]+):(\d+)\): unresolved (?:br|blr) ')
LOCATION = re.compile(r' \(([^:()]+):(\d+)\)')


def pinned_source(lock, cache, path):
    source = (cache / lock['directory'] / path).read_bytes()
    if hashlib.sha256(source).hexdigest() != lock['files'][path]:
        raise ValueError(f'TinyUSB {path}: source differs from the pinned input')
    return source.decode()


def linked_references(image, name):
    target = image.target(name)
    pointer = struct.pack('<Q', target)
    address_taken = any(pointer in data for _, data in image.sections.values())
    callers = []
    for function in image.functions.values():
        instructions = list(image.instructions(function))
        registers = {op.operands[0].reg for op in instructions if op.mnemonic == 'adrp'
                     and op.operands[1].imm == target & ~0xfff}
        for index, instruction in enumerate(instructions):
            operands = instruction.operands
            if instruction.mnemonic == 'adr' and operands[1].imm == target:
                address_taken = True
            if (instruction.mnemonic == 'add' and len(operands) == 3 and operands[1].type == ARM64_OP_REG and
                    operands[1].reg in registers and operands[2].type == ARM64_OP_IMM and
                    operands[2].imm == target & 0xfff and not operands[2].shift.value):
                address_taken = True
            if CS_GRP_CALL not in instruction.groups and CS_GRP_JUMP not in instruction.groups:
                continue
            operand = operands[-1]
            if operand.type == ARM64_OP_IMM and operand.imm == target:
                callers.append((function, instructions, index))
    return callers, address_taken


def sole_caller(image, target, caller):
    if target not in image.names:
        return None
    calls, address_taken = linked_references(image, target)
    if len(calls) == 1 and not address_taken and image.label(calls[0][0].address) == caller:
        _, instructions, index = calls[0]
        return instructions, index
    return None


def platform_operations(image, root):
    registration = (root / NATIVE).read_text()
    table = re.search(r'struct a733_usb_platform_ops ops\s*=\s*\{([\w,\s]+)\};', registration)
    header = (root / 'include/a733_usb_platform.h').read_text()
    record = re.search(r'struct a733_usb_platform_ops\s*\{([^}]+)\};', header)
    if not table or not record:
        return {}
    fields = re.findall(r'\(\*(\w+)\)\(', record[1])
    names = [name.strip() for name in table[1].split(',')]
    call = 'a733_usb_platform_init(&n->usb,&n->boot.usb,&ops,n,&n->clocks)'
    if len(fields) != len(names) or not all(re.fullmatch(r'\w+', name) for name in names):
        return {}
    caller = sole_caller(image, 'a733_usb_platform_init', 'a733_native_usb_bind')
    if not caller:
        return {}
    instructions, index = caller
    location = LOCATION.fullmatch(image.location(instructions[index].address))
    if (not location or not location[1].endswith(NATIVE) or
            not 0 < int(location[2]) <= len(registration.splitlines()) or
            call not in registration.splitlines()[int(location[2]) - 1]):
        return {}
    return {field: [image.label(image.target(f'{name}@native_usb.c'))]
            for field, name in zip(fields, names, strict=True)}


def register_definition(instructions, index, register):
    alias = instructions[index].reg_name(register).lstrip('wx')
    jumps = {op.operands[-1].imm for op in instructions if CS_GRP_JUMP in op.groups and
             op.operands[-1].type == ARM64_OP_IMM}
    for previous, op in zip(reversed(instructions[:index]), reversed(instructions[1:index + 1])):
        if op.address in jumps or CS_GRP_CALL in previous.groups or CS_GRP_JUMP in previous.groups:
            break
        written = previous.regs_access()[1]
        if any(previous.reg_name(reg).lstrip('wx') == alias for reg in written):
            return previous if register in written else None
    return None


def native_fault(image, root):
    name = 'board_usb0_provider_fail'
    startup = sole_caller(image, 'os_board_providers_init', 'a733_smp_diagnostic_start')
    if not startup or name not in image.names:
        return None
    definition = register_definition(*startup, ARM64_REG_X1)
    if not definition or definition.mnemonic != 'adr' or definition.operands[1].imm != image.target(name):
        return None
    # The board provider forwards its fail parameter through the public USB
    # constructor, which stores it in the native record used by retain().
    chain = (
        ('a733_native_usb_init_clients', 'os_board_providers_init', 'apps/os/image-tables.c',
         'a733_native_usb_init_clients(&providers.shared,config,board_live,fail,NULL,'),
        ('native_usb_init@native_usb.c', 'a733_native_usb_init_clients', NATIVE,
         'native_usb_init(n,b,live,fail,context,'),
    )
    for target, caller, file, expression in chain:
        registration = sole_caller(image, target, caller)
        if not registration:
            return None
        instructions, index = registration
        location = LOCATION.fullmatch(image.location(instructions[index].address))
        lines = (root / file).read_text().splitlines()
        if (not location or not location[1].endswith(file) or not 0 < int(location[2]) <= len(lines) or
                expression not in lines[int(location[2]) - 1]):
            return None
    return [name]


def device_drivers(image):
    # The weak stub in this link returns a null table and writes a zero count.
    stub = image.symbol('usbd_app_driver_get_cb')
    operations = [(op.mnemonic, op.op_str) for op in image.instructions(stub)]
    if operations != [('mov', 'x8, x0'), ('mov', 'x0, xzr'), ('strb', 'wzr, [x8]'), ('ret', '')]:
        return {}
    fields = ('init', 'reset', 'open', 'control_xfer_cb', 'xfer_cb', 'xfer_isr', 'sof')
    targets = {field: {'table': '_usbd_driver@usbd.c', 'field': field, 'array': True, 'nullable': True}
               for field in fields}
    for target in targets.values():
        image.targets(target, optional=True)
    return {field: [target] for field, target in targets.items()}


def queue_interrupt(image, usbd, osal):
    if ('OSAL_QUEUE_DEF(usbd_int_set, _usbd_qdef,' not in usbd or
            '_usbd_q = osal_queue_create(&_usbd_qdef);' not in usbd or
            'return (osal_queue_t) qdef;' not in osal):
        return None
    if re.findall(r'\b_usbd_q\s*=\s*([^;]+);', usbd) != ['osal_queue_create(&_usbd_qdef)', 'NULL']:
        return None
    queue = image.symbol('_usbd_qdef')
    offset, = image.field_offsets(queue, 'interrupt_set', False)
    address, = struct.unpack('<Q', image.read(queue, offset, 8))
    return ['usbd_int_set'] if address == image.target('usbd_int_set') else None


def control_callbacks(image, source, drivers):
    assignments = set(re.findall(r'\bcomplete_cb\s*=\s*([^;]+);', source))
    if not drivers or assignments != {'driver->control_xfer_cb', 'process_test_mode_cb',
                                      'NULL', 'tud_vendor_control_xfer_cb'}:
        return None
    # An enabled test-mode assignment takes the callback's address, so the
    # optional function has an entry in the linked symbol table when present.
    optional = ['process_test_mode_cb@usbd.c'] if 'process_test_mode_cb@usbd.c' in image.names else []
    return [*drivers['control_xfer_cb'], 'tud_vendor_control_xfer_cb', *optional]


def source_line(source, fragment):
    (line,) = (line for line, text in enumerate(source.splitlines(), 1) if fragment in text)
    return line


def no_linked_setter(image, usbd, name):
    lines = usbd.splitlines()
    first = source_line(usbd, name + '(osal_task_func_t')
    last = lines.index('}', first) + 1
    image.location(image.target('tud_task_ext'))
    text = [image.sections[index] for index in {function.section for function in image.functions.values()}]
    # Dead sections retain debug lines at addresses outside the linked text.
    return name not in image.names and not any(
        path.endswith(USBD) and first <= line <= last and any(base <= start < base + len(data) for base, data in text)
        for start, _, path, line in image.source)


def bus_event_id(image, instructions, index, dcd):
    # The inlined bus constructor stores a constant byte into the local event
    # immediately before calling the handler. Verify the defining instruction
    # in the same basic block as the store.
    write = instructions[index - 1]
    if (write.mnemonic != 'strb' or write.operands[1].type != ARM64_OP_MEM or
            write.operands[1].mem.base != ARM64_REG_SP or image.location(write.address) !=
            f' (dcd.h:{source_line(dcd, "event.event_id = eid;")})'):
        return None
    definition = register_definition(instructions, index - 1, write.operands[0].reg)
    if definition and definition.mnemonic == 'mov' and definition.operands[1].type == ARM64_OP_IMM:
        return definition.operands[1].imm
    return None


def no_deferred_event(image, usbd, dcd):
    if not no_linked_setter(image, usbd, 'usbd_defer_func'):
        return False
    # The device queue accepts either the defer helper or events from the
    # linked DCD. The latter may only build the pinned, typed event records.
    calls, address_taken = linked_references(image, 'dcd_event_handler')
    direct = set()
    for event in ('BUS_RESET', 'SETUP_RECEIVED', 'XFER_COMPLETE', 'SOF'):
        start = source_line(dcd, f'event.event_id = DCD_EVENT_{event};')
        end = next(line for line, text in enumerate(dcd.splitlines()[start:], start + 1)
                   if text.strip() == 'dcd_event_handler(&event, in_isr);')
        direct.add(f' (dcd.h:{end})')
    bus = f' (dcd.h:{source_line(dcd, "event.event_id = eid;") + 1})'
    permitted = {3, 4, 5, 6}  # Unplug, SOF, suspend and resume in dcd_eventid_t.
    if not calls or address_taken:
        return False
    for function, instructions, index in calls:
        origin = LOCATION.fullmatch(image.location(function.address))
        if not origin or not origin[1].endswith('/dcd_sunxi_musb.c'):
            return False
        site = image.location(instructions[index].address)
        if site not in direct and (site != bus or bus_event_id(image, instructions, index, dcd) not in permitted):
            return False
    return True


def no_after_queue(image, usbd):
    if (re.findall(r'\b_usbd_after_queue\.func\s*=(?!=)\s*([^;]+);', usbd) != ['NULL', 'func'] or
            not no_linked_setter(image, usbd, 'usbd_defer_func_after_queue')):
        return False
    # The private record starts zeroed. The only compiled change clears the
    # slot, and the task checks the loaded pointer before invoking it.
    with image.path.open('rb') as stream:
        elf = ELFFile(stream)
        entries = elf.get_section_by_name('.symtab').get_symbol_by_name('_usbd_after_queue') or []
        if len(entries) != 1 or elf.get_section(entries[0]['st_shndx'])['sh_type'] != 'SHT_NOBITS':
            return False
    function = image.symbol('tud_task_ext')
    instructions = list(image.instructions(function))
    clear = source_line(usbd, '_usbd_after_queue.func = NULL;')
    load = source_line(usbd, 'const func = _usbd_after_queue.func;')
    stores = [op for op in instructions if image.location(op.address) == f' (tinyusb/{USBD}:{clear})']
    reads = [i for i, op in enumerate(instructions) if image.location(op.address) == f' (tinyusb/{USBD}:{load})']
    if len(stores) != 1 or len(reads) != 1 or stores[0].mnemonic != 'str' or not stores[0].op_str.startswith('xzr, '):
        return False
    read, guard = instructions[reads[0]:reads[0] + 2]
    return read.mnemonic == 'ldr' and guard.mnemonic == 'cbz' and guard.operands[0].reg == read.operands[0].reg


@lru_cache(maxsize=1)
def registrations(image, root, source_cache):
    lock = json.loads((root / 'sources.lock.json').read_text())['tinyusb']
    usbd, osal, dcd = (pinned_source(lock, source_cache, path) for path in (USBD, OSAL, DCD))
    operations = platform_operations(image, root) if 'a733_usb_platform_init' in image.names else {}
    fault = native_fault(image, root) if operations else None
    drivers = device_drivers(image) if '_usbd_driver@usbd.c' in image.names else {}
    queue = queue_interrupt(image, usbd, osal) if '_usbd_qdef' in image.names else None
    control = control_callbacks(image, usbd, drivers)
    no_event = 'tud_task_ext' in image.names and no_deferred_event(image, usbd, dcd)
    no_after = 'tud_task_ext' in image.names and no_after_queue(image, usbd)
    source = {name: raw.splitlines() for name, raw in
              ((PLATFORM, (root / PLATFORM).read_text()), (NATIVE, (root / NATIVE).read_text()),
               (USBD, usbd), (OSAL, osal))}
    return operations, fault, drivers, queue, control, no_event, no_after, source


def complete_usb0_spec(image, spec, depths, *, root=ROOT, source_cache=SOURCE_CACHE):
    """Resolve only dispatches with a checked registration or table in the ELF."""
    operations, fault, drivers, queue, control, no_event, no_after, source = registrations(image, root, source_cache)
    mappings = spec.setdefault('indirect', {})

    while True:
        report = depths(image, spec)
        changed = False
        for error in dict.fromkeys(error for row in report.values() for error in row.get('errors', ())):
            call = CALL.match(error)
            if not call:
                continue
            caller, offset, filename, number = call.groups()
            path = next((name for name in source if filename.endswith(name)), None)
            if filename == 'osal_none.h' and image.location(image.target(caller)).startswith(f' (tinyusb/{USBD}:'):
                path = OSAL
            number = int(number)
            if path is None or not 0 < number <= len(source[path]) or offset in mappings.get(caller, {}):
                continue
            line = source[path][number - 1]
            targets = None
            if path == PLATFORM and (match := re.search(r'->ops\.(\w+)\s*\(', line)):
                targets = operations.get(match[1])
            elif path == NATIVE and 'n->fail(n->context)' in line:
                targets = fault
            elif path == USBD and (match := re.search(r'\bdriver->(\w+)\s*\(', line)):
                targets = drivers.get(match[1])
            elif path == USBD and 'ctrl_xfer->complete_cb(' in line:
                targets = control
            elif path == USBD and no_event and 'event.func_call.func(' in line:
                targets = []
            elif path == USBD and no_after and 'func(_usbd_after_queue.param);' in line:
                targets = []
            elif path == OSAL and 'qhdl->interrupt_set(' in line:
                targets = queue
            if targets is not None:
                mappings.setdefault(caller, {})[offset] = targets
                changed = True
        if not changed:
            return spec, report
