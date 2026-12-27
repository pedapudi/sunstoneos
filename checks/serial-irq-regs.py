#!/usr/bin/env python3
"""Show that the serial class interrupt handlers of a linked OS image use no floating-point or vector register.

The handlers os_serial_irq_* (apps/os/serial.c) and everything they reach (the stream engine, the UART driver and its port
table, the interrupt-controller helpers, the wake-up of the application task) are C, and every OS image's C sources are built
with -mgeneral-regs-only (the compile options of sunstone-os-settings in cmake/sunstone-os-core.cmake). A handler that preempts a task therefore needs none of the task's FP/SIMD state saved or
restored for it. The check reads the disassembly of the linked ELF, walks the call graph from every handler present in the
image through direct calls and tail calls, and fails on any instruction in a reached function that names a vector or FP
register (v0..v31, q, d, s, b, h of those), an FP or SIMD mnemonic, or the FP control and status registers. Calls through a
function pointer have explicit roots for UART I/O, stream notifications and scheduler hooks. The check rejects indirect
calls outside the listed callers.

The default image keeps the FP save on interrupt entry; this check is the evidence that the serial handlers would not need it.

Usage: serial-irq-regs.py --image ELF --output DIR"""
import argparse
import bisect
import json
import re
import shutil
import subprocess
from pathlib import Path

GATE_RUNS = [['--image', '{elf:ret-serial}', '--output', '{output}']]
UNIT = '/apps/os/serial.c'
# The UART register callbacks, receive callbacks and the serial owner they wake.
CALLBACKS = ('uart_read', 'uart_write', 'uart_now', 'stream_cause', 'stream_first_rx', 'early_wake')
# Calls through a pointer in the reached set, and where each one goes.
# - The UART driver reads and writes registers and the clock through its ops table (a733_uart_*, service and the helpers
#   beside them); serial.c fills the table with uart_read, uart_write and uart_now, which are roots.
# - The scheduler's notification path (ss_control_*, consume, unlock, ss_owner_*, ss_deadline_expire, ss_notification_apply)
#   calls through these tables, each filled once in kernel/scheduler/freertos.c: struct ss_control_ops (ssKernelInitialize: prepare, pause, apply,
#   deferred, detach, adopt, drained, retired, dispatch), struct ss_owner_backend (ssKernelBackend: sgi, publish; barrier, wait
#   and event are NULL and the owner code uses its architectural defaults), the registry retirement callback
#   (ssKernelRetirement), the notification owner_wake (ssKernelNotificationWake), and the callbacks that
#   ss_deadline_expire and ss_owner_drain receive from the scheduler loop (ssKernelExpired, ssKernelInspect). KERNEL_HOOKS names every function
#   assigned there. Idle pull reaches publish_and_unlock through ss_control_publish. Both publication APIs pass
#   ssKernelMutate as the mutation callback. The inlined hint calls ssKernelBackend.sgi (ssKernelSGI).
#   These targets are roots. They must exist in the image (a renamed hook fails the check instead of dropping out of
#   the walk), and their bodies are scanned like the rest. An indirect call from any other function fails.
INDIRECT_DRIVER = ('stream_cause', 'stream_first_rx', 'a733_uart_', 'service', 'read_reg', 'write_reg', 'fifo_read', 'fifo_write', 'clock_ok')
INDIRECT_KERNEL = ('ss_control_', 'ss_notification_apply', 'ss_owner_', 'ss_deadline_expire', 'consume', 'unlock')
PUBLISH_HOOKS = ('ssKernelMutate', 'ssKernelSGI')
KERNEL_HOOKS = ('ssKernelControlPrepare', 'ssKernelControlPause', 'ssKernelApply', 'ssKernelControlDeferred', 'ssKernelDetach',
                'ssKernelAdopt', 'ssKernelDrained', 'ssKernelRetired', 'ssKernelDispatch', 'ssKernelPublishSGI',
                'ssKernelRetirement', 'ssKernelNotificationWake', 'ssKernelExpired', 'ssKernelInspect') + PUBLISH_HOOKS
# The C library's heap grows from the memory service (runtime_heap_grow, which waits for the service) only when sbrk is asked
# for more (runtime/newlib.c adjust_heap: a positive change). The kernel hooks reach sbrk through free's trim
# (_malloc_trim_r: sbrk(0) and a negative change), which never grows, so the walk follows runtime_heap_grow only when it
# reaches a caller that asks for more: the allocator's _malloc_r.
GROWTH, GROWERS = 'runtime_heap_grow', ('_malloc_r',)
FP_REGISTER = re.compile(r'(?<![A-Za-z0-9_#.])[vqdsbh](?:[0-9]|[12][0-9]|3[01])(?![A-Za-z0-9_])')
FP_MNEMONIC = re.compile(r'^(f[a-z0-9]+|ld[1-4]r?|st[1-4]|ins|dup|umov|smov|movi|mvni|cnt|addv|uaddlv|bsl|bit|bif|zip[12]|uzp[12]|trn[12]|ext|tbl|tbx|shl|ushr|sshr|xtn2?|aes[a-z0-9]*|sha[0-9a-z]+|pmull2?)$')
FP_SYSREG = re.compile(r'\b(fpcr|fpsr|fpexc32_el2|cpacr_el1|cptr_el2|cptr_el3)\b')
DIRECT = re.compile(r'^(bl|b)\s+0x([0-9a-f]+)\b')


