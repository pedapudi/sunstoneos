#!/usr/bin/env python3
"""Resolve the native SD owner, SMHC and storage wait callback records."""

from pathlib import Path
import re
from types import SimpleNamespace

from capstone import CS_GRP_CALL, CS_GRP_JUMP
from capstone.arm64 import ARM64_OP_IMM, ARM64_OP_MEM, ARM64_OP_REG
from elftools.elf.elffile import ELFFile


ROOT = Path(__file__).resolve().parents[1]
CALL = re.compile(r'(.+)\+(0x[0-9a-f]+) \(([^:()]+):(\d+)\): unresolved (?:br|blr) ')
LOCATION = re.compile(r' \(([^:()]+):(\d+)\)')
OWNER = 'apps/os/sd_owner.c'
LARGE = 'apps/os/large_sd.c'
PLATFORM = 'drivers/storage/a733_mmc_platform.c'
NATIVE = 'drivers/storage/a733_mmc_platform_native.c'
CORE = 'drivers/storage/sunxi_mmc.c'
WAIT = 'drivers/storage/storage_wait.c'
BOUNDS = 'drivers/storage/a733_storage_bounds.c'
USB = 'platform/a733/native_usb.c'
INSTALLERS = {
    'os_sd_open_owner': (OWNER, r'hw\s*=\s*os_sd_open_owner\(\)'),
    'os_sd_open_owner_device': (LARGE, r'd\s*=\s*os_sd_open_owner_device\(\)'),
    'a733_mmc_platform_init_detail': (LARGE, r'a733_mmc_platform_init_detail\(&platform,\s*&config,\s*&native\.operations,\s*&native,'),
    'a733_mmc_platform_native_init_selected': (
        LARGE, r'a733_mmc_platform_native_init_selected\(&native,\s*&providers\.shared\.locks,[^;]+\badmit,\s*&platform\)'),
    'a733_platform_locks_init': (USB, r'a733_platform_locks_init\(&n->locks,\s*\w+,\s*&n->counter\)'),
    'sunxi_mmc_init': (PLATFORM, r'sunxi_mmc_init\(&p->core,\s*&cfg\)'),
    'sunxi_mmc_set_irq': (LARGE, r'sunxi_mmc_set_irq\(&platform\.core,\s*irq_taken,\s*NULL\)'),
    'storage_wait_run': (LARGE, r'storage_wait_run\(&ops,'),
    'a733_storage_bounds_authority': (LARGE, r'a733_storage_bounds_authority\(&bounds,\s*&authority\)'),
    'a733_storage_bounds_verify': (LARGE, r'a733_storage_bounds_verify\(&bounds,\s*bounds_read,\s*NULL\)'),
    'a733_mmc_platform_write_dma': (LARGE, r'a733_mmc_platform_write_dma\(&platform,\s*&authority,'),
    'sunxi_mmc_write_dma': (PLATFORM, r'sunxi_mmc_write_dma\(&p->core,\s*&request,\s*write_authority\)'),
}
FIELDS = {
    OWNER: r'(?:hw|d)->([\w.]+)\s*\(',
    PLATFORM: r'(?:->ops\.|\bo->)(\w+)\s*\(',
    NATIVE: r'(?:n->|locks->)(admit|now)\s*\(',
    LARGE: r'd->(poll)\s*\(',
    CORE: r'(?:->config\.ops\.|\bauthority\.|->)(\w+)\s*\(',
    WAIT: r'w->(\w+)\s*\(',
    BOUNDS: r'\b(read)\s*\(',
}


def source_path(filename, paths):
    return next((path for path in paths if filename == path or filename.endswith('/' + path)), None)


def unique(pattern, source):
    matches = set(re.findall(pattern, source))
    if len(matches) != 1:
        raise ValueError(f'Expected one native SD provider matching {pattern}')
    return matches.pop()


def fields(root, header, record):
    declaration = unique(rf'\bstruct {record}\s*\{{([^}}]+)\}};', (root / header).read_text())
    return re.findall(r'\(\*(\w+)\)\(', declaration)


def positional(image, owner, names, callbacks):
    result = {}
    for field, expression in zip(names, callbacks.split(','), strict=True):
        expression = expression.strip()
        conditional = re.fullmatch(r'[^?:]+\?\s*(\w+)\s*:\s*NULL', expression)
        name = conditional[1] if conditional else expression
        result[field] = () if name == 'NULL' else (target_label(image, owner, name),)
    return result


