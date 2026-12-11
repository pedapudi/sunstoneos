#!/usr/bin/env python3
"""Resolve the SSH task's native provider and command registrations."""

import argparse
import json
from pathlib import Path
import re
import runpy

from capstone import CS_GRP_CALL, CS_GRP_JUMP
from capstone.arm64 import ARM64_OP_IMM, ARM64_OP_REG


ROOT = Path(__file__).resolve().parents[1]
ANALYZER = Path(__file__).with_name('task-stack-depth.py')


def member(table, field, array=False):
    result = {'table': table, 'field': field, 'nullable': True}
    if array:
        result['array'] = True
    return result


def command_callbacks(image, field):
    # apps/os/ssh.c copies only the adapter for each application command,
    # then the profile's own commands. The engine falls back to its built-ins.
    tables = ['general@ssh_commands.c']
    if 'ssh_files_init' in image.names:
        tables.append('file_commands@ssh_commands.c')
    targets = [member(table, field, array=True) for table in tables]
    targets.append('app_step@ssh.c' if field == 'step' else 'app_stop@ssh.c')
    if image.names.get('commands@ssh.c'):
        targets.append(member('commands@ssh.c', field, array=True))
    elif field == 'step' and image.names.get('stats_cmd@ssh.c'):
        # The compiler may inline the one-row copy into task() in the profile build.
        targets.append('stats_cmd@ssh.c')
    return targets


SOCKET_ATTACH = r'\bss_sock_attach\((?:[^,]*,){4}\s*(\w+)\s*,'
REGISTRATIONS = {
    'ssh_server_create': {'apps/os/ssh.c': r'\bssh_server_create\(&os_ssh_environment,\s*&config\)'},
    'ss_sock_attach': {'apps/os/ssh.c': SOCKET_ATTACH, 'apps/board/radio.c': SOCKET_ATTACH},
    'net_create': {'drivers/net/aic8800_netdev.c': r'\bnet_create\(&env,\s*&n->dev,'},
}

FILE_REGISTRATIONS = {
    'ssh_files_init': {'apps/os/ssh.c': r'\bssh_files_init\(&ssh\.files,ssh\.fs,&os_ssh_environment\)'},
    'fwr_mount': {'apps/os/ssh.c': r'\bfwr_mount\(ssh\.volume,&c\)'},
    'fwr_probe': {'apps/os/ssh.c': r'\bfwr_probe\(&device,'},
}

CALLBACK_SOURCES = {
    'network/ssh/ssh_transport.c': ('os_ssh_environment@ssh.c', r'(?:env->|\benv\.)(\w+)\s*\('),
    'network/ssh/ssh_auth.c': ('os_ssh_environment@ssh.c', r'(?:env->|->env\.)(\w+)\s*\('),
    'network/ssh/ssh_channel.c': ('os_ssh_environment@ssh.c', r'->env\.(\w+)\s*\('),
    'network/ssh/ssh_files.c': ('os_ssh_environment@ssh.c', r'env->(alloc|release)\s*\('),
    'network/ssh/ssh_identity.c': ('os_ssh_environment@ssh.c', r'env->(alloc|release)\s*\('),
    'network/ssh/ssh_sftp.c': ('os_ssh_environment@ssh.c', r'(?:env->|->env\.)(alloc|release)\s*\('),
    'network/ssh/ssh_commands.c': (None, r'(?:fs|files\(cmd\))->(\w+)\s*\('),
    'drivers/storage/fat32_rw.c': (None, r'(?:d->|\bdevice\.|\bcfg\.)(\w+)\s*\('),
    'network/sockring.c': (None, r'->(kernel_call)\s*\('),
    'network/net.c': (None, r'->env\.(wake_task)\s*\('),
}


def source_targets(image, source, line, dynamic):
    table, pattern = CALLBACK_SOURCES[source]
    fields = set(re.findall(pattern, line))
    if source == 'network/ssh/ssh_channel.c' and not fields:
        operations = set(re.findall(r'(?:->|\.)def->(step|stop)\s*\(', line))
        if len(operations) == 1:
            return command_callbacks(image, next(iter(operations)))
    if source in ('network/ssh/ssh_sftp.c', 'network/ssh/ssh_commands.c'):
        operations = set(re.findall(r'(?:\bfs|\bfiles\(cmd\))->(\w+)\s*\(', line))
        if source == 'network/ssh/ssh_commands.c' and 'op(files(cmd)->ctx,' in line:
            operations.update(dynamic['each_path'])
        if operations:
            return sorted(dynamic['files'][operation] for operation in operations if operation in dynamic['files'])
    if source == 'drivers/storage/fat32_rw.c' and fields:
        return sorted({dynamic['storage'][field] for field in fields
                       if field in dynamic['storage'] and dynamic['storage'][field] is not None})
    if len(fields) != 1:
        return None
    if not table:
        return dynamic[source]
    return [member(table, next(iter(fields)))]