def objdump():
    for candidate in (shutil.which('llvm-objdump-21'), shutil.which('llvm-objdump'),
                      str(Path.home() / '.cache/sunstoneos/host/usr/lib/llvm-21/bin/llvm-objdump')):
        if candidate and Path(candidate).exists():
            return candidate
    raise SystemExit('no llvm-objdump')


def functions(listing):
    """Function start address -> (name, [(mnemonic, operands)]); static functions of different files may share a name."""
    result, current = {}, None
    for line in listing.splitlines():
        header = re.match(r'^([0-9a-f]{16}) <([^>]+)>:$', line)
        if header:
            current = int(header.group(1), 16)
            result[current] = (header.group(2), [])
            continue
        if current is None:
            continue
        match = re.match(r'^\s*[0-9a-f]+:\s+(\S+)\s*(.*)$', line)
        if match:
            result[current][1].append((match.group(1), match.group(2).split('//')[0].strip()))
    return result


def uses_fp(mnemonic, operands):
    operand_text = re.sub(r'<[^>]*>', '', operands)
    return bool(FP_REGISTER.search(operand_text) or FP_SYSREG.search(operand_text) or
                (FP_MNEMONIC.match(mnemonic) and not mnemonic.startswith('b')))


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--image', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    a = p.parse_args()
    a.output.mkdir(parents=True, exist_ok=False)
    listing = subprocess.run([objdump(), '-d', '--no-show-raw-insn', str(a.image)], check=True, capture_output=True, text=True).stdout
    code = functions(listing)
    starts = sorted(code)
    def owner(address):
        """The function that contains address."""
        index = bisect.bisect_right(starts, address) - 1
        return starts[index] if index >= 0 else None
    roots = sorted(address for address, (name, _) in code.items() if name.startswith('os_serial_irq_'))
    assert roots, 'the image links no serial interrupt handler'
    names_present = {name for name, _ in code.values()}
    missing = [h for h in CALLBACKS + KERNEL_HOOKS if h not in names_present]
    assert not missing, f'hook targets are not in the image (renamed or not linked): {missing}'
    todo = list(roots) + [address for address, (name, _) in code.items() if name in CALLBACKS + KERNEL_HOOKS]
    reached, problems, indirect, growth = set(), [], [], []
    while todo:
        start = todo.pop()
        if start in reached or start not in code:
            continue
        reached.add(start)
        name, body = code[start]
        for mnemonic, operands in body:
            text = mnemonic + ' ' + operands
            direct = DIRECT.match(text)
            if direct:
                target = owner(int(direct.group(2), 16))
                if target is not None and target != start:
                    (growth if code.get(target, ('',))[0] == GROWTH else todo).append(target)
            elif mnemonic == 'blr':
                indirect.append((name, text))
            if uses_fp(mnemonic, operands):
                problems.append(f'{name}: {text}')
        if not todo and growth and any(code[r][0] in GROWERS for r in reached):
            todo, growth = growth, []
    names = sorted({code[start][0] for start in reached})
    hooks = []
    for function, text in indirect:
        if function.startswith(INDIRECT_KERNEL) or function == 'publish_and_unlock':
            hooks.append((function, text))
        elif not function.startswith(INDIRECT_DRIVER):
            problems.append(f'{function}: indirect call {text}')
    if sum(f == 'publish_and_unlock' for f, _ in hooks) > len(PUBLISH_HOOKS):
        problems.append('publish_and_unlock: additional indirect call requires review')
    # The scan is not blind: the same predicate finds FP and SIMD instructions in functions the handlers do not reach.
    elsewhere = sorted({name for start, (name, body) in code.items() if start not in reached and
                        any(uses_fp(m, o) for m, o in body)})
    assert elsewhere, 'no function outside the handlers uses an FP or SIMD register: the scan would be vacuous'
    record = {'roots': [code[r][0] for r in roots], 'reached': len(reached), 'functions': names, 'problems': problems,
              'indirect_calls': [f'{f}: {t}' for f, t in indirect], 'kernel_hook_callers': sorted({f for f, _ in hooks}), 'fp_functions_not_reached': len(elsewhere)}
    (a.output / 'serial-irq-regs.json').write_text(json.dumps(record, indent=1))
    if problems:
        raise SystemExit('FAIL serial handlers reach FP/SIMD or unexplained indirect calls:\n  ' + '\n  '.join(problems))
    print(f'PASS {len(roots)} serial interrupt handlers reach {len(reached)} functions; none uses a floating-point or vector '
          f'register ({len(indirect) - len(hooks)} indirect calls through the driver callbacks, {len(hooks)} scheduler hook calls, whose targets are all roots; the scan finds FP or SIMD use in {len(elsewhere)} functions the handlers do not reach)')


if __name__ == '__main__':
    main()
