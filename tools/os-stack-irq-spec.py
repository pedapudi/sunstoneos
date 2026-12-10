#!/usr/bin/env python3
"""Resolve the native OS IRQ routes and driver callbacks in the linked stack graph."""

import re
import struct
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CALL = re.compile(r'(.+)\+(0x[0-9a-f]+) \(([^:()]+):(\d+)\): unresolved (?:br|blr) ')
ROUTE = struct.Struct('<HBB4xQ')  # struct a733_irq_route, platform/a733-smp-cached/irq_table.h
UART = (
    'apps/os/serial.c',
    'apps/os/bluetooth.c',
    'drivers/uart/a733_uart_platform.c',
)


def irq_routes(image):
    """Return (INTID, core, stored priority, handler-field offset) for each linked route."""
    name = 'a733_irq_routes'
    if not image.names.get(name):
        return []
    table = image.immutable_table(name)
    count, = struct.unpack('<I', image.read(image.immutable_table('a733_irq_route_count'), 0, 4))
    if count * ROUTE.size != table.size:
        raise ValueError(f'{name}: array size differs from the linked route count')
    routes = []
    for index, (intid, core, priority, target) in enumerate(ROUTE.iter_unpack(image.read(table, 0, table.size))):
        if target not in image.functions:
            raise ValueError(f'{name}[{index}]: IRQ handler is not a sized function')
        routes.append((intid, core, priority, index * ROUTE.size + 8))
    if len({intid for intid, _, _, _ in routes}) != count:
        raise ValueError(f'{name}: duplicate linked interrupt ID')
    return routes


def names_in(image, file, names):
    labels = [f'{name}@{Path(file).name}' for name in names]
    return [label for label in labels if any(symbol.address in image.functions
            for symbol in image.names.get(label, ()))]


def registration(root, file, declaration):
    matches = re.findall(declaration, (root / file).read_text())
    if len(matches) != 1:
        raise ValueError(f'{file}: expected a single IRQ callback registration matching {declaration}')
    return (matches[0],) if isinstance(matches[0], str) else matches[0]


def device_registrations(image, root):
    i2c = 'apps/os/i2c.c'
    i2c_read, i2c_write = registration(root, i2c, r'\(struct a733_i2c_io\)\{\s*(\w+)\s*,\s*(\w+)\s*,')
    backend = 'platform/a733/gpu_backend.c'
    gpu_mask, = registration(root, backend, r'\(struct pvr_gpu_service_irq_ops\)\{\s*(\w+)\s*,')
    gpu_ack, = registration(root, backend, r'c->job_irq_ack\s*=\s*(\w+)\s*;')
    gpu_now, = registration(root, backend, r'c->job_now\s*=\s*(\w+)\s*;')
    npu = 'drivers/npu/npu_runtime_queue.c'
    npu_irq, = registration(root, npu, r'\(struct npu_service_direct\)\{\s*(\w+)\s*,')
    npu_ops = registration(root, npu, r'struct npu_queue_ops\s+\w+\s*=\s*\{([^}]+)\}')
    npu_ops = [name.strip() for name in npu_ops[0].split(',')]
    if len(npu_ops) != 4:
        raise ValueError(f'{npu}: queue callback registration differs from struct npu_queue_ops')
    power_ops = registration(root, npu, r'struct npu_idle_ops\s+\w+\s*=\s*\{([^}]+)\}')
    power_ops = [name.strip() for name in power_ops[0].split(',')]
    if len(power_ops) != 4:
        raise ValueError(f'{npu}: power callback registration differs from struct npu_idle_ops')
    npu_app = 'apps/os/npu-queue.c'
    progress, = registration(root, npu_app, r'\.progress_from_isr\s*=\s*(\w+)\s*;')
    quiet, = registration(root, npu_app, r'\.quiet\s*=\s*(\w+)\s*\}')
    app_ops = registration(root, npu_app, r'struct ss_npu_queue_backend\s+\w+\s*=\s*\{([^}]+)\}')
    app_ops = [name.strip() for name in app_ops[0].split(',')]
    if len(app_ops) != 12:
        raise ValueError(f'{npu_app}: callback registration differs from struct ss_npu_queue_backend')
    stream = 'drivers/uart/a733_uart_stream.c'
    stream_hook, = registration(root, stream, r'->cause_hook\s*=\s*(\w+)\s*;')
    serial = 'apps/os/serial.c'
    early, = registration(root, serial, r'->stream\.early\s*=\s*(\w+)\s*;')
    uart = {'read32': [], 'write32': [], 'now_us': []}
    for file in UART:
        ops = registration(root, file, r'struct a733_uart_ops\s+\w+\s*=\s*\{\s*(\w+)\s*,\s*(\w+)\s*,\s*(\w+)\s*\}')
        for field, target in zip(uart, ops):
            uart[field].extend(names_in(image, file, (target,)))
    return {
        'drivers/i2c/a733_i2c_bus.c': {
            '->io.read(': names_in(image, i2c, (i2c_read,)),
            '->io.write(': names_in(image, i2c, (i2c_write,)),
        },
        'drivers/uart/a733_uart.c': {
            **{f'->ops.{field}(': targets for field, targets in uart.items()},
            '->cause_hook(': names_in(image, stream, (stream_hook,)),
        },
        'drivers/gpu/pvr_gpu_service.c': {
            '->config.irq.mask(': names_in(image, backend, (gpu_mask,)),
            '->config.job_irq_ack(': names_in(image, backend, (gpu_ack,)),
        },
        'drivers/gpu/pvr_compute_queue.c': {
            '->config.job_now(': names_in(image, backend, (gpu_now,)),
        },
        'platform/a733/npu_irq.c': {
            '->direct->irq(': names_in(image, npu, (npu_irq,)),
        },
        'drivers/npu/npu_queue.c': {
            f'->ops.{field}(': names_in(image, npu, (target,))
            for field, target in zip(('validate', 'start', 'complete', 'notify_from_isr'), npu_ops)
        },
        'drivers/npu/npu_idle.c': {
            f'->ops.{field}(': names_in(image, npu, (target,))
            for field, target in zip(('read', 'write', 'now', 'health'), power_ops)
        },
        npu: {
            '->progress_from_isr(': names_in(image, npu_app, (progress,)),
            '->power_config.quiet(': [quiet] if image.names.get(quiet) else [],
        },
        'runtime/npu_app_queue.c': {
            f'->backend.{field}(': names_in(image, npu_app, (app_ops[index],))
            for field, index in (('start', 5), ('finish', 6), ('notify', 9))
        },
        stream: {'->early(': names_in(image, serial, (early,))},
    }


