#!/usr/bin/env python3
"""Compare the linked stack walk of a synthetic AArch64 task with clang's text report."""

import argparse
import json
from pathlib import Path
import re
import subprocess
import sys

import harness

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['tools/task-stack-depth.py', 'include/sunstone_stack_callbacks.h']
GATE_RUNS = [['--output', '{output}', '--clang', '/usr/lib/llvm-21/bin/clang',
              '--lld', '{cache}/host/usr/lib/llvm-21/bin/ld.lld']]

SOURCE = '''
#include "sunstone_stack_callbacks.h"
typedef unsigned (*callback)(unsigned);
static volatile unsigned sink;

static unsigned large(unsigned n)
{
    volatile unsigned data[1024];
    data[n % 1024] = n;
    return data[n % 1024];
}

static unsigned small(unsigned n)
{
    volatile unsigned data[8];
    data[n % 8] = n;
    return data[n % 8];
}

callback const callbacks[] = {large, small};
callback volatile initialized = large;
SS_STACK_STATIC_TARGET(fixture.initial, initialized, large);

unsigned initialized_entry(unsigned n)
{
    return SS_STACK_CALL(fixture.initial, initialized)(n) + sink;
}
struct options { unsigned mode; struct { callback run; } table; };
const struct options named_callbacks = {0, {large}};
const struct options named_callback_array[] = {{0, {small}}, {1, {0}}, {2, {large}}};
unsigned apply(callback run, unsigned n) { return run(n) + 1; }

unsigned entry(unsigned n)
{
    volatile unsigned data[64];
    data[n % 64] = n;
    return apply(callbacks[n % 2], data[n % 64]) + data[n % 64];
}

extern void external_provider(void) __attribute__((weak));
unsigned registered(unsigned n)
{
    SS_STACK_ARRAY(fixture.run, named_callback_array, table.run);
    SS_STACK_EMPTY_IF_DEAD(fixture.external, external_provider);
    SS_STACK_REQUIRE(fixture.run, fixture.external);
    return SS_STACK_LOAD(fixture.run, named_callback_array[n & 1 ? 2 : 0].table.run)(n) + 1;
}

unsigned joined_callback(unsigned n)
{
    callback run;
    if (n & 1) {
        SS_STACK_TARGET(fixture.left, large);
        run = SS_STACK_CALL(fixture.left, large);
    } else {
        SS_STACK_TARGET(fixture.right, small);
        run = SS_STACK_CALL(fixture.right, small);
    }
    return run(n) + 1;
}

#ifdef WRONG_CALLBACK_TYPE
static unsigned mismatched(unsigned long n) { return (unsigned)n; }
#define SMALL_TARGET ((callback)mismatched)
#else
#define SMALL_TARGET small
#endif

unsigned typed_entry(unsigned n)
{
    callback run = SS_STACK_BIND(fixture.typed, SMALL_TARGET);
    return SS_STACK_CALL(fixture.typed, run)(n) + sink;
}

unsigned cycle(unsigned n) { return n ? cycle(n - 1) + sink : sink; }
unsigned bounded_cycle(unsigned n) { return cycle(n & 3); }
static unsigned declared_cycle(unsigned n)
{
    SS_STACK_BOUND_CALLS(declared_cycle, declared_cycle, 3);
    return n ? declared_cycle(n - 1) + sink : sink;
}
unsigned declared_entry(unsigned n) { return declared_cycle(n & 3); }
unsigned dynamic(unsigned n)
{
    if (!n) return 0;
    volatile unsigned data[n];
    data[n - 1] = n;
    return data[n - 1];
}
'''

# A library that cannot carry markers (unit.c) and its caller's declaration (caller.c). unit.c takes the addresses of
# deep and shallow in code and of tabled in writable data, and calls through them; each -D variant breaks one
# condition the declaration must meet.
UNIT = '''
typedef unsigned (*step)(unsigned);
struct unit_state { step run; };
struct unit_handle { unsigned mode; void *priv; };
static unsigned deep(unsigned n) { volatile unsigned d[256]; d[n % 256] = n; return d[n % 256]; }
static unsigned shallow(unsigned n) { volatile unsigned d[4]; d[n % 4] = n; return d[n % 4]; }
static unsigned tabled(unsigned n) { volatile unsigned d[16]; d[n % 16] = n; return d[n % 16]; }
static struct unit_state state;
step volatile unit_table[2] = {tabled, tabled};
void unit_init(struct unit_handle *h, unsigned mode) { state.run = mode ? deep : shallow; h->priv = &state; }
unsigned unit_run(struct unit_handle *h, unsigned n)
{
    struct unit_state *s = h->priv;
    return s->run(n) + unit_table[n & 1](n);
}
unsigned unit_internal(unsigned n) { return state.run(n); }
#ifdef POINTER_ENTRY
unsigned unit_register(step run, unsigned n) { return run(n); }
#endif
#ifdef OUTSIDE_HOOK
extern step volatile caller_hook;
unsigned unit_hooked(unsigned n) { return caller_hook(n); }
#endif
'''

