#!/usr/bin/env python3
"""Trace and attribute the scheduler wake path's cache-line footprint under QEMU.

Measures every distinct 64-byte instruction and data cache line touched from
IRQ vector entry (PPI30 or SGI) to the ERET into the woken task, across three
wake paths on the eight-core latency-local-model:
  - timer_expiry: busy streaming core (CPU 4) woken by its local PPI30 timer
  - cross_core:   busy streaming core (CPU 5) woken by a cross-core SGI from CPU 0
  - idle_exit:    idle core (CPU 1) woken from WFI by its local PPI30 timer

Every line is attributed to its owner (vectors, irq_wrapper, gic,
scheduler_service, deadline_heap, owner_queue, switch, frame_save_restore,
tracing_accounting, fixture), its DWARF structure/field, and whether the line
is shared with other cores.
"""
import argparse
import bisect
import collections
import hashlib
import importlib.util
import json
import re
import subprocess
import sys
import time
from pathlib import Path

from elftools.elf.elffile import ELFFile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'checks'))
import harness  # noqa: E402
CACHE = Path.home() / '.cache/sunstoneos'
PLUGIN_HEADER = CACHE / 'host/qemu-plugin-10.2.1/qemu-plugin.h'
PLUGIN_HEADER_SHA256 = 'aebc639d01685893a9d71b9ef3afa7ea67e0be6a8959781c4057bd4974d05d4d'
LINE = 64
BUSY = 2

DIAGNOSTIC_FILES = (
    'kernel/scheduler/latency_cause.c',
    'kernel/scheduler/latency_trace.c',
    'kernel/scheduler/latency_pmu.c',
    'kernel/scheduler/service_cycles.c',
    'runtime/latency.c',
    'runtime/latency_irq.c',
    'runtime/latency_restore.c',
    'runtime/obs-account.c',
)

DIAGNOSTIC_FUNCS = (
    'ss_latency_',
    'ss_sched_trace_',
    'ss_wake_seg_',
    'ss_sched_pmu_',
    'ss_account_',
    '__wrap_vApplicationIRQHandler',
)

PATHS = {
    'timer_expiry': {'core': 4, 'phase': BUSY, 'expected_intids': {30}},
    'cross_core':   {'core': 5, 'phase': BUSY, 'expected_intids': {0, 1, 2, 3}},
    'idle_exit':    {'core': 1, 'phase': BUSY, 'expected_intids': {30}},
}


def load_tick_footprint():
    spec = importlib.util.spec_from_file_location('tick_footprint', ROOT / 'tools/tick-footprint.py')
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def build_plugin(out: Path) -> Path:
    if hashlib.sha256(PLUGIN_HEADER.read_bytes()).hexdigest() != PLUGIN_HEADER_SHA256:
        raise SystemExit(f'{PLUGIN_HEADER}: not the QEMU 10.2.1 plugin header')
    plugin = out / 'wake-footprint.so'
    subprocess.run([
        'clang-21', '-shared', '-fPIC', '-O2', '-fvisibility=hidden', '-Wall', '-Werror',
        '-I', str(PLUGIN_HEADER.parent), '-I', str(ROOT / 'tools/qemu-plugin-glib'),
        str(ROOT / 'tools/qemu-tick-footprint.c'), '-o', str(plugin),
    ], check=True)
    return plugin


def elf_symbols(elf: Path):
    with open(elf, 'rb') as f:
        table = ELFFile(f).get_section_by_name('.symtab')
        found = {}
        for s in table.iter_symbols():
            if s['st_shndx'] != 'SHN_UNDEF' and s.name:
                found.setdefault(s.name, []).append((s['st_value'], s['st_size']))
        return found


def one_sym(found, name):
    rows = found.get(name, [])
    if len(rows) != 1:
        raise ValueError(f'{name}: expected 1 symbol, found {len(rows)}')
    return rows[0]


def find_irq_eret(elf: Path) -> int:
    """Find the ERET address at the end of FreeRTOS_IRQ_Handler's context-switch path."""
    out = subprocess.run(
        ['/usr/bin/llvm-objdump-21', '-d', '--disassemble-symbols=FreeRTOS_IRQ_Handler', str(elf)],
        capture_output=True, text=True, check=True,
    ).stdout
    erets = []
    for line in out.splitlines():
        m = re.match(r'^\s*([0-9a-f]+):\s+[0-9a-f]+\s+eret\b', line)
        if m:
            erets.append(int(m.group(1), 16))
    if not erets:
        raise RuntimeError('no eret found in FreeRTOS_IRQ_Handler')
    return erets[0]


