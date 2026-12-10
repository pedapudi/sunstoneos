#!/usr/bin/env python3
"""Resolve native DMA bootstrap, worker and I2S callback registrations."""

from collections import defaultdict
from pathlib import Path
import re

from capstone import CS_GRP_CALL, CS_GRP_JUMP
from capstone.arm64 import ARM64_OP_IMM, ARM64_OP_MEM, ARM64_OP_REG


ROOT = Path(__file__).resolve().parents[1]
CALL = re.compile(r'(.+)\+(0x[0-9a-f]+)(?: \(([^:()]+):(\d+)\))?: unresolved (?:br|blr) ')
LOCATION = re.compile(r' \(([^:()]+):(\d+)\)')
OS_DMA = 'apps/os/dma.c'
OS_AUDIO = 'apps/os/audio.c'
STARTUP = 'platform/a733/dma_startup.c'
POOL = 'platform/a733/dma_pool_session.c'
NATIVE = 'platform/a733/dma_native.c'
MEMORY = 'drivers/dma/dma_memory.c'
PLATFORM = 'drivers/dma/a733_dma_platform.c'
CONTROLLER = 'drivers/dma/a733_dma_controller.c'
SERVICE = 'drivers/dma/dma_service.c'
STREAM = 'drivers/audio/a733_i2s_stream.c'
I2S_IRQ = 'drivers/audio/dma_service_i2s_irq.c'
I2S_BIND = 'drivers/audio/a733_i2s_platform.c'
I2S_SERVICE = 'drivers/dma/dma_service_i2s_stream.c'
AUDIO_LEASES = 'drivers/audio/a733_audio_leases.c'

REGISTRATIONS = {
    'a733_dma_platform_init': (STARTUP,),
    'a733_dma_native_init': (POOL,),
    'dma_memory_init': (NATIVE,),
    'dma_service_init': (),
    'dma_service_init_deferred': (POOL,),
    'a733_dma_controller_init': (SERVICE,),
    'dma_service_bind_event': (OS_AUDIO, OS_DMA),
    'dma_service_bind_retirement': (OS_AUDIO, OS_DMA),
    'dma_service_bind_irq': (I2S_IRQ,),
    'dma_service_i2s_irq_bind': (OS_AUDIO, OS_DMA),
    'a733_dma_pool_session_init': (OS_DMA,),
    'a733_dma_pool_session_stream_init': (OS_AUDIO,),
    'a733_dma_pool_session_stream_supervised_init': (OS_AUDIO,),
    'a733_i2s_platform_stream_operations': (OS_AUDIO,),
    'a733_audio_leases_init': (OS_AUDIO,),
    'a733_audio_parent_init': (OS_AUDIO,),
}


def source_file(filename, path):
    return filename == Path(path).name or filename.endswith(path)


def linked_installers(image):
    constructors = {image.target(name): name for name in REGISTRATIONS if name in image.names}
    sites = defaultdict(set)
    for function in image.functions.values():
        for instruction in image.instructions(function):
            if CS_GRP_CALL not in instruction.groups and CS_GRP_JUMP not in instruction.groups:
                continue
            operand = instruction.operands[-1]
            name = constructors.get(operand.imm) if operand.type == ARM64_OP_IMM else None
            if not name:
                continue
            location = LOCATION.fullmatch(image.location(instruction.address))
            source = next((path for path in REGISTRATIONS[name] if location and source_file(location[1], path)), None)
            if not source:
                raise ValueError(f'Unknown DMA installer at {image.site(function.address, instruction.address)}')
            sites[name].add(source)
    return sites


def unique(source, pattern):
    matches = re.findall(pattern, source)
    if len(matches) != 1:
        raise ValueError(f'Expected one DMA registration matching {pattern}')
    return matches[0]


def linked(image, source, name):
    local = f'{name}@{Path(source).name}'
    return image.label(image.target(local if local in image.names else name))