def add_providers(image, spec, source_root=ROOT):
    image.immutable_table('os_ssh_environment@ssh.c')
    registrations = {**REGISTRATIONS, **FILE_REGISTRATIONS} if 'ssh_files_init' in image.names else REGISTRATIONS
    constructors = {image.target(name): name for name in registrations}
    source_paths = set(CALLBACK_SOURCES) | {path for callers in registrations.values() for path in callers}
    files = {path: (source_root / path).read_text().splitlines() for path in sorted(source_paths)}
    statements = {}
    indirect = []
    observed = set()
    sockets = set()
    for function in image.functions.values():
        for insn in image.instructions(function):
            if CS_GRP_CALL not in insn.groups and CS_GRP_JUMP not in insn.groups:
                continue
            operand = insn.operands[-1]
            constructor = constructors.get(operand.imm) if operand.type == ARM64_OP_IMM else None
            if not constructor and operand.type != ARM64_OP_REG:
                continue
            location = image.location(insn.address)
            if location not in statements:
                match = re.fullmatch(r' \((.+):(\d+)\)', location)
                statements[location] = None
                if match:
                    filename, lineno = match[1], int(match[2])
                    for source, lines in files.items():
                        if (filename == source or filename.endswith('/' + source)) and 0 < lineno <= len(lines):
                            statements[location] = source, lines[lineno - 1]
                            break
            statement = statements[location]
            if constructor:
                source, line = statement or ('', '')
                pattern = registrations[constructor].get(source)
                match = re.search(pattern, line) if pattern else None
                if not match:
                    raise ValueError(f'Unknown {constructor} registration at {image.site(function.address, insn.address)}')
                observed.add(constructor)
                if constructor == 'ss_sock_attach':
                    sockets.add(image.label(image.target(match[1] + '@' + Path(source).name)))
            elif statement and statement[0] in CALLBACK_SOURCES:
                indirect.append((function, insn.address, statement))
            elif (not statement and insn.mnemonic == 'blr' and
                  (function.file == 'ssh_sftp.c' or function.name.startswith('ssh_sftp_'))):
                indirect.append((function, insn.address, (None, None)))
    if observed != registrations.keys():
        raise ValueError(f'Missing linked registrations for {sorted(registrations.keys() - observed)}')

    netdev = 'drivers/net/aic8800_netdev.c'
    wakes = set(re.findall(r'\.wake_task\s*=\s*(\w+)\b', '\n'.join(files[netdev])))
    if not wakes:
        raise ValueError('The native network constructor has no named wake registration')
    dynamic = {'network/sockring.c': sorted(sockets),
               'network/net.c': [image.label(image.target(wake + '@' + Path(netdev).name)) for wake in sorted(wakes)]}
    dynamic['files'] = {}
    dynamic['storage'] = {}
    dynamic['each_path'] = set(re.findall(r'\beach_path\(cmd,\s*files\(cmd\)->(\w+)\)',
                                         '\n'.join(files['network/ssh/ssh_commands.c'])))
    if 'ssh_files_init' in image.names:
        source = source_root / 'network/ssh/ssh_files.c'
        protocol = (source.with_name('ssh.h')).read_text()
        structure, = re.findall(r'struct ssh_fs\s*\{([^}]+)\}', protocol)
        fields = re.findall(r'\(\*(\w+)\)\(', structure)
        initializer, = re.findall(r'\.fs\s*=\s*\{([^}]+),\s*f\s*\}', source.read_text())
        providers = [name.strip() for name in initializer.split(',')]
        dynamic['files'] = {
            field: image.label(image.target(f'{name}@ssh_files.c'))
            for field, name in zip(fields, providers, strict=True)
        }
        declaration = (source_root / 'apps/os/sd_owner.c').read_text()
        initializer, = re.findall(r'\*d\s*=\s*\(struct fwr_device\)\{([^}]+)\}', declaration)
        for field, name in re.findall(r'\.(\w+)\s*=\s*(writer_\w+|NULL)\b', initializer):
            dynamic['storage'][field] = None if name == 'NULL' else image.label(image.target(f'{name}@sd_owner.c'))
        # The sole linked mount uses the device from ss_storage_device.
        # Its fwr_config leaves the optional clock callback unset.
        dynamic['storage']['now'] = None
    maps = spec.setdefault('indirect', {})
    for function, address, statement in indirect:
        if statement == (None, None):
            # Clang combines distinct C operations at a single instruction
            # without a source location. Both providers are private to SSH.
            targets = [*sorted(dynamic['files'].values()),
                       member('os_ssh_environment@ssh.c', 'alloc'),
                       member('os_ssh_environment@ssh.c', 'release')]
        else:
            targets = source_targets(image, *statement, dynamic)
        if targets is not None:
            site = hex(address - function.address)
            old = maps.setdefault(function.label(), {}).setdefault(site, targets)
            if old != targets:
                raise ValueError(f'Different registrations at {image.site(function.address, address)}')
    return spec