def find_irq_ranges(elf: Path):
    """Identify sub-ranges inside FreeRTOS_IRQ_Handler (entry save vs GIC/dispatch vs switch save/restore)."""
    out = subprocess.run(
        ['/usr/bin/llvm-objdump-21', '-d', '--disassemble-symbols=FreeRTOS_IRQ_Handler', str(elf)],
        capture_output=True, text=True, check=True,
    ).stdout
    marks = {}
    for line in out.splitlines():
        m = re.match(r'^\s*([0-9a-f]+):\s+[0-9a-f]+\s+(.*)$', line)
        if not m:
            continue
        addr = int(m.group(1), 16)
        insn = m.group(2)
        if 'ICC_IAR1_EL1' in insn and 'iar' not in marks:
            marks['iar'] = addr
        elif 'ICC_EOIR1_EL1' in insn and 'eoir' not in marks:
            marks['eoir'] = addr
        elif 'ssKernelOwnerIRQExit' in insn and 'owner_exit' not in marks:
            marks['owner_exit'] = addr
        elif 'vTaskSwitchContext' in insn and 'switch_call' not in marks:
            marks['switch_call'] = addr
        elif 'ICC_PMR_EL1' in insn and 'pmr_restore' not in marks:
            marks['pmr_restore'] = addr
        elif 'ss_latency_mask_close' in insn and 'diag_mask_close' not in marks:
            marks['diag_mask_close'] = addr
        elif 'CNTVCT_EL0' in insn and 'diag_cntvct' not in marks:
            marks['diag_cntvct'] = addr
    return marks


def classify_owner(func: str, loc: str, pc: int, irq_base: int, irq_end: int, irq_marks: dict) -> str:
    if any(func.startswith(p) for p in DIAGNOSTIC_FUNCS) or any(d in loc for d in DIAGNOSTIC_FILES):
        return 'tracing_accounting'
    if func == '_freertos_vector_table' or 'vector' in func:
        return 'vectors'
    if func == 'FreeRTOS_IRQ_Handler' or (irq_base <= pc < irq_end):
        iar = irq_marks.get('iar', irq_base)
        eoir = irq_marks.get('eoir', irq_base)
        owner_exit = irq_marks.get('owner_exit', irq_base)
        switch_call = irq_marks.get('switch_call', irq_end)
        if pc in (iar, eoir):
            return 'gic'
        if pc < iar:
            return 'frame_save_restore'
        if pc < owner_exit + 4:
            return 'irq_wrapper'
        if pc < switch_call:
            return 'frame_save_restore'
        if pc == switch_call:
            return 'switch'
        return 'frame_save_restore'
    if func in ('vApplicationIRQHandler', '__real_vApplicationIRQHandler',
                'FreeRTOS_SGI_Handler', 'ss_kernel_local_timer_irq'):
        return 'irq_wrapper'
    if 'gic' in func.lower() or 'irq_table' in loc:
        return 'gic'
    if func.startswith('ss_deadline_') or func in ('ssKernelExpired', 'ssKernelCancel'):
        return 'deadline_heap'
    if func.startswith('ss_owner_') or func in ('ssKernelInspect', 'ssKernelMakeReady'):
        return 'owner_queue'
    if func in ('vTaskSwitchContext', 'ssKernelSwitch', 'ssKernelPullIdle', 'ssKernelBandSet',
                'os_space_switch_in', 'ssKernelPullTargets'):
        return 'switch'
    if func.startswith(('ssKernel', 'ss_control_', 'ss_notification_', 'vPort', 'xPort', 'ulPort', 'pxPort')):
        return 'scheduler_service'
    if 'apps/latency/' in loc:
        return 'fixture'
    return 'scheduler_service'


def is_diagnostic_site(func: str, loc: str, pc: int, irq_marks: dict) -> bool:
    if any(func.startswith(p) for p in DIAGNOSTIC_FUNCS) or any(d in loc for d in DIAGNOSTIC_FILES):
        return True
    # The latency-asm patch inserts a call to ss_latency_mask_close and a CNTVCT_EL0 stamp
    # inside FreeRTOS_IRQ_Handler (portRESTORE_CONTEXT).
    if func == 'FreeRTOS_IRQ_Handler':
        dmc = irq_marks.get('diag_mask_close')
        if dmc and dmc - 0x18 <= pc <= dmc + 0x0c:
            return True
        dcv = irq_marks.get('diag_cntvct')
        if dcv and dcv - 0x20 <= pc <= dcv + 0x04:
            return True
    return False