def target_label(image, owner, name):
    if not re.fullmatch(r'\w+', name):
        raise ValueError(f'{owner}: unrecognized SD callback expression {name}')
    qualified = f'{name}@{Path(owner).name}'
    return image.label(image.target(qualified if qualified in image.names else name))


def check_installers(image, files):
    entries = {image.target(name): name for name in INSTALLERS if name in image.names}
    installed = set()
    for function in image.functions.values():
        for insn in image.instructions(function):
            if CS_GRP_CALL not in insn.groups and CS_GRP_JUMP not in insn.groups:
                continue
            operand = insn.operands[-1]
            name = entries.get(operand.imm) if operand.type == ARM64_OP_IMM else None
            if not name:
                continue
            file, pattern = INSTALLERS[name]
            location = LOCATION.fullmatch(image.location(insn.address))
            if not location or not source_path(location[1], (file,)):
                raise ValueError(f'Unsupported SD registration at {image.site(function.address, insn.address)}')
            line = int(location[2]) - 1
            statement = ' '.join(files[file][line:line + 2]) if line >= 0 else ''
            if not re.search(pattern, statement):
                raise ValueError(f'Unrecognized SD registration at {image.site(function.address, insn.address)}')
            installed.add(name)
    if installed != set(entries.values()):
        raise ValueError(f'SD installers lack linked call sites: {sorted(set(entries.values()) - installed)}')
    return installed


def load_callbacks(image, root, files):
    installed = check_installers(image, files)
    source = {name: '\n'.join(lines) for name, lines in files.items()}
    result = {}
    if {'os_sd_open_owner', 'os_sd_open_owner_device'} <= installed:
        names = fields(root, 'apps/os/sd_hw.h', 'os_sd_hw')
        hw = unique(r'hw\s*=\s*\(struct os_sd_hw\)\{d,\s*card\.sectors,\s*card\.sector_addressed,([^}]+)\}',
                    source[LARGE])
        result[OWNER] = positional(image, LARGE, names, hw)
        read, submit, poll = unique(
            r'device\s*=\s*\(struct os_large_device\)\{\{NULL,\s*(\w+),\s*card\.sectors\},\s*\{NULL,\s*(\w+),\s*(\w+)\}',
            source[LARGE])
        result[OWNER].update((field, (target_label(image, LARGE, name),))
                             for field, name in (('sync.read', read), ('async.submit', submit), ('async.poll', poll)))
    if {'a733_mmc_platform_init_detail', 'a733_mmc_platform_native_init_selected'} <= installed:
        names = fields(root, 'include/a733_mmc_platform.h', 'a733_mmc_platform_ops')
        initializer = unique(r'n->operations\s*=\s*\(struct a733_mmc_platform_ops\)\{([^}]+)\}', source[NATIVE])
        result[PLATFORM] = positional(image, NATIVE, names, initializer)
        sync = unique(r'native\.operations\.dma_sync\s*=\s*(\w+)\s*;', source[LARGE])
        result[PLATFORM]['dma_sync'] = (target_label(image, LARGE, sync),)
        admit = unique(r'a733_mmc_platform_native_init_selected\(&native,[^;]+?,\s*(\w+)\s*,\s*&platform\)',
                       source[LARGE])
        result[NATIVE] = {'admit': (target_label(image, LARGE, admit),)}
        if 'a733_platform_locks_init' in installed:
            clock = unique(r'a733_platform_locks_init\(&n->locks,\s*(\w+),\s*&n->counter\)', source[USB])
            result[NATIVE]['now'] = (target_label(image, USB, clock),)
    if 'sunxi_mmc_init' in installed:
        names = fields(root, 'include/sunxi_mmc.h', 'sunxi_mmc_ops')
        initializer = unique(r'struct sunxi_mmc_config cfg\s*=\s*\{\{([^}]+)\}', source[PLATFORM])
        result[CORE] = positional(image, PLATFORM, names, initializer)
        if 'sunxi_mmc_set_irq' in installed:
            result[CORE]['irq_taken'] = (target_label(image, LARGE, 'irq_taken'),)
        if {'a733_storage_bounds_authority', 'a733_mmc_platform_write_dma', 'sunxi_mmc_write_dma'} <= installed:
            authorize = unique(r'\*out\s*=\s*\(struct sunxi_mmc_write_authority\)\{\(void \*\)b,\s*(\w+)\}',
                               source[BOUNDS])
            result[CORE]['write_authority.admit'] = (target_label(image, BOUNDS, authorize),)
    if 'storage_wait_run' in installed:
        names = fields(root, 'include/storage_wait.h', 'storage_wait_ops')
        initializer = unique(r'struct storage_wait_ops ops\s*=\s*\{&d,\s*([^{}]+?),\s*recheck\w*', source[LARGE])
        result[WAIT] = positional(image, LARGE, names, initializer)
        poll = unique(r'struct drive d\s*=\s*\{[^}]*\.poll\s*=\s*(\w+)\s*\}', source[LARGE])
        result[LARGE] = {'poll': (target_label(image, LARGE, poll),)}
    if 'a733_storage_bounds_verify' in installed:
        result[BOUNDS] = {'read': (target_label(image, LARGE, 'bounds_read'),)}
    return result


