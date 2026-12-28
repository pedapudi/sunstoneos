#!/usr/bin/env python3
"""Check the current-task layout in generated kernel sources and linked SMP images.

A patched kernel gives each core a 64-byte cache line. An unmodified
FreeRTOS kernel uses 8-byte entries. The port must use its kernel's stride.
Check generated sources in each --build directory, verify the array size
and alignment in the ELFs, and link kernel and port pairs with both strides
to confirm that the guards reject mismatches. See current-tcb-sources.py
for the independent scan of tracked sources.

    current-tcb-lines.py --clang CLANG --linker LD_LLD [--build DIR ...] [--elf ELF ...]
"""
import argparse
from pathlib import Path
import re
import subprocess
import sys
import tempfile

from elftools.elf.elffile import ELFFile

from current_tcb import scan

ROOT = Path(__file__).resolve().parents[1]
HEADER = ROOT / 'include/sunstone_current_tcb.h'
# The model build graph omits includes from the generated FreeRTOS sources.
CHECK_INPUTS = ['tools/gate_images.py', 'kernel/scheduler/freertos.c', 'checks/scheduler-partitioned-qemu-config/FreeRTOSConfig.h',
                'platform/a733-smp-cached/FreeRTOSConfig.h', 'platform/a733-smp-cached/freertos_tasks_c_additions.h']
GATE_RUNS = [['--clang', '/usr/lib/llvm-21/bin/clang', '--linker', '{cache}/host/usr/lib/llvm-21/bin/ld.lld',
              '--build', '{build:latency-cause-model}', '--build', '{build:scheduler-control-models}',
              '--elf', '{elf:sup}', '--elf', '{elf:ret-latency}']]


def line_bytes():
    return int(re.search(r'#define portCURRENT_TCB_LINE_BYTES (\d+)', HEADER.read_text()).group(1))