def classify_sharing(field: str, unit: str, core: int) -> str:
    """Classify whether a 64-byte data line is private to this core, read-mostly, or cross-core shared."""
    if field.startswith('exception stack') or 'wake_stack[' in field or 'load_stack[' in field or 'uxIdleTaskStacks[' in field:
        return 'private'
    if 'ssKernelCPUs[' in field:
        if '.inbox' in field or '.outbox' in field:
            return 'shared_cross_core_mailbox'
        if '.consumed' in field or '.slice_deadline' in field or '.pull_targets' in field or '.pull_requests' in field or '.published' in field:
            return 'shared_cross_core_rw'
        return 'private_per_core'
    if field.startswith('xPortCoreStates[') or field.startswith('pxCurrentTCBs['):
        return 'private_per_core'
    if any(field.startswith(g) for g in (
        'ullPortInterruptNestings', 'ullPortYieldRequired', 'ullCriticalNestings',
        'ullPortTaskHasFPUContext', 'ssKernelIdleMask', 'ssKernelControl', 'qemu_smp_sgis',
    )):
        if field.startswith('ssKernelControl.gate') or field.startswith('ssKernelIdleMask'):
            return 'shared_global_rw'
        if field.startswith('ssKernelControl.slot'):
            return 'shared_cross_core_rw'
        return 'shared_false_sharing'
    if field.startswith('ssKernelTimebase') or field.startswith('xSchedulerRunning') or field.startswith('ssKernelBackend'):
        return 'shared_read_mostly'
    if field.startswith('ssKernelTasks['):
        if '.owner' in field or '.execution' in field or '.outcome' in field or '.notification' in field:
            return 'shared_task_state'
        return 'private_per_core'
    if field.startswith('task control block:') or field.startswith('xIdleTaskHandles'):
        return 'private_per_core'
    if field.startswith('wake['):
        return 'shared_fixture_slot'
    if field.startswith('phase') or field.startswith('wake_task') or field.startswith('load_task'):
        return 'shared_read_mostly'
    if any(d in unit for d in DIAGNOSTIC_FILES):
        return 'diagnostic'
    return 'shared_other'


def run_trace(elf: Path, plugin: Path, qemu: Path, out: Path, path_name: str, core: int,
              phase_val: int, windows: int, timeout_s: float = 120.0) -> Path:
    found = elf_symbols(elf)
    vec_base = one_sym(found, '_freertos_vector_table')[0]
    el0_irq = vec_base + 0x480
    el1_sp0_irq = vec_base + 0x080
    el1_spx_irq = vec_base + 0x280
    eret_addr = find_irq_eret(elf)
    cancel_addr = one_sym(found, 'Exit_IRQ_No_Context_Switch')[0]
    phase_addr = one_sym(found, 'phase')[0]
    worker, worker_size = one_sym(found, 'load_worker')
    irq_handler = one_sym(found, '__real_vApplicationIRQHandler')[0] if '__real_vApplicationIRQHandler' in found else one_sym(found, 'vApplicationIRQHandler')[0]
    owner_exit = one_sym(found, 'ssKernelOwnerIRQExit')[0]
    switch_fn = one_sym(found, 'vTaskSwitchContext')[0]

    trace = out / f'wake-{path_name}-core{core}.txt'
    trace.unlink(missing_ok=True)
    plugin_args = [
        f'begin={el0_irq:x}',
        f'begin={el1_sp0_irq:x}',
        f'begin={el1_spx_irq:x}',
        f'end={eret_addr:x}',
        f'cancel={cancel_addr:x}',
        f'core={core}',
        f'phase={phase_addr:x}',
        f'value={phase_val}',
        'phase_mode=store',
        'inclusive=1',
        f'windows={windows}',
        f'skip={worker:x}-{worker + worker_size:x}',
        f'mark={irq_handler:x}',
        f'mark={owner_exit:x}',
        f'mark={switch_fn:x}',
        f'out={trace}',
    ]
    command = [
        str(qemu), '-machine', 'virt,gic-version=3,secure=off,virtualization=off',
        '-accel', 'tcg,thread=single', '-icount', 'shift=0,sleep=off', '-cpu', 'cortex-a55',
        '-smp', '8', '-m', '128M', '-nographic', '-monitor', 'none',
        '-semihosting-config', 'enable=on,target=native',
        '-device', f'loader,file={elf},cpu-num=0',
        '-plugin', ','.join([str(plugin)] + plugin_args),
    ]
    log_path = out / f'qemu-{path_name}.log'
    # The guest is stopped once the plugin has written every window, so it runs under the harness, which runs it again after
    # a boot-stage failure or a kill.
    harness.until_booted(lambda: launch(command, trace, log_path, windows, timeout_s), lambda log: log)
    return trace