def owner_field_offsets(image):
    """Use the linked types of the mutable records without reading their contents."""
    records = {}
    with image.path.open('rb') as stream:
        table = ELFFile(stream).get_section_by_name('.symtab')
        file = ''
        for symbol in table.iter_symbols():
            if symbol['st_info']['type'] == 'STT_FILE':
                file = symbol.name
            elif file == Path(LARGE).name and symbol.name in ('hw', 'device'):
                if symbol.name in records:
                    raise ValueError(f'Conflicting SD record symbol {symbol.name}')
                record = SimpleNamespace(file=file, name=symbol.name, address=symbol['st_value'])
                records[symbol.name] = image.find_fields(record)
    if set(records) != {'hw', 'device'}:
        raise ValueError('Missing the linked SD owner records')
    return {field: offset for record in records.values() for field, locations in record.items()
            if len(locations) == 1 for offset, stride in locations if stride is None}


def loaded_offset(image, caller, offset):
    """Read an unindexed pointer load in the call's straight-line path."""
    function = image.functions[image.target(caller)]
    instructions = list(image.instructions(function))
    address = function.address + int(offset, 0)
    at = next(i for i, insn in enumerate(instructions) if insn.address == address)
    call = instructions[at]
    register = call.operands[0].reg
    number = call.reg_name(register).removeprefix('x')
    targets = {i.operands[-1].imm for i in instructions if CS_GRP_JUMP in i.groups and
               i.operands and i.operands[-1].type == ARM64_OP_IMM}
    for insn in reversed(instructions[:at]):
        if insn.address + insn.size in targets or CS_GRP_CALL in insn.groups:
            return None
        if CS_GRP_JUMP in insn.groups and not (insn.mnemonic in ('cbz', 'cbnz') and insn.operands[0].reg == register):
            return None
        if not any(insn.reg_name(reg).lstrip('xw') == number for reg in insn.regs_access()[1]):
            continue
        operands = insn.operands
        if insn.mnemonic not in ('ldr', 'ldp') or operands[-1].type != ARM64_OP_MEM or insn.writeback:
            return None
        mem = operands[-1].mem
        if mem.index:
            return None
        for index, operand in enumerate(operands[:-1]):
            if operand.type == ARM64_OP_REG and operand.reg == register:
                return mem.disp + 8 * index
        return None
    return None


def complete_sd_spec(image, spec, depths, *, root=ROOT):
    """Resolve operations initialized by the linked native SD owner."""
    if 'owner_main@sd_owner.c' not in image.names:
        return spec, depths(image, spec)
    sources = set(FIELDS) | {file for file, _ in INSTALLERS.values()}
    files = {file: (root / file).read_text().splitlines() for file in sources}
    mappings = spec.setdefault('indirect', {})
    callbacks = offsets = None
    while True:
        report = depths(image, spec)
        changed = False
        for error in dict.fromkeys(error for row in report.values() for error in row.get('errors', ())):
            call = CALL.match(error)
            if not call:
                continue
            caller, offset, filename, number = call.groups()
            file = source_path(filename, FIELDS)
            if not file or offset in mappings.get(caller, {}) or not 0 < int(number) <= len(files[file]):
                continue
            line = files[file][int(number) - 1]
            names = set(re.findall(FIELDS[file], line))
            if file == CORE and 'authority.admit(' in line:
                names = {'write_authority.admit'}
            if file == OWNER and len(names) > 1:
                if offsets is None:
                    offsets = owner_field_offsets(image)
                displacement = loaded_offset(image, caller, offset)
                names = {name for name in names if displacement is not None and offsets.get(name) == displacement}
            if len(names) != 1:
                continue
            if callbacks is None:
                callbacks = load_callbacks(image, root, files)
            field, = names
            if field in callbacks.get(file, {}):
                mappings.setdefault(caller, {})[offset] = list(callbacks[file][field])
                changed = True
        if not changed:
            return spec, report