CALLER = '''
#include "sunstone_stack_callbacks.h"
struct unit_handle { unsigned mode; void *priv; };
void unit_init(struct unit_handle *h, unsigned mode);
unsigned unit_run(struct unit_handle *h, unsigned n);
unsigned unit_internal(unsigned n);
#ifndef TARGETS
#define TARGETS "deep@unit.c shallow@unit.c tabled@unit.c"
#endif
#ifndef ENTRIES
#define ENTRIES "unit_init unit_run"
#endif
#ifdef OUTSIDE_HOOK
unsigned (*volatile caller_hook)(unsigned);
#endif
unsigned unit_entry(unsigned n)
{
#ifndef UNDECLARED
    SS_STACK_EXTERNAL_UNITS("unit.c", ENTRIES, TARGETS);
#endif
    struct unit_handle h;
    unit_init(&h, n & 1);
#ifdef BYPASS
    return unit_internal(n);
#else
    return unit_run(&h, n);
#endif
}
'''

ASSEMBLY = '''
.section .rodata.fixture,"a"
.balign 8
.type fixed_callback,%object
fixed_callback: .quad assembly_frame
.size fixed_callback, .-fixed_callback

.text
.global fixed_entry
.type fixed_entry,%function
fixed_entry:
    adrp x8, fixed_callback
    ldr x8, [x8, :lo12:fixed_callback]
    br x8
.size fixed_entry, .-fixed_entry

.global assembly_frame
.type assembly_frame,%function
assembly_frame:
    cbz x0, 1f
    stp x19, x30, [sp, #-48]!
    mov x19, x0
    ldp x19, x30, [sp], #48
1:  ret
.size assembly_frame, .-assembly_frame

.global unbalanced
.type unbalanced,%function
unbalanced:
    cbz x0, 1f
    sub sp, sp, #16
1:  b 1b
.size unbalanced, .-unbalanced

.global independent_write
.type independent_write,%function
independent_write:
    adr x8, assembly_frame
    mov w8, w0
    br x8
.size independent_write, .-independent_write

.macro switch name, bypass, clobber
.global \\name
.type \\name,%function
\\name:
    stp x29, x30, [sp, #-32]!
.if \\bypass == 1
    cbz x1, .Ldispatch\\@
.endif
.if \\bypass == 2
    cbz x1, .Lcompare\\@
    mov x0, x2
.endif
.Lcompare\\@:
    cmp x0, #1
    str xzr, [sp, #16]
    str xzr, [sp, #24]
.if \\clobber
    mov x0, x1
.endif
    b.hi .Ldefault\\@
.Ldispatch\\@:
    adrp x8, .Ltable\\@
    add x8, x8, :lo12:.Ltable\\@
    adr x9, .Lcase0\\@
    ldrb w10, [x8, x0]
    add x9, x9, x10, lsl #2
    br x9
.Lcase0\\@:
    sub sp, sp, #32
    bl assembly_frame
    add sp, sp, #32
    b .Ldefault\\@
.Lcase1\\@:
    mov x0, #1
.Ldefault\\@:
    ldp x29, x30, [sp], #32
    ret
.size \\name, .-\\name
.pushsection .rodata.fixture,"a"
.Ltable\\@:
    .byte 0, (.Lcase1\\@ - .Lcase0\\@) / 4
.popsection
.endm

switch bounded_switch, 0, 0
switch bypassed_switch, 1, 0
switch joined_switch, 2, 0
switch clobbered_switch, 0, 1

.macro wide_switch name, half, skip_base, clobber_base, base=x27, save_across_call=0, single_adr=0
.global \\name
.type \\name,%function
\\name:
    stp x19, x30, [sp, #-32]!
    stp x27, x28, [sp, #16]
.if \\skip_base
    cbz x1, .Lhead\\@
.endif
.if \\single_adr
    adr \\base, .Lwide_table\\@
.else
    adrp \\base, .Lwide_table\\@
    add \\base, \\base, :lo12:.Lwide_table\\@
.endif
.Lhead\\@:
    mov x19, x0
.if \\save_across_call
    mov x28, \\base
.endif
    bl assembly_frame
.if \\save_across_call
    mov \\base, x28
.endif
    cmp x19, #1
    b.hi .Lwide_done\\@
.if \\half
    adr x9, .Lcase_before\\@
    ldrh w10, [\\base, x19, lsl #1]
    add x9, x9, x10, lsl #2
.else
    adr x9, .Lcase_after\\@
    ldrsw x10, [\\base, x19, lsl #2]
    add x9, x9, x10
.endif
    br x9
.Lcase_before\\@:
.if \\clobber_base == 1
    mov x27, x0
.elseif \\clobber_base == 4
    mov x10, x27
    mov x27, xzr
    bl assembly_frame
    mov x27, x10
.elseif \\clobber_base
    mov x28, x27
    mov x27, xzr
.if \\clobber_base == 3
    cbz x0, .Lrestore_base\\@
    mov w28, w0
.Lrestore_base\\@:
.endif
    bl assembly_frame
    mov x27, x28
.endif
    mov x0, #1
    b .Lhead\\@
.Lcase_after\\@:
.Lwide_done\\@:
    ldp x27, x28, [sp, #16]
    ldp x19, x30, [sp], #32
    ret
.size \\name, .-\\name
.pushsection .rodata.fixture,"a"
.balign 4
.Lwide_table\\@:
.if \\half
    .hword 0, (.Lcase_after\\@ - .Lcase_before\\@) / 4
.else
    .word .Lcase_before\\@ - .Lcase_after\\@, 0
.endif
.popsection
.endm

wide_switch halfword_switch, 1, 0, 0
wide_switch signed_switch, 0, 0, 0
wide_switch adr_switch, 0, 0, 0, x27, 0, 1
wide_switch bypassed_adr, 0, 1, 0, x27, 0, 1
wide_switch bypassed_base, 0, 1, 0
wide_switch clobbered_base, 0, 0, 1
wide_switch restored_base, 1, 0, 2
wide_switch partially_clobbered_base, 1, 0, 3
wide_switch caller_saved_base, 1, 0, 4
wide_switch restored_caller_base, 1, 0, 0, x17, 1
wide_switch lost_caller_base, 1, 0, 0, x17

.macro multiple_bases name, bypass
.global \\name
.type \\name,%function
\\name:
    stp x27, x30, [sp, #-16]!
    adrp x27, .Lfirst_base\\@
    add x27, x27, :lo12:.Lfirst_base\\@
    cmp x0, #1
    b.hi .Lmulti_done\\@
    adr x9, .Lfirst_case\\@
    ldrb w10, [x27, x0]
    add x9, x9, x10, lsl #2
    br x9
.Lfirst_case\\@:
    cbz x1, .Lmulti_done\\@
.Lload_second\\@:
.if \\bypass
    cbz x2, .Lsecond_guard\\@
.endif
    adrp x27, .Lsecond_base\\@
    add x27, x27, :lo12:.Lsecond_base\\@
.Lsecond_guard\\@:
    cmp x0, #1
    b.hi .Lmulti_done\\@
    adr x9, .Lsecond_case\\@
    ldrb w10, [x27, x0]
    add x9, x9, x10, lsl #2
    br x9
.Lsecond_case\\@:
    bl assembly_frame
.Lmulti_done\\@:
    ldp x27, x30, [sp], #16
    ret
.size \\name, .-\\name
.pushsection .rodata.fixture,"a"
.Lfirst_base\\@:
    .byte 0, (.Lload_second\\@ - .Lfirst_case\\@) / 4
.Lsecond_base\\@:
    .byte 0, (.Lmulti_done\\@ - .Lsecond_case\\@) / 4
.popsection
.endm

multiple_bases separate_bases, 0
multiple_bases joined_bases, 1

.macro narrow_switch name, copy_index
.global \\name
.type \\name,%function
\\name:
    stp x19, x30, [sp, #-16]!
    cmp w0, #2
    cmp w0, #1
    b.hi .Lnarrow_done\\@
.if \\copy_index
    mov w0, w0
.endif
    adr x8, .Lnarrow_table\\@
    adr x9, .Lnarrow_case\\@
    ldrb w10, [x8, x0]
    add x9, x9, x10, lsl #2
    br x9
.Lnarrow_case\\@:
    bl assembly_frame
.Lnarrow_done\\@:
    ldp x19, x30, [sp], #16
    ret
.size \\name, .-\\name
.pushsection .rodata.fixture,"a"
.Lnarrow_table\\@:
    .byte 0, (.Lnarrow_done\\@ - .Lnarrow_case\\@) / 4
.popsection
.endm

narrow_switch copied_index, 1
narrow_switch narrow_index, 0

.macro taken_switch name, bypass
.global \\name
.type \\name,%function
\\name:
    stp x19, x30, [sp, #-16]!
.if \\bypass
    cbz w1, .Ltaken_dispatch\\@
.endif
    mov w4, w0
    cmp w0, #1
    b.ls .Ltaken_dispatch\\@
    b .Ltaken_done\\@
.Ltaken_dispatch\\@:
    adr x8, .Ltaken_table\\@
    adr x9, .Ltaken_done\\@
    ldrh w10, [x8, w4, uxtw #1]
    add x9, x9, w10, sxth #2
    br x9
.Ltaken_case\\@:
    bl assembly_frame
.Ltaken_done\\@:
    ldp x19, x30, [sp], #16
    ret
.size \\name, .-\\name
.pushsection .rodata.fixture,"a"
    .p2align 1
.Ltaken_table\\@:
    .hword (.Ltaken_case\\@ - .Ltaken_done\\@) / 4, 0
.popsection
.endm

taken_switch checked_taken_switch, 0
taken_switch bypassed_taken_switch, 1

.global switch_with_empty_callback
.type switch_with_empty_callback,%function
switch_with_empty_callback:
    cmp w1, #1
    b.hi .Lempty_done
    adr x8, .Lempty_table
    adr x9, .Lempty_case
    ldrb w10, [x8, w1, uxtw]
    add x9, x9, x10, lsl #2
    br x9
.Lempty_case:
    b assembly_frame
.Lempty_load:
    ldr x8, [x0]
    br x8
.Lempty_done:
    ret
.size switch_with_empty_callback, .-switch_with_empty_callback
.pushsection .rodata.fixture,"a"
.Lempty_table:
    .byte 0, (.Lempty_load - .Lempty_case) / 4
.popsection
.pushsection .sunstone_callbacks,"",%progbits
    .balign 8
.Lempty_call:
    .quad .Lempty_load, 0
    .word 8, .Lempty_binding - .Lempty_call
    .asciz "fixture.empty", "x8"
    .balign 8
.Lempty_binding:
    .quad .Lempty_load, 0
    .word 3, .Lempty_records_end - .Lempty_binding
    .asciz "fixture.empty"
    .balign 8
.Lempty_records_end:
.popsection

.macro paired_switch name, wix, xix, change
.global \\name
.type \\name,%function
\\name:
    stp x19, x30, [sp, #-16]!
    ldr \\wix, [x0]
    cmp x1, #1
    b.hi .Lpair_done\\@
    adr x8, .Lfirst_table\\@
    adr x9, .Lfirst_case\\@
    ldrb w10, [x8, x1]
    add x9, x9, x10, lsl #2
    br x9
.Lfirst_case\\@:
.if \\change == 1
    mov \\xix, x2
.elseif \\change == 2
    bl assembly_frame
.endif
    b .Lsecond_check\\@
.Lsecond_check\\@:
    cmp \\wix, #1
    b.hi .Lpair_done\\@
    adr x8, .Lsecond_table\\@
    adr x12, .Lsecond_case\\@
    ldrh w10, [x8, \\xix, lsl #1]
    add x12, x12, x10, lsl #2
    br x12
.Lsecond_case\\@:
    bl assembly_frame
.Lpair_done\\@:
    ldp x19, x30, [sp], #16
    ret
.size \\name, .-\\name
.pushsection .rodata.fixture,"a"
.Lfirst_table\\@:
    .byte 0, (.Lsecond_check\\@ - .Lfirst_case\\@) / 4
.balign 2
.Lsecond_table\\@:
    .hword 0, (.Lpair_done\\@ - .Lsecond_case\\@) / 4
.popsection
.endm

paired_switch preserved_index, w19, x19, 2
paired_switch overwritten_index, w19, x19, 1
paired_switch caller_saved_index, w4, x4, 2

.text
.global exception_entry
.type exception_entry,%function
exception_entry:
    stp x19, x30, [sp, #-16]!
    bl assembly_frame
    ldp x19, x30, [sp], #16
    msr spsel, #0
    mov sp, x0
    eret
.size exception_entry, .-exception_entry

.global weak_fallthrough
.type weak_fallthrough,%function
.weak unlinked_weak_callee
weak_fallthrough:
    stp x19, x30, [sp, #-32]!
    bl unlinked_weak_callee
    ldp x19, x30, [sp], #32
    ret
.size weak_fallthrough, .-weak_fallthrough
'''


