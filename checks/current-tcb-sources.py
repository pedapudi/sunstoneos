#!/usr/bin/env python3
"""Check tracked sources and patches for hard-coded pxCurrentTCBs offsets."""
from pathlib import Path
import subprocess
import sys

from current_tcb import asm_hits, c_hits, hits, python_hits, scan

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['apps', 'arch', 'boot', 'checks', 'cmake', 'drivers', 'include', 'kernel', 'network',
                'patches', 'platform', 'runtime', 'sdk', 'shaders', 'third_party', 'tools']


def self_test():
    assert c_hits('x = pxCurrentTCBs[ xCoreID ];') and c_hits('return &pxCurrentTCBs[c];')
    assert not c_hits('x = portCURRENT_TCB( xCoreID );') and not c_hits('if (pxCurrentTCBs[0] != t)')
    assert not c_hits('TCB_t * volatile pxCurrentTCBs[ configNUMBER_OF_CORES * portCURRENT_TCB_STRIDE ];')
    assert asm_hits('adrp X0, pxCurrentTCBs\nadd X0, X0, :lo12:pxCurrentTCBs\nMRS X1, tpidr_el1\n'
                    'LDR X0, [ X0, X1, LSL # 3 ]')
    assert asm_hits('ldr x6, =pxCurrentTCBs\nldr x6, [x6, x20, lsl #3]')
    assert asm_hits('adrp X0, pxCurrentTCBs\nadd X0, X0, :lo12:pxCurrentTCBs\nMRS X2, tpidr_el1\n'
                    'AND X2, X2, # 0xff\nLSL X2, X2, # 3\nADD X0, X0, X2')
    assert not asm_hits('adrp X0, pxCurrentTCBs\nadd X0, X0, :lo12:pxCurrentTCBs\nMRS X2, tpidr_el1\n'
                        'LSL X2, X2, # portCURRENT_TCB_SHIFT\nADD X0, X0, X2\nadrp X1, other\n'
                        'LDR X3, [X1, X2, LSL #3]')
    assert python_hits("uc.mem_write(image.symbols['pxCurrentTCBs'] + core * 8, data)")
    assert not python_hits("uc.mem_write(image.symbols['pxCurrentTCBs'] + core * current_tcb_bytes(), data)")
    assert hits('x.patch', '--- a\n+++ a\n-    t = pxCurrentTCBs[ c ];\n+    t = portCURRENT_TCB( c );') == []
    assert hits('x.patch', '--- a\n+++ a\n+    t = pxCurrentTCBs[ c ];')


def tracked():
    names = subprocess.run(['git', '-C', str(ROOT), 'ls-files', '-z'], capture_output=True, check=True).stdout
    own = Path(__file__).resolve().relative_to(ROOT).as_posix()
    for name in names.decode().split('\0'):
        path = ROOT / name
        # The check's own self-test holds the patterns it must flag.
        if name and name != own and not name.startswith('docs/') and not name.endswith(('.md', '.jsonl')) and path.is_file():
            yield name, path


if __name__ == '__main__':
    self_test()
    sources, failures = scan(tracked())
    for line in failures:
        print('FAIL ' + line)
    if failures:
        sys.exit(f'{len(failures)} invalid accesses to pxCurrentTCBs')
    print(f'PASS current task offsets in {sources} tracked files that mention pxCurrentTCBs')