def launch(command, trace: Path, log_path: Path, windows: int, timeout_s: float) -> str:
    """One QEMU run that ends when the trace holds `windows` windows; returns the console log."""
    trace.unlink(missing_ok=True)
    with log_path.open('w') as log:
        proc = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT, text=True)
        started = time.monotonic()
        stopped = False
        try:
            while proc.poll() is None:
                if time.monotonic() - started > timeout_s:
                    proc.kill()
                    raise subprocess.TimeoutExpired(command, timeout_s)
                if not stopped and trace.is_file():
                    n_w = sum(1 for line in trace.read_text().splitlines()
                              if line.startswith('W ') and len(line.split()) == 2)
                    if n_w >= windows:
                        proc.terminate()
                        stopped = True
                time.sleep(0.2)
        finally:
            if proc.poll() is None:
                proc.kill()
            proc.wait()
    return log_path.read_text()


def analyze_wake_trace(tf, elf: Path, trace: Path, core: int, expected_intids: set):
    found = elf_symbols(elf)
    irq_handler = one_sym(found, '__real_vApplicationIRQHandler')[0] if '__real_vApplicationIRQHandler' in found else one_sym(found, 'vApplicationIRQHandler')[0]
    irq_base, irq_size = one_sym(found, 'FreeRTOS_IRQ_Handler')
    irq_marks = find_irq_ranges(elf)
    stacks = tf.symbol(elf, '__exception_stacks')
    variables = tf.load_variables(elf)
    starts = [v[0] for v in variables]
    functions = tf.function_starts(elf)

    def resolve(addr):
        i = bisect.bisect_right(starts, addr) - 1
        while i >= 0:
            base, size, name, unit, vtype = variables[i]
            if base <= addr < base + max(size, 1):
                return f'{tf.label_of(name, vtype)}{tf.field_path(vtype, addr - base)}', unit
            if base + max(size, 1) <= addr and addr - base > 1 << 24:
                break
            i -= 1
        return '?', '?'

    def relative_line(pc):
        start = functions[max(bisect.bisect_right(functions, pc) - 1, 0)]
        return start, (pc - start) // LINE

    windows = tf.parse(trace)
    matching = []
    for w in windows:
        intids = [r[2] for r in w if r[0] == 'M' and r[1] == irq_handler and r[2] is not None]
        if intids and intids[0] in expected_intids:
            matching.append((intids[0], w))
    if not matching:
        raise ValueError(f'{trace}: no matching wake windows for intids {sorted(expected_intids)} (total windows={len(windows)})')

    pcs = sorted({r[1] for _, w in matching for r in w if r[0] != 'M'})
    where = tf.symbolize(elf, pcs)

    per_window = []
    for intid, w in matching:
        code_lines = collections.OrderedDict()
        code_rel = collections.OrderedDict()
        data_lines = collections.OrderedDict()
        insns_prod = 0
        insns_diag = 0
        insns_by_owner = collections.Counter()
        prev_diag_pc = False

        for rec in w:
            if rec[0] == 'M':
                continue
            pc = rec[1]
            func, loc = where.get(pc, ('?', '?'))
            diag_pc = is_diagnostic_site(func, loc, pc, irq_marks)
            if func in ('memset', 'memcpy', 'memmove') and prev_diag_pc:
                diag_pc = True
            owner = 'tracing_accounting' if diag_pc else classify_owner(func, loc, pc, irq_base, irq_base + irq_size, irq_marks)
            if rec[0] == 'I':
                prev_diag_pc = diag_pc
                if diag_pc:
                    insns_diag += 1
                else:
                    insns_prod += 1
                insns_by_owner[owner] += 1
                cline = pc // LINE * LINE
                entry = code_lines.setdefault(cline, {'owners': collections.OrderedDict(), 'funcs': collections.OrderedDict(), 'diag_only': True})
                entry['owners'][owner] = entry['owners'].get(owner, 0) + 1
                entry['funcs'][func] = entry['funcs'].get(func, 0) + 1
                if not diag_pc:
                    entry['diag_only'] = False
                rel = relative_line(pc)
                rentry = code_rel.setdefault(rel, {'owner': owner, 'func': func, 'diag_only': True})
                if not diag_pc:
                    rentry['diag_only'] = False
                continue

            kind, pc, addr, size = rec
            field, unit = resolve(addr)
            if field == '?' and stacks and addr >= stacks:
                field = f'exception stack +{addr - stacks:#x}'
            diag_data = diag_pc or any(d in unit for d in DIAGNOSTIC_FILES)
            # Fixture hooks inside wake (ss_latency_current_set, ss_latency_deadline_ready)
            # are measurement hooks on the latency image, not production scheduler work.
            if 'apps/latency/' in loc or 'apps/latency/' in unit:
                if func in ('ss_latency_current_set', 'ss_latency_deadline_ready', 'ss_latency_task_ready', 'admitted'):
                    diag_data = True
                    owner = 'tracing_accounting'
            sharing = classify_sharing(field, unit, core)
            for dline in {addr // LINE * LINE, (addr + size - 1) // LINE * LINE}:
                de = data_lines.setdefault(dline, {
                    'reads': 0, 'writes': 0, 'diag_only': True,
                    'first_owner': owner, 'owners': collections.OrderedDict(),
                    'sharing': sharing, 'fields': collections.OrderedDict(),
                })
                de['writes' if kind == 'W' else 'reads'] += 1
                if not diag_data:
                    if de['diag_only']:
                        de['first_owner'] = owner
                        de['sharing'] = sharing
                    de['diag_only'] = False
                de['owners'][owner] = de['owners'].get(owner, 0) + 1
                de['fields'].setdefault(field, f'{func} {loc.rsplit("/", 1)[-1]}')

        prod_data = {k: v for k, v in data_lines.items() if not v['diag_only']}
        prod_code = {k: v for k, v in code_lines.items() if not v['diag_only']}
        prod_code_rel = {k: v for k, v in code_rel.items() if not v['diag_only']}
        per_window.append({
            'intid': intid,
            'insns_total': insns_prod + insns_diag,
            'insns_prod': insns_prod,
            'insns_diag': insns_diag,
            'insns_by_owner': dict(insns_by_owner),
            'code_lines_total': len(code_lines),
            'code_lines_prod': len(prod_code),
            'code_lines_rel_prod': len(prod_code_rel),
            'data_lines_total': len(data_lines),
            'data_lines_prod': len(prod_data),
            'code_lines': code_lines,
            'data_lines': data_lines,
        })

    # Pick median window by production data lines, then total lines, and also report max.
    order = sorted(range(len(per_window)), key=lambda i: (per_window[i]['data_lines_prod'], per_window[i]['code_lines_prod']))
    rep = per_window[order[len(order) // 2]]
    max_data_prod = max(w['data_lines_prod'] for w in per_window)
    max_data_total = max(w['data_lines_total'] for w in per_window)
    max_code_prod = max(w['code_lines_prod'] for w in per_window)
    max_code_rel_prod = max(w['code_lines_rel_prod'] for w in per_window)
    max_code_total = max(w['code_lines_total'] for w in per_window)

    # Summarize representative window by owner and by structure
    data_by_owner_prod = collections.Counter()
    data_by_owner_all = collections.Counter()
    data_by_sharing_prod = collections.Counter()
    data_by_struct_prod = collections.Counter()
    code_by_owner_prod = collections.Counter()
    code_by_owner_all = collections.Counter()

    data_detail = []
    for line_addr, de in rep['data_lines'].items():
        first_field = next(iter(de['fields']))
        struct_key = first_field.split('.')[0].split('[')[0].split(' +')[0]
        if first_field.startswith('task control block:'):
            struct_key = 'task control block'
        owner = 'tracing_accounting' if de['diag_only'] else de['first_owner']
        data_by_owner_all[owner] += 1
        if not de['diag_only']:
            data_by_owner_prod[owner] += 1
            data_by_sharing_prod[de['sharing']] += 1
            data_by_struct_prod[struct_key] += 1
        data_detail.append({
            'line': hex(line_addr),
            'prod': not de['diag_only'],
            'owner': owner,
            'sharing': de['sharing'],
            'struct': struct_key,
            'reads': de['reads'],
            'writes': de['writes'],
            'fields': [{'field': k, 'first_site': v} for k, v in de['fields'].items()],
        })

    code_detail = []
    for line_addr, ce in rep['code_lines'].items():
        if ce['diag_only']:
            owner = 'tracing_accounting'
        else:
            owner = next((o for o in ce['owners'] if o != 'tracing_accounting'), next(iter(ce['owners'])))
        code_by_owner_all[owner] += 1
        if not ce['diag_only']:
            code_by_owner_prod[owner] += 1
        code_detail.append({
            'line': hex(line_addr),
            'prod': not ce['diag_only'],
            'owner': owner,
            'funcs': list(ce['funcs'].keys()),
        })

    # Per-structure max across all windows (for budgeting!)
    max_by_struct = collections.Counter()
    for w in per_window:
        local = collections.Counter()
        for de in w['data_lines'].values():
            if de['diag_only']:
                continue
            first_field = next(iter(de['fields']))
            struct_key = 'task control block' if first_field.startswith('task control block:') else first_field.split('.')[0].split('[')[0].split(' +')[0]
            local[struct_key] += 1
        for k, v in local.items():
            if v > max_by_struct[k]:
                max_by_struct[k] = v

    return {
        'windows': len(per_window),
        'intid': rep['intid'],
        'insns': {
            'total': rep['insns_total'],
            'prod': rep['insns_prod'],
            'diag': rep['insns_diag'],
            'by_owner': rep['insns_by_owner'],
        },
        'code_lines': {
            'prod_median': rep['code_lines_prod'],
            'prod_max': max_code_prod,
            'prod_rel_median': rep['code_lines_rel_prod'],
            'prod_rel_max': max_code_rel_prod,
            'total_median': rep['code_lines_total'],
            'total_max': max_code_total,
            'by_owner_prod': dict(code_by_owner_prod),
            'by_owner_all': dict(code_by_owner_all),
        },
        'data_lines': {
            'prod_median': rep['data_lines_prod'],
            'prod_max': max_data_prod,
            'total_median': rep['data_lines_total'],
            'total_max': max_data_total,
            'by_owner_prod': dict(data_by_owner_prod),
            'by_owner_all': dict(data_by_owner_all),
            'by_sharing_prod': dict(data_by_sharing_prod),
            'by_struct_prod_median': dict(data_by_struct_prod),
            'by_struct_prod_max': dict(max_by_struct),
        },
        'data_detail': data_detail,
        'code_detail': code_detail,
    }


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--elf', required=True, type=Path)
    p.add_argument('--output', required=True, type=Path)
    p.add_argument('--qemu', type=Path, default=CACHE / 'host/usr/bin/qemu-system-aarch64')
    p.add_argument('--windows', type=int, default=32)
    p.add_argument('--paths', nargs='+', default=['timer_expiry', 'cross_core', 'idle_exit'])
    args = p.parse_args()

    args.output.mkdir(parents=True, exist_ok=True)
    plugin = build_plugin(args.output)
    tf = load_tick_footprint()

    report = {'elf': str(args.elf), 'paths': {}}
    for name in args.paths:
        cfg = PATHS[name]
        trace = run_trace(args.elf, plugin, args.qemu, args.output, name,
                          cfg['core'], cfg['phase'], args.windows)
        res = analyze_wake_trace(tf, args.elf, trace, cfg['core'], cfg['expected_intids'])
        report['paths'][name] = res
        print(f"=== {name} (core {cfg['core']}, intid {res['intid']}, {res['windows']} windows) ===")
        print(f"  insns: prod={res['insns']['prod']} diag={res['insns']['diag']} total={res['insns']['total']}")
        print(f"  I-lines: prod={res['code_lines']['prod_median']} (max {res['code_lines']['prod_max']}, rel {res['code_lines']['prod_rel_median']}), total={res['code_lines']['total_median']} (max {res['code_lines']['total_max']})")
        print(f"  D-lines: prod={res['data_lines']['prod_median']} (max {res['data_lines']['prod_max']}), total={res['data_lines']['total_median']} (max {res['data_lines']['total_max']})")
        print(f"  D-lines prod by owner:   {res['data_lines']['by_owner_prod']}")
        print(f"  D-lines prod by sharing: {res['data_lines']['by_sharing_prod']}")
        print(f"  D-lines prod by struct:  {res['data_lines']['by_struct_prod_median']}")
        print(f"  I-lines prod by owner:   {res['code_lines']['by_owner_prod']}")

    (args.output / 'wake-footprint.json').write_text(json.dumps(report, indent=1) + '\n')


if __name__ == '__main__':
    main()
