#!/usr/bin/env python3
"""Fail if code reachable from the application interface (ss_*) executes cache, TLB or translation maintenance.

Applications and the tasks they create run at EL0, where dc (other than zva), ic, tlbi and at trap. The first scanning-radio
probe took such a trap: ss_finish called os_wifi_credential_wipe, whose dc civac faulted at EL0 (ESR class 0x18). The check
disassembles the image, takes every global ss_* function as a root, follows direct calls (bl and b to another function, not
into the FreeRTOS kernel API, which the port enters at raised privilege) and reports any such instruction with the path from
its root. Indirect calls are not followed.

usage: el0-privilege.py IMAGE.elf|BUILD_DIR [--allow FUNCTION ...]  (the self-test always runs first)
"""
GATE_RUNS = [['{build:sup}'], ['{build:ret-radio-scan}']]
import argparse
import re
import subprocess
import sys

OBJDUMP = '/usr/bin/llvm-objdump-21'
# System registers that EL0 may read or write (Arm ARM D1.10, trapped accesses): counters, thread IDs, flags.
# (kept for reference: registers EL0 may use)
EL0_REGISTERS = {'cntpct_el0', 'cntvct_el0', 'cntfrq_el0', 'nzcv', 'fpcr', 'fpsr', 'tpidr_el0', 'tpidrro_el0', 'dczid_el0',
                 'ctr_el0', 'daif'}
FORBIDDEN = [('cache maintenance', re.compile(r'^\s*(dc\s+(?!zva\b)\w+|ic\s+\w+)')),
             ('TLB maintenance', re.compile(r'^\s*tlbi\b')),
             ('address translation', re.compile(r'^\s*at\s'))]


def disassemble(image):
    text = subprocess.run([OBJDUMP, '-d', '--no-show-raw-insn', image], capture_output=True, text=True, check=True).stdout
    return parse_disassembly(text)


def parse_disassembly(text):
    # Local symbols can share a name across translation units. Resolve calls
    # by address so a later unrelated `fail` cannot replace an earlier one.
    entries, current = [], None
    for line in text.splitlines():
        header = re.match(r'^([0-9a-f]+) <(.+)>:$', line)
        if header:
            current = []
            entries.append((int(header.group(1), 16), header.group(2), current))
            continue
        instruction = re.match(r'^\s*[0-9a-f]+:\s+(.*)$', line)
        if instruction and current is not None:
            current.append(instruction.group(1).split(';')[0].strip())
    counts = {}
    for _, name, _ in entries:
        counts[name] = counts.get(name, 0) + 1
    names = {address: name if counts[name] == 1 else '%s@%x' % (name, address)
             for address, name, _ in entries}
    functions = {}
    for address, _, instructions in entries:
        resolved = []
        for instruction in instructions:
            branch = re.match(r'^(?:bl|b)\s+(?:0x)?([0-9a-f]+) <([^>+]+)(?:\+0x([0-9a-f]+))?>$', instruction)
            if branch:
                base = int(branch.group(1), 16) - int(branch.group(3) or '0', 16)
                if base in names:
                    instruction = instruction.replace('<' + branch.group(2), '<' + names[base], 1)
            resolved.append(instruction)
        functions[names[address]] = resolved
    return functions


def callee(instruction):
    match = re.match(r'^(?:bl|b)\s+(?:0x)?[0-9a-f]+ <([^>+]+)(?:\+0x[0-9a-f]+)?>$', instruction)
    return match.group(1) if match else None


# The FreeRTOS kernel API (xTaskGenericNotify, vTaskSuspend, ...): application code enters it through the privilege-safe
# port, which raises privilege for the call, so what it executes is not EL0 code.
KERNEL_API = re.compile(r'^(x|v|ul|ux|pv|px|prv|port)[A-Z]')


def violations(instruction):
    found = [name for name, pattern in FORBIDDEN if pattern.match(instruction)]
    return found


def check(functions, roots, allow=()):
    allow = set(allow)
    bad = []
    seen = {}
    pending = [(root, [root]) for root in sorted(roots) if root in functions]
    while pending:
        name, path = pending.pop()
        if name in seen or name in allow:
            continue
        seen[name] = path
        for instruction in functions.get(name, []):
            for reason in violations(instruction):
                bad.append((reason, instruction, path))
            target = callee(instruction)
            if target and target in functions and not KERNEL_API.match(target):
                pending.append((target, path + [target]))
    return bad, seen


def self_test():
    duplicate = parse_disassembly('''00000010 <ss_clean>:
  10: bl 0x20 <fail>
00000020 <fail>:
  20: ret
00000030 <ss_dirty>:
  30: bl 0x40 <fail>
00000040 <fail>:
  40: dc civac, x0
''')
    assert check(duplicate, ['ss_clean'])[0] == []
    assert check(duplicate, ['ss_dirty'])[0][0][2] == ['ss_dirty', 'fail@40']
    functions = {
        'ss_ok': ['mrs x0, CNTPCT_EL0', 'bl 0x10 <helper>', 'ret'],
        'helper': ['ret'],
        'ss_bad': ['bl 0x20 <wipe>', 'ret'],
        'wipe': ['dc civac, x0', 'dsb sy', 'ret'],
        'ss_zva': ['dc zva, x0'], 'ss_tlb': ['tlbi vmalle1is'],
        'ss_kernel': ['bl 0x30 <vTaskSuspend>'], 'vTaskSuspend': ['dc civac, x0'],
    }
    bad, _ = check(functions, [n for n in functions if n.startswith('ss_')])
    reasons = sorted((path[-1], reason) for reason, _, path in bad)
    assert reasons == [('ss_tlb', 'TLB maintenance'), ('wipe', 'cache maintenance')], reasons
    assert check(functions, ['ss_ok', 'ss_zva'])[0] == []
    assert check(functions, ['ss_bad'], allow=['wipe'])[0] == []
    print('PASS el0-privilege self-test: maintenance is found through direct calls, not through the kernel API')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image', help='an image ELF, or a build directory whose *.elf images are scanned')
    parser.add_argument('--allow', nargs='*', default=[])
    args = parser.parse_args()
    self_test()
    import pathlib
    target = pathlib.Path(args.image)
    images = sorted(target.glob('*.elf')) if target.is_dir() else [target]
    if not images:
        sys.exit('no image in ' + str(target))
    status = 0
    for image in images:
        status |= scan(str(image), args.allow)
    return status


def scan(image, allow):
    functions = disassemble(image)
    roots = [n for n in functions if n.startswith('ss_')]
    bad, seen = check(functions, roots, set(allow))
    for reason, instruction, path in bad:
        print('EL0-reachable %s: "%s" via %s' % (reason, instruction, ' -> '.join(path)))
    if bad:
        return 1
    print('PASS el0-privilege: %s: %d functions reachable from %d ss_* entry points, none executes cache or TLB maintenance' % (image, len(seen), len(roots)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