def layout_hits(elf):
    with open(elf, 'rb') as f:
        table = ELFFile(f).get_section_by_name('.symtab')
        current = table.get_symbol_by_name('pxCurrentTCBs') if table else None
        idle = table.get_symbol_by_name('xIdleTaskHandles') if table else None
        if not current:
            return None
        guards = {name for name in GUARDS if table.get_symbol_by_name(name)}
        return layout_problem(current[0]['st_value'], current[0]['st_size'],
                              idle[0]['st_size'] // 8 if idle else None, guards)


GUARDS = ('ss_current_tcb_layout_6', 'ss_current_tcb_port_6', 'ss_current_tcb_port_3')


def layout_problem(address, size, cores, guards):
    """The kernel's layout symbol decides the stride; the port's symbol must name the same one."""
    if 'ss_current_tcb_layout_6' in guards:
        step = line_bytes()
        if 'ss_current_tcb_port_6' not in guards:
            return 'a line-per-core kernel without a port built with shift 6'
        if address % step:
            return f'pxCurrentTCBs at {address:#x} does not start a {step}-byte line'
    elif 'ss_current_tcb_port_3' in guards:
        step = 8
    else:
        return 'pxCurrentTCBs without a current-task layout guard'
    if cores is None or size != cores * step:
        return f'pxCurrentTCBs holds {size} bytes, not {step} bytes for each of {cores} cores'
    return ''


def self_test():
    lines = {'ss_current_tcb_layout_6', 'ss_current_tcb_port_6'}
    assert layout_problem(0x41000000, 64, 8, lines) and layout_problem(0x41000020, 512, 8, lines)
    assert layout_problem(0x41000040, 512, 8, {'ss_current_tcb_layout_6', 'ss_current_tcb_port_3'})
    assert layout_problem(0x41000040, 512, 8, set()) and layout_problem(0x41000040, 512, 8, {'ss_current_tcb_port_3'})
    assert not layout_problem(0x41000040, 512, 8, lines)
    assert not layout_problem(0x41000008, 64, 8, {'ss_current_tcb_port_3'})


KERNEL_UNIT = '''#include "sunstone_current_tcb.h"
void *pxCurrentTCBs[ 8 * portCURRENT_TCB_STRIDE ] __attribute__( ( aligned( portCURRENT_TCB_BYTES ) ) );
portCURRENT_TCB_KERNEL_GUARD();
void *current( unsigned core ) { return portCURRENT_TCB( core ); }
'''
UPSTREAM_UNIT = '''void *pxCurrentTCBs[ 8 ];
void *current( unsigned core ) { return pxCurrentTCBs[ core ]; }
'''
PORT_UNIT = '''#include "sunstone_current_tcb.h"
   portCURRENT_TCB_PORT_GUARD
   .text
   .globl _start
_start:
   adrp x0, pxCurrentTCBs
   add x0, x0, :lo12:pxCurrentTCBs
   mrs x1, tpidr_el1
   add x0, x0, x1, lsl # portCURRENT_TCB_SHIFT
   ldr x0, [ x0 ]
   b current
'''


def link_pairs(clang, linker, work):
    """(case, expected to build, built) for every pairing of kernel kind and port shift."""
    def compile_unit(name, text, suffix, shift):
        source = work / f'{name}{suffix}'
        source.write_text(text)
        out = work / f'{name}-{shift}.o'
        r = subprocess.run([clang, '--target=aarch64-none-elf', '-march=armv8-a', '-ffreestanding', '-O2',
                            '-ffunction-sections', '-fdata-sections', f'-I{ROOT / "include"}',
                            f'-DportCURRENT_TCB_SHIFT={shift}', '-c', str(source), '-o', str(out)],
                           capture_output=True, text=True)
        return out if r.returncode == 0 else None

    def links(kernel, port):
        if kernel is None or port is None:
            return False
        r = subprocess.run([linker, '--gc-sections', '-e', '_start', '-Ttext=0x40000000', str(kernel), str(port),
                            '-o', str(work / 'pair.elf')], capture_output=True, text=True)
        return r.returncode == 0

    port = {shift: compile_unit('port', PORT_UNIT, '.S', shift) for shift in (3, 6)}
    assert port[3] and port[6], 'the port guard does not assemble'
    lines, upstream = compile_unit('kernel', KERNEL_UNIT, '.c', 6), compile_unit('upstream', UPSTREAM_UNIT, '.c', 3)
    assert lines and upstream, 'the kernel units do not compile'
    return [('line-per-core kernel with a shift-6 port', True, links(lines, port[6])),
            ('line-per-core kernel with a shift-3 port', False, links(lines, port[3])),
            ('unmodified kernel with a shift-3 port', True, links(upstream, port[3])),
            ('unmodified kernel with a shift-6 port', False, links(upstream, port[6])),
            ('line-per-core kernel compiled with shift 3', False,
             compile_unit('kernel', KERNEL_UNIT, '.c', 3) is not None)]


def generated(build):
    for pattern in ('freertos-*/*.c', 'freertos-*/*.S', 'latency/*.c', 'latency-ports/*/*.c', 'latency-ports/*/*.S'):
        for path in sorted(build.glob(pattern)):
            yield str(path), path


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--build', type=Path, action='append', default=[],
                        help='a configured build: scan its generated kernel and port sources and check its ELFs')
    parser.add_argument('--elf', type=Path, action='append', default=[], help='an image to check (repeatable)')
    parser.add_argument('--clang', required=True, help='clang that targets aarch64-none-elf')
    parser.add_argument('--linker', required=True, help='ld.lld')
    args = parser.parse_args()
    self_test()
    sources, failures = scan(file for build in args.build for file in generated(build))
    images = 0
    with tempfile.TemporaryDirectory() as work:
        pairs = link_pairs(args.clang, args.linker, Path(work))
    failures += [f'link pairing: {case} {"fails" if expected else "builds"}' for case, expected, built in pairs
                 if built != expected]
    elves = list(args.elf) + [p for b in args.build for p in sorted(b.glob('*.elf'))]
    for elf in elves:
        problem = layout_hits(elf)
        if problem is None:
            continue
        images += 1
        if problem:
            failures.append(f'{elf}: {problem}')
    for line in failures:
        print('FAIL ' + line)
    if failures:
        sys.exit(f'{len(failures)} places where two cores can share a pxCurrentTCBs line')
    if args.elf and not images:
        sys.exit('no --elf image defines pxCurrentTCBs')
    print(f'PASS current task layout in {sources} generated files that mention pxCurrentTCBs, '
          f'{images} linked images and {len(pairs)} kernel and port pairings')


if __name__ == '__main__':
    main()