def check(args):
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    source = output / 'task.c'
    source.write_text(SOURCE)
    assembly = output / 'frame.S'
    assembly.write_text(ASSEMBLY)
    obj = output / 'task.o'
    frame_obj = output / 'frame.o'
    image = output / 'task.elf'
    compiler = [args.clang, '--target=aarch64-none-elf', '-O2', '-ffreestanding', '-fno-inline',
                '-g', '-fno-optimize-sibling-calls', '-fstack-size-section',
                '-DSUNSTONE_STACK_CALLBACK_METADATA=1', '-I', str(ROOT / 'include')]
    subprocess.run([*compiler, '-fstack-usage', '-c', source, '-o', obj], check=True)
    subprocess.run([args.clang, '--target=aarch64-none-elf', '-c', assembly, '-o', frame_obj], check=True)
    subprocess.run([args.lld, '--no-relax', '-e', 'entry', obj, frame_obj, '-o', image], check=True)

    frames = {}
    for line in obj.with_suffix('.su').read_text().splitlines():
        location, size, _ = line.split('\t')
        frames[location.rsplit(':', 1)[1]] = int(size)

    dump = subprocess.check_output([str(Path(args.clang).with_name('llvm-objdump')), '-d',
                                    '--disassemble-symbols=apply', image], text=True)
    start = int(re.search(r'^([\da-f]+) <apply>:', dump, re.M)[1], 16)
    instruction = int(re.search(r'^\s*([\da-f]+):.*\bblr\b', dump, re.M)[1], 16)
    site = hex(instruction - start)
    targets = [{'table': 'callbacks', 'offset': offset} for offset in (0, 8)]
    spec = output / 'spec.json'

    def run(name, symbol, transfers=None, error=None, another=None, bounded=None, exception_frames=()):
        roots = {'task': symbol}
        if another:
            roots['another'] = another
        spec.write_text(json.dumps({'roots': roots, 'indirect': transfers or {}, 'bounded': bounded or {},
                                    'exception_frames': exception_frames}))
        result = output / (name + '.json')
        diagnostic = output / (name + '-diagnostics.json')
        command = [sys.executable, str(ROOT / 'tools/task-stack-depth.py'), image,
                   '--spec', spec, '--output', result, '--diagnostics', diagnostic]
        process = subprocess.run(command, capture_output=True, text=True)
        if error:
            assert process.returncode == 1 and error in process.stderr, process.stderr
            return json.loads(diagnostic.read_text())
        if process.returncode:
            raise RuntimeError(process.stderr)
        return json.loads(result.read_text())['task']

    report = run('valid', 'entry', {'apply': {site: targets}})
    assert report['bytes'] == sum(frames[name] for name in ('entry', 'apply', 'large'))
    assert report['path'][-1] == ['large@task.c', frames['large']]
    assert report['bytes'] > 4096
    array = run('array', 'entry', {'apply': {site: [{'table': 'callbacks', 'array': True}]}})
    assert array == report
    field = run('field', {'table': 'named_callbacks', 'field': 'table.run'})
    assert field['bytes'] == frames['large']
    fields = {'table': 'named_callback_array', 'array': True, 'field': 'table.run', 'nullable': True}
    field_array = run('field-array', 'entry', {'apply': {site: [fields]}})
    assert field_array == report
    run('record-is-not-array', 'entry', {'apply': {site: [fields | {'table': 'named_callbacks'}]}},
        error='expected a complete array of records')
    run('field-of-array', 'entry', {'apply': {site: [fields | {'array': False}]}}, error='array: true')
    fixed = run('fixed', 'fixed_entry')
    assert fixed['bytes'] == 48 and fixed['path'][-1] == ['assembly_frame', 48]
    run('omitted-linked-callback', 'fixed_entry', {'fixed_entry': {'0x8': []}},
        error='specified targets omit linked target')
    run('missing-targets', 'entry', error='unresolved blr')
    run('stale-site', 'entry', {'apply': {site: targets, '0x0': targets}}, error='no indirect transfer')
    run('bad-field', 'entry', {'apply': {site: [{'table': 'callbacks', 'offset': 16}]}},
        error='outside symbol extent')
    recursive = run('recursion', 'cycle', error='recursion through cycle+', another='fixed_entry')
    assert 'task.c:' in recursive['task']['errors'][0]
    assert recursive['another']['disassembled_frames']['assembly_frame'] == 48
    cycle_dump = subprocess.check_output([str(Path(args.clang).with_name('llvm-objdump')), '-d',
                                          '--disassemble-symbols=cycle', image], text=True)
    cycle_start = int(re.search(r'^([\da-f]+) <cycle>:', cycle_dump, re.M)[1], 16)
    cycle_call = int(re.search(r'^\s*([\da-f]+):.*\bbl\b.*<cycle>', cycle_dump, re.M)[1], 16)
    bounded = {'cycle': {hex(cycle_call - cycle_start): {'target': 'cycle', 'max_active': 3}}}
    finite = run('bounded-recursion', 'bounded_cycle', bounded=bounded)
    declared = run('declared-recursion', 'declared_entry')
    assert declared['bytes'] == frames['declared_entry'] + 4 * frames['declared_cycle']
    assert finite['bytes'] == frames['bounded_cycle'] + 4 * frames['cycle']
    assert [frame[0].split('@', 1)[0] for frame in finite['path']].count('cycle') == 4
    run('unbalanced', 'unbalanced', error='inconsistent SP at control-flow join')
    run('independent-write', 'independent_write', error='unresolved br x8')
    switch = run('bounded-switch', 'bounded_switch')
    assert switch['bytes'] == 112 and switch['path'][-1] == ['assembly_frame', 48]
    assert run('joined-switch', 'joined_switch')['bytes'] == switch['bytes']
    run('bypassed-switch', 'bypassed_switch', error='unresolved br x9')
    run('clobbered-switch', 'clobbered_switch', error='unresolved br x9')
    assert run('halfword-switch', 'halfword_switch')['bytes'] == 80
    assert run('signed-switch', 'signed_switch')['bytes'] == 80
    assert run('adr-switch', 'adr_switch')['bytes'] == 80
    run('bypassed-adr', 'bypassed_adr', error='unresolved br x9')
    run('bypassed-base', 'bypassed_base', error='unresolved br x9')
    run('clobbered-base', 'clobbered_base', error='unresolved br x9')
    assert run('restored-base', 'restored_base')['bytes'] == 80
    run('partially-clobbered-base', 'partially_clobbered_base', error='unresolved br x9')
    run('caller-saved-base', 'caller_saved_base', error='unresolved br x9')
    assert run('restored-caller-base', 'restored_caller_base')['bytes'] == 80
    run('lost-caller-base', 'lost_caller_base', error='unresolved br x9')
    assert run('separate-bases', 'separate_bases')['bytes'] == 64
    run('joined-bases', 'joined_bases', error='unresolved br x9')
    assert run('copied-index', 'copied_index')['bytes'] == 64
    run('narrow-index', 'narrow_index', error='unresolved br x9')
    assert run('checked-taken-switch', 'checked_taken_switch')['bytes'] == 64
    run('bypassed-taken-switch', 'bypassed_taken_switch', error='unresolved br x9')
    assert run('switch-with-empty-callback', 'switch_with_empty_callback')['bytes'] == 48
    assert run('preserved-index', 'preserved_index')['bytes'] == 64
    run('overwritten-index', 'overwritten_index', error='unresolved br x12')
    run('caller-saved-index', 'caller_saved_index', error='unresolved br x12')
    exception = run('exception', 'exception_entry', exception_frames=['exception_entry'])
    assert exception['bytes'] == 64 and exception['path'][-1] == ['assembly_frame', 48]
    run('undeclared-exception', 'exception_entry', error='unproved stack-bank selection')
    assert run('weak-fallthrough', 'weak_fallthrough')['bytes'] == 32
    run('dynamic', 'dynamic', error='no stack size')
    registered = run('registered', 'registered')
    assert registered['bytes'] == frames['registered'] + frames['large']
    initialized = run('initialized', 'initialized_entry')
    assert initialized['bytes'] == frames['initialized_entry'] + frames['large']
    joined = run('joined-callback', 'joined_callback')
    assert joined['bytes'] == frames['joined_callback'] + frames['large']

    def type_image(name, *flags):
        binary = output / (name + '.elf')
        obj = binary.with_suffix('.o')
        subprocess.run([*compiler, *flags, '-c', source, '-o', obj], check=True)
        subprocess.run([args.lld, '--discard-locals', '-e', 'entry', obj, '-o', binary], check=True)
        return binary

    tool = [sys.executable, str(ROOT / 'tools/task-stack-depth.py')]
    external = external_units(args, output, compiler, tool)
    checked = type_image('kcfi', '-fsanitize=kcfi')
    subprocess.run([*tool, type_image('typed-shipping'), '--kcfi-image', checked], check=True)
    wrong = type_image('wrong', '-DWRONG_CALLBACK_TYPE')
    wrong_checked = type_image('wrong-kcfi', '-DWRONG_CALLBACK_TYPE', '-fsanitize=kcfi')
    result = subprocess.run([*tool, wrong, '--kcfi-image', wrong_checked], capture_output=True, text=True)
    assert result.returncode == 1 and 'fixture.typed: mismatched@task.c' in result.stderr, result.stderr
    print(f'PASS task-stack-depth: {report["bytes"]} bytes through the linked callback table, '
          f'{external} bytes through a declared external unit and its six refusals')


