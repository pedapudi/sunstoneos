"""Check how C, assembly and Python access the per-core current-task array.

Patched kernels give each core a cache line. C uses portCURRENT_TCB(core)
and assembly shifts the core ID by portCURRENT_TCB_SHIFT. Python readers
must use the image's layout when computing offsets from pxCurrentTCBs.
"""
import re

SUBSCRIPT = re.compile(r'pxCurrentTCBs\[([^\]]*)\]')
ADDRESS = re.compile(r'(adrp\s+x\d+,\s*pxCurrentTCBs\b|ldr\s+x\d+,\s*=\s*pxCurrentTCBs\b)', re.I)
SCALE_BY_EIGHT = re.compile(r'lsl\s*#\s*3\b|lsl\s+x\d+,\s*x\d+,\s*#\s*3\b', re.I)
PYTHON_OFFSET = re.compile(r"\['pxCurrentTCBs'\]\s*\+")


def c_hits(text):
    found = []
    for number, line in enumerate(text.split('\n'), 1):
        for match in SUBSCRIPT.finditer(line):
            index = match.group(1).strip()
            if index in ('', '0', '( 0 )', '(0)') or 'portCURRENT_TCB_STRIDE' in index:
                continue
            found.append((number, line.strip()))
    return found


def asm_hits(text):
    found, window = [], 0
    for number, line in enumerate(text.split('\n'), 1):
        code = line.split('//')[0].split('/*')[0]
        if ADDRESS.search(code):
            window = 8
            continue
        if window:
            window -= 1
            if SCALE_BY_EIGHT.search(code):
                found.append((number, line.strip()))
                window = 0
            elif 'portCURRENT_TCB_SHIFT' in code:
                window = 0
    return found


def python_hits(text):
    return [(number, line.strip()) for number, line in enumerate(text.split('\n'), 1)
            if PYTHON_OFFSET.search(line) and 'current_tcb_bytes(' not in line]


def hits(name, text):
    if 'pxCurrentTCBs' not in text:
        return []
    if name.endswith('.py'):
        return python_hits(text)
    if name.endswith(('.S', '.s')):
        return asm_hits(text)
    if name.endswith('.patch'):
        # A removed line describes the source before the patch; only context and added lines reach the build.
        kept = '\n'.join(l[1:] if l[:1] in (' ', '+') and not l.startswith('+++') else ''
                         for l in text.split('\n'))
        return c_hits(kept) + asm_hits(kept)
    return c_hits(text)


def scan(files):
    if not __debug__:
        raise SystemExit('run with Python assertions enabled')
    failures, sources = [], 0
    for name, path in files:
        try:
            text = path.read_text()
        except UnicodeDecodeError:
            continue
        found = hits(name, text)
        sources += 'pxCurrentTCBs' in text
        failures += [f'{name}:{number}: {line}' for number, line in found]
    return sources, failures