def positional(image, root, source, fields, pattern):
    names = unique((root / source).read_text(), pattern).split(',')
    return {field: [linked(image, source, name.strip())]
            for field, name in zip(fields, names, strict=True)}


def bind_sources(image, root, installers, installer, pattern):
    return sorted({linked(image, file, unique((root / file).read_text(), pattern))
                   for file in installers[installer]})


def dma_callbacks(image, root, installers):
    callbacks = defaultdict(dict)
    if installers['a733_dma_platform_init']:
        callbacks[PLATFORM] = positional(image, root, STARTUP, ('acquire', 'enter', 'leave', 'now_us', 'read', 'write'),
                                        r'\bb->operations=\(struct a733_dma_platform_operations\)\{([^}]+)\};')
    if installers['a733_dma_native_init']:
        fatal = []
        if installers['a733_dma_pool_session_init']:
            fatal.append(linked(image, OS_DMA, unique((root / OS_DMA).read_text(), r'\.fatal\s*=\s*(\w+)')))
        if installers['a733_dma_pool_session_stream_init'] or installers['a733_dma_pool_session_stream_supervised_init']:
            body = unique((root / OS_AUDIO).read_text(), r'\baudio->config=\(struct a733_dma_pool_config\)\{([^}]+)\};')
            fatal.append(linked(image, OS_AUDIO, body.split(',')[-2].strip()))
        callbacks[NATIVE]['fatal'] = callbacks[POOL]['fatal'] = sorted(set(fatal))
    if installers['dma_service_init_deferred']:
        prepared = unique((root / POOL).read_text(), r'\bstruct dma_service_activation activation\s*=\s*\{[^,]+,\s*(\w+)\s*,')
        callbacks[SERVICE]['prepared'] = [linked(image, POOL, prepared)]
        image.immutable_table('operations@dma_pool_session.c')
    if installers['dma_memory_init']:
        translate = unique((root / NATIVE).read_text(), r'\bdma_memory_init\((?:[^,]+,){5}\s*(\w+)\s*,')
        callbacks[MEMORY]['translate'] = [linked(image, NATIVE, translate)]
    callbacks[SERVICE]['notify'] = bind_sources(image, root, installers, 'dma_service_bind_event',
                                                  r'\bdma_service_bind_event\((?:[^,]+,){2}\s*(\w+)\s*,')
    callbacks[SERVICE]['retirement_mask'] = bind_sources(image, root, installers, 'dma_service_bind_retirement',
                                                           r'\bdma_service_bind_retirement\([^,]+,\s*(\w+)\s*,')
    callbacks[SERVICE]['rearm'] = bind_sources(image, root, installers, 'dma_service_bind_irq',
                                                r'\bstruct dma_service_irq binding\s*=\s*\{\s*(\w+)\s*,')
    if installers['a733_i2s_platform_stream_operations']:
        io = ('acquire', 'acquire_poll', 'release', 'now_us', 'read', 'write')
        source = (root / I2S_BIND).read_text()
        body, health = unique(source, r'return\s*\(struct a733_i2s_stream_operations\)\s*\{\s*\{([^}]+)\},\s*(\w+)\s*\};')
        callbacks[STREAM] = {field: [linked(image, I2S_BIND, name.strip())]
                             for field, name in zip(io, body.split(','), strict=True)}
        callbacks[STREAM]['health'] = [linked(image, I2S_BIND, health)]
        callbacks[I2S_SERVICE] = callbacks[STREAM]
    if installers['a733_audio_parent_init']:
        fields = ('acquire', 'publish', 'release', 'enter', 'leave', 'now_us', 'read', 'write')
        callbacks[I2S_BIND] = positional(image, root, AUDIO_LEASES, fields, r'\.operations\s*=\s*\{([^}]+)\}')
    if installers['a733_audio_leases_init']:
        body = unique((root / OS_AUDIO).read_text(), r'\bstruct a733_audio_operations backend\s*=\s*\{([^}]+)\};')
        callbacks[AUDIO_LEASES] = {field: [linked(image, OS_AUDIO, name)] for field, name in
                                    re.findall(r'\.(\w+)\s*=\s*(\w+)', body)}
    return callbacks