def external_units(args, output, compiler, tool):
    """A declared external unit resolves its calls to its targets; each broken condition rejects the declaration."""
    work = output / 'external'
    work.mkdir(exist_ok=True)
    (work / 'unit.c').write_text(UNIT)
    (work / 'caller.c').write_text(CALLER)
    spec = work / 'spec.json'
    spec.write_text(json.dumps({'roots': {'task': 'unit_entry'}}))

    def image(name, *flags):
        objects = []
        for unit in ('unit', 'caller'):
            obj = work / f'{name}-{unit}.o'
            subprocess.run([*compiler, '-fstack-usage', *flags, '-c', work / f'{unit}.c', '-o', obj], check=True, cwd=work)
            objects.append(obj)
        binary = work / f'{name}.elf'
        subprocess.run([args.lld, '--no-relax', '-e', 'unit_entry', *objects, '-o', binary], check=True)
        return binary

    def run(name, *flags, error=None):
        process = subprocess.run([*tool, image(name, *flags), '--spec', spec, '--output', work / f'{name}.json'],
                                 capture_output=True, text=True)
        if error:
            assert process.returncode == 1 and error in process.stderr, (name, process.stderr)
            return None
        assert process.returncode == 0, (name, process.stderr)
        return json.loads((work / f'{name}.json').read_text())['task']

    frames = {}
    report = run('declared')
    for unit in ('unit', 'caller'):
        for line in (work / f'declared-{unit}.su').read_text().splitlines():
            location, size, _ = line.split('\t')
            frames[location.rsplit(':', 1)[1]] = int(size)
    assert report['bytes'] == frames['unit_entry'] + frames['unit_run'] + frames['deep'], (report, frames)
    run('undeclared', '-DUNDECLARED', error='unresolved blr')
    run('missing-target', '-DTARGETS="deep@unit.c shallow@unit.c"', error='undeclared tabled@unit.c')
    run('stale-target', '-DTARGETS="deep@unit.c shallow@unit.c tabled@unit.c unit_internal"', error='never taken unit_internal')
    run('pointer-entry', '-DPOINTER_ENTRY', '-DENTRIES="unit_init unit_run unit_register"',
        error='entry unit_register has a parameter that can carry a function pointer')
    run('bypassed-entry', '-DBYPASS', error='at unit_internal, which is not a declared entry')
    run('outside-hook', '-DOUTSIDE_HOOK', error='the units address writable data outside their variables')
    return report['bytes']


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--clang', default='/usr/lib/llvm-21/bin/clang')
    parser.add_argument('--lld', default=str(Path.home() / '.cache/sunstoneos/host/usr/lib/llvm-21/bin/ld.lld'))
    check(parser.parse_args())