def complete_irq_spec(image, spec, depths, *, root=ROOT):
    """Extend spec with IRQ routes and linked native driver registrations."""
    mappings = spec.setdefault('indirect', {})
    handler = 'FreeRTOS_IRQ_Handler'
    if image.names.get(handler):
        exception_frames = spec.setdefault('exception_frames', [])
        if handler not in exception_frames:
            exception_frames.append(handler)
    routes = irq_routes(image)
    if routes:
        dispatch = image.target('a733_irq_table_dispatch')
        calls = [i for i in image.instructions(image.functions[dispatch]) if i.mnemonic == 'blr']
        if len(calls) != 1:
            raise ValueError('expected one callback in a733_irq_table_dispatch')
        mappings.setdefault('a733_irq_table_dispatch', {})[hex(calls[0].address - dispatch)] = [
            {'table': 'a733_irq_routes', 'offset': offset} for _, _, _, offset in routes]
    callbacks = device_registrations(image, root)
    files = {file: (root / file).read_text().splitlines() for file in callbacks}
    while True:
        report = depths(image, spec)
        resolved = False
        for diagnostic in report.values():
            for error in diagnostic.get('errors', ()):
                call = CALL.match(error)
                if not call:
                    # Clang can merge call sites and drop their source line.
                    # For these routines all registered targets bound them.
                    merged = re.match(r'(npu_queue_irq|ss_npu_queue_service_progress)\+(0x[0-9a-f]+): unresolved (?:br|blr) ', error)
                    if merged:
                        files_by_caller = {'npu_queue_irq': 'drivers/npu/npu_queue.c',
                                           'ss_npu_queue_service_progress': 'runtime/npu_app_queue.c'}
                        caller, offset = merged.groups()
                        sites = mappings.setdefault(caller, {})
                        targets = sorted({target for targets in callbacks[files_by_caller[caller]].values()
                                          for target in targets})
                        if targets and offset not in sites:
                            sites[offset] = targets
                            resolved = True
                    continue
                caller, offset, filename, number = call.groups()
                file = next((file for file in files if file.endswith('/' + filename) or
                             filename.endswith('/' + file) or file == filename), None)
                if not file:
                    continue
                source = files[file]
                line_number = int(number)
                line = source[line_number - 1] if 0 < line_number <= len(source) else ''
                targets = [target for expr, targets in callbacks[file].items() if expr in line for target in targets]
                if targets and offset not in mappings.setdefault(caller, {}):
                    mappings[caller][offset] = targets
                    resolved = True
        if not resolved:
            return spec, report