FIELD_PATTERNS = {
    PLATFORM: r'(?:->|\.)ops\.(\w+)\s*\(',
    CONTROLLER: r'\bc->operations\.(\w+)\s*\(',
    POOL: r'\bs->native\.(\w+)\s*\(',
    NATIVE: r'\bn->(fatal)\s*\(',
    MEMORY: r'\bp->(translate)\s*\(',
    SERVICE: r'(?:\bactivation\.|\bclients\[client\]\.|\birq\.|->)(\w+)\s*\(',
    STREAM: r'(?:IO\(s\)|\boperations(?:\.io)?)\.(\w+)\s*\(',
    I2S_SERVICE: r'\boperations\.io\.(\w+)\s*\(',
    I2S_BIND: r'\bops\.(\w+)\s*\(',
    AUDIO_LEASES: r'\bbackend\.(\w+)\s*\(',
}


def callback_load(image, function, offset):
    """Find the base and displacement of the register holding a callback."""
    instructions = list(image.instructions(function))
    index = next(i for i, instruction in enumerate(instructions) if instruction.address == function.address + offset)
    register = instructions[index].operands[-1].reg
    register_number = instructions[index].reg_name(register).lstrip('wx')
    for instruction in reversed(instructions[:index]):
        if CS_GRP_CALL in instruction.groups or CS_GRP_JUMP in instruction.groups:
            break
        if not any(instruction.reg_name(written).lstrip('wx') == register_number
                   for written in instruction.regs_access()[1]):
            continue
        operands = instruction.operands
        if (instruction.mnemonic == 'ldr' and len(operands) == 2 and operands[0].type == ARM64_OP_REG and
                operands[1].type == ARM64_OP_MEM and operands[0].reg == register and
                not operands[1].mem.index and not instruction.writeback):
            return operands[1].mem.base, operands[1].mem.disp
        break
    return None


def complete_dma_spec(image, spec, depths, *, root=ROOT):
    """Resolve reachable DMA callbacks and return the updated graph diagnostics."""
    files = {file: (root / file).read_text().splitlines() for file in FIELD_PATTERNS}
    callbacks = None
    mappings = spec.setdefault('indirect', {})
    while True:
        report = depths(image, spec)
        pending = defaultdict(dict)
        for error in dict.fromkeys(e for entry in report.values() for e in entry.get('errors', ())):
            match = CALL.match(error)
            if not match:
                continue
            caller, offset, filename, lineno = match.groups()
            file = next((p for p in files if filename and source_file(filename, p)), None)
            if file is None and not (filename is None and caller == 'a733_dma_platform_poll'):
                continue
            if callbacks is None:
                installers = linked_installers(image)
                callbacks = dma_callbacks(image, root, installers)
            if file and 0 < int(lineno) <= len(files[file]):
                fields = set(re.findall(FIELD_PATTERNS[file], files[file][int(lineno) - 1]))
                if file == CONTROLLER and fields and installers['dma_service_init_deferred']:
                    pending[caller][offset] = [{'table': 'operations@dma_pool_session.c', 'field': field}
                                               for field in sorted(fields)]
                elif fields and fields <= callbacks[file].keys():
                    pending[caller][offset] = sorted({target for field in fields for target in callbacks[file][field]})
            elif not filename:
                # This routine dispatches only through p->ops. The linked
                # field load identifies a merged call without a DWARF line.
                function = image.functions[image.target(caller)]
                field = callback_load(image, function, int(offset, 0))
                annotated = {**mappings.get(caller, {}), **pending.get(caller, {})}
                matches = {tuple(targets) for site, targets in annotated.items() if field is not None and
                           callback_load(image, function, int(site, 0)) == field}
                if len(matches) == 1:
                    pending[caller][offset] = list(matches.pop())
        if not pending:
            return spec, report
        for caller, sites in pending.items():
            mappings.setdefault(caller, {}).update(sites)