def ssh_bounds(image, graph, source_root=ROOT):
    """Return exclusions for a complete graph rooted at the SSH task."""
    entry = image.target('task@ssh.c')
    reachable, pending = {entry}, [entry]
    while pending:
        for target, _ in graph[pending.pop()]:
            if target not in reachable:
                reachable.add(target)
                pending.append(target)
    if reachable != graph.keys():
        raise ValueError('The SSH deletion proof needs a graph from only the SSH task')

    source = (source_root / 'kernel/scheduler/freertos.c').read_text().splitlines()
    producer = 'cpu->command_delete[slot] |= command == SS_K_DELETE;'
    obligation_transfer = 'if (cpu->command_delete[slot]) batch->deletion[w] |= bit;'
    clear_pending = 'cpu->command_delete[slot] = false;'
    delete_uses = {i: line.strip() for i, line in enumerate(source, 1) if '->command_delete[' in line}
    if list(delete_uses.values()) != [producer, obligation_transfer, clear_pending, clear_pending]:
        raise ValueError('The scheduler deletion obligation has changed')
    producer_line = next(iter(delete_uses))
    producer_location = f' (freertos.c:{producer_line})'
    wait_start = source.index('static void ssKernelWaitCleanup(unsigned slot, uint64_t incarnation)')
    wait_end = source.index('}', wait_start)
    cleanup = source.index('        ssKernelCleanup();', wait_start, wait_end)
    cleanup_location = f' (freertos.c:{cleanup + 1})'
    finish_start = source.index('static void ssKernelCommandsFinish(bool can_wait)')
    finish_end = source.index('}', finish_start)
    consumer = 'if (deletion) ssKernelWaitCleanup(slot, incarnation);'
    waits = [line.strip() for line in source[finish_start:finish_end] if 'ssKernelWaitCleanup(' in line]
    if waits != [consumer]:
        raise ValueError('The scheduler deletion wait has changed')
    producer_entry = image.functions[image.target('ssKernelCommand@tasks.c')]
    if not any(image.location(insn.address) == producer_location for insn in image.instructions(producer_entry)):
        raise ValueError('The linked scheduler does not identify its deletion producer')

    result = {}
    for caller, edges in graph.items():
        function = image.functions[caller]
        # A task's command batch starts empty. Waitable commands are detached
        # for the current task before unlock unmasks interrupts. ISR and self
        # commands do not enter that batch. No other task can populate it.
        if function.name in {'ssKernelCommand', 'ssKernelDeleteLocked', 'vTaskDelete', 'prvIdleTask'} or any(
                image.location(insn.address) == producer_location for insn in image.instructions(function)):
            raise ValueError(f'The SSH stack can enter task deletion through {function.label()}')
        for target, site in edges:
            if image.functions[target].name != 'ssKernelCleanup':
                continue
            if function.name != 'ssKernelCommandsFinish' or image.location(site) != cleanup_location:
                raise ValueError(f'Unexpected SSH cleanup at {image.site(caller, site)}')
            # The only reachable cleanup edge is the inlined wait, conditional
            # on this task having produced a deferred deletion obligation.
            result.setdefault(function.label(), {})[hex(site - caller)] = {
                'target': image.label(target), 'max_active': 0,
            }
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image', type=Path)
    parser.add_argument('--spec', type=Path, help='Starting task roots and callback targets')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    spec = json.loads(args.spec.read_text()) if args.spec else {'roots': {'ssh': 'task@ssh.c'}}
    try:
        image = runpy.run_path(str(ANALYZER))['Image'](args.image)
        spec = add_providers(image, spec)
    except (OSError, ValueError, KeyError) as error:
        parser.exit(1, f'{args.image}: {error}\n')
    args.output.write_text(json.dumps(spec, indent=2) + '\n')


if __name__ == '__main__':
    main()
