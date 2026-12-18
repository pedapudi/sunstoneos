#!/usr/bin/env python3
"""Check that build patches apply exactly and supervised profiles require an explicit board mode.

The patch cases run cmake/patch.cmake in CMake script mode on small files. The
board-mode cases configure the central project
only far enough to reach its profile guard. Clang 21 and ld.lld must be on PATH,
or pass toolchain cache options such as -DSUNSTONE_LLD=... after "--".
"""
import argparse
import ast
import importlib.util
import json
from pathlib import Path
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('harness', ROOT / 'checks/harness.py')
harness = importlib.util.module_from_spec(spec)
spec.loader.exec_module(harness)


def run(command):
    result = subprocess.run(list(map(str, command)), capture_output=True, text=True, env=harness.environment())
    if result.returncode:
        raise RuntimeError(result.stdout + result.stderr)
    return result.stdout + result.stderr


def constant(node):
    return node.value if isinstance(node, ast.Constant) else None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True, help='new directory for scratch files and results.json')
    parser.add_argument('cmake_args', nargs='*', help='toolchain cache options for the board-mode cases')
    args = parser.parse_args()
    out = args.output
    out.mkdir(parents=True)
    script = out / 'apply.cmake'
    script.write_text('include("${PATCH_MODULE}")\napply_build_patch("${OUT}" "${SRC}" "${PATCH}")\n')
    results = {}

    def apply(name, source, patch):
        output = out / (name + '.out')
        run(['cmake', f'-DPATCH_MODULE={ROOT}/cmake/patch.cmake', f'-DOUT={output}', f'-DSRC={source}',
             f'-DPATCH={patch}', '-P', script])
        return output.read_bytes()

    # One hunk in the middle of a 40-line file; each variant changes one property.
    base = ''.join(f'line {n}\n' for n in range(1, 41))
    changed = base.replace('line 20\n', 'changed 20\n')
    (out / 'base.c').write_text(base)
    (out / 'changed.c').write_text(changed)
    patch = out / 'change.patch'
    diff = subprocess.run(['diff', '-u', out / 'base.c', out / 'changed.c'], capture_output=True, text=True)
    assert diff.returncode == 1 and diff.stdout, diff.stderr
    patch.write_text(diff.stdout)
    assert apply('exact', out / 'base.c', patch) == changed.encode()
    results['exact'] = 'applied'
    (out / 'offset.c').write_text('added\n' + base)
    assert apply('offset', out / 'offset.c', patch) == ('added\n' + changed).encode()
    results['offset'] = 'applied'
    # GNU patch's default fuzz accepts this mismatched context line.
    (out / 'fuzz.c').write_text(base.replace('line 18\n', 'line 18 edited\n'))
    run(['patch', '--silent', '--output', out / 'default-fuzz.out', out / 'fuzz.c', patch])
    harness.refused(lambda: apply('fuzz', out / 'fuzz.c', patch), 'Could not apply', RuntimeError)
    results['fuzz'] = 'refused'
    assert not (out / 'fuzz.out').exists() and not (out / 'fuzz.out.tmp').exists()

    # Every other patch the tools, the SDK and the checks run is held to the same rule. The default-fuzz call above is the one control.
    inexact = []
    for directory in ('tools', 'sdk', 'checks', 'drivers'):
        for path in sorted((ROOT / directory).rglob('*.py')):
            if path == Path(__file__).resolve():
                continue
            for node in ast.walk(ast.parse(path.read_text(), str(path))):
                if isinstance(node, ast.List) and node.elts and constant(node.elts[0]) == 'patch' \
                        and '--fuzz=0' not in [constant(e) for e in node.elts]:
                    inexact.append(f'{path.relative_to(ROOT)}:{node.lineno}')
    assert not inexact, 'patch without --fuzz=0: ' + ', '.join(inexact)
    results['patch-calls'] = 'exact'

    # The newlib builder stages its patched copy: a patch that fails leaves no tree that the next run takes for a patched one.
    # The fixture is a tiny source, a patch that cannot apply, and empty files where the builder digests the toolchain.
    fixture = out / 'newlib-fixture'
    home, source = fixture / 'home', fixture / 'source'
    toolchain = home / '.cache/sunstoneos/host/arm-gnu-toolchain-14.3.rel1-x86_64-aarch64-none-elf'
    for name in ('gcc', 'as', 'ar', 'ranlib'):
        (toolchain / 'bin' / ('aarch64-none-elf-' + name)).parent.mkdir(parents=True, exist_ok=True)
        (toolchain / 'bin' / ('aarch64-none-elf-' + name)).write_text(name)
    (toolchain / 'libexec/gcc/aarch64-none-elf/14.3.1').mkdir(parents=True)
    (toolchain / 'libexec/gcc/aarch64-none-elf/14.3.1/cc1').write_text('cc1')
    for name, text in (('tools/fetch-sources.py', f'print({str(source)!r})\n'),
                       ('tools/build-newlib-smp.py', (ROOT / 'tools/build-newlib-smp.py').read_text()),
                       ('patches/newlib-reclaim.patch', '--- a/file.c\n+++ b/file.c\n@@ -1 +1 @@\n-different\n+changed\n')):
        (fixture / name).parent.mkdir(parents=True, exist_ok=True)
        (fixture / name).write_text(text)
    source.mkdir()
    (source / 'file.c').write_text('nothing like the patch\n')
    built = subprocess.run([sys.executable, '-B', str(fixture / 'tools/build-newlib-smp.py')], capture_output=True, text=True,
                           env={**harness.environment(), 'HOME': str(home)})
    assert built.returncode and 'patch' in built.stdout + built.stderr, built.stdout + built.stderr
    assert not list((home / '.cache/sunstoneos/build/newlib-smp').glob('*/source')), 'a failed patch left a source tree behind'
    results['newlib-staging'] = 'a failed patch leaves nothing'

    # Board mode: a supervised-only profile never switches the mode on itself.
    def configure(name, *options):
        build = out / name
        return run(['cmake', '-S', ROOT, '-B', build, f'-DCMAKE_TOOLCHAIN_FILE={ROOT}/cmake/aarch64-clang.cmake',
                    *args.cmake_args, *options])

    def mode(name):
        cache = (out / name / 'CMakeCache.txt').read_text()
        return [line for line in cache.splitlines() if line.startswith('SUNSTONE_BOARD_SUPERVISED:')]

    harness.refused(lambda: configure('deinterlace', '-DSUNSTONE_A733_DEINTERLACE=ON'),
                    'SUNSTONE_A733_DEINTERLACE builds on the supervised board', RuntimeError)
    assert mode('deinterlace') == [], mode('deinterlace')
    harness.refused(lambda: configure('deinterlace-armed', '-DSUNSTONE_A733_DEINTERLACE=ON', '-DSUNSTONE_BOARD_SUPERVISED=OFF'),
                    'SUNSTONE_A733_DEINTERLACE builds on the supervised board', RuntimeError)
    assert mode('deinterlace-armed') == ['SUNSTONE_BOARD_SUPERVISED:UNINITIALIZED=OFF'], mode('deinterlace-armed')
    # With the mode requested, configuration passes the guard and stops at the
    # first missing dependency instead.
    harness.refused(lambda: configure('deinterlace-supervised', '-DSUNSTONE_A733_DEINTERLACE=ON', '-DSUNSTONE_BOARD_SUPERVISED=ON'),
                    'Set FREERTOS_DIR', RuntimeError)
    results['board-mode'] = 'explicit'
    for name in ('deinterlace', 'deinterlace-armed', 'deinterlace-supervised'):
        shutil.rmtree(out / name)
    harness.save(out / 'results.json', results)
    print(json.dumps(results, indent=2))


if __name__ == '__main__':
    main()
