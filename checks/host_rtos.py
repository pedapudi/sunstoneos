#!/usr/bin/env python3
"""Build and run C fixtures against the host FreeRTOS shim (checks/host/).

A fixture is one or more C files that link real SunstoneOS compilation units. This
module compiles them with the unmodified kernel sources (tasks.c, queue.c, list.c),
the shim's port and clock (checks/host/host_rtos.c), and the same sanitizer flags the
other host checks use. Include roots are checks/host first, so the shim's
FreeRTOSConfig.h and portmacro.h win, then the kernel headers, then include/.
"""
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
from tempfile import TemporaryDirectory
from harness import CLANG, SANITIZE, CACHE, environment

ROOT = Path(__file__).resolve().parents[1]
HOST = ROOT / 'checks/host'
KERNEL = CACHE / 'sources/FreeRTOS-Kernel-97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2'
SHIM_CACHE = CACHE / 'build/host-shim-ccache'
KERNEL_SOURCES = ('tasks.c', 'queue.c', 'list.c', 'event_groups.c')
FLAGS = ['-std=gnu11', '-g', '-O1', '-Wall', '-Wextra', '-Werror', '-Wno-missing-field-initializers', '-Wno-unused-parameter',
         '-Wno-sign-compare', *SANITIZE]
# Fixture options whose effects ccache can identify from the compiler command
# and preprocessed source. Options such as -fdebug-macro can add dependencies
# outside that input, including unused macro definitions.
SHIM_CACHE_FLAGS = frozenset({
    '-w', '-Wno-error', '-Wno-unused-function',
    '-pthread', '-fno-pie', '-ffunction-sections', '-fdata-sections', '-fsanitize-address-globals-dead-stripping',
})


def unit_object(output, source):
    """The object that build(output, ...) compiles source to."""
    path = Path(source)
    path = path if path.is_absolute() else ROOT / path
    return Path(output) / (hashlib.sha1(str(path).encode()).hexdigest()[:8] + '-' + path.name + '.o')


def _compiler_inputs(command, env):
    # The Clang driver and the libraries containing the compiler implementation
    # can be upgraded independently. Use file identity and change time for the
    # libraries to avoid rereading libclang and LLVM on each lookup.
    try:
        probe_env = dict(env, LC_ALL='C')
        driver = subprocess.run([*command, '-v', '-print-resource-dir'], env=probe_env, text=True,
                                capture_output=True, check=True)
        resource_dir = Path(driver.stdout.strip())
        if 'Configuration file:' in driver.stderr or not resource_dir.is_absolute():
            return None
        libraries = subprocess.check_output(['ldd', str(CLANG)], env=probe_env, text=True,
                                            stderr=subprocess.DEVNULL)
        if 'not found' in libraries:
            return None
        paths = sorted(set(re.findall(r'^\s*(?:\S+ => )?(/.*?) \(', libraries, re.M)))
        stamps = []
        for path in paths:
            info = Path(path).stat()
            stamps.append((path, info.st_dev, info.st_ino, info.st_size, info.st_mtime_ns, info.st_ctime_ns))
        # The default ASan and UBSan ignorelists affect instrumentation without
        # appearing in preprocessed C. A missing list selects compiler defaults.
        ignorelists = []
        for name in ('asan_ignorelist.txt', 'ubsan_ignorelist.txt'):
            try:
                contents = (resource_dir / 'share' / name).read_bytes()
            except FileNotFoundError:
                continue
            ignorelists.append((name, contents))
        return hashlib.sha256(repr((stamps, ignorelists)).encode()).hexdigest() if stamps else None
    except (OSError, subprocess.CalledProcessError):
        return None


def _cacheable_flags(flags):
    options = iter(flags)
    for flag in options:
        if flag == '-include':
            if next(options, None) is None:
                return False
        elif flag not in SHIM_CACHE_FLAGS:
            return False
    return True


def _shim_compiler(command, scratch, env, flags):
    # Use the same expansion of clock macros when ccache preprocesses and then
    # compiles on a miss. A caller can give the shim its own build epoch.
    env = dict(env)
    env.setdefault('SOURCE_DATE_EPOCH', '0')
    # Compiler wrappers and driver option overrides can replace the compiler's
    # inputs out of band.
    ccache = shutil.which('ccache')
    if (not ccache or 'SUNSTONE_HOST_CLANG' in env or 'CCC_OVERRIDE_OPTIONS' in env
            or not _cacheable_flags(flags)):
        return command, env
    compiler_inputs = _compiler_inputs(command, env)
    if compiler_inputs is None:
        return command, env
    # Preprocess on each lookup so a new higher-priority header invalidates the
    # result. Use a project cache independent of the user's ccache settings.
    cache_env = {key: value for key, value in env.items() if not key.startswith('CCACHE_')}
    cache_env.update(
        CCACHE_CONFIGPATH=os.devnull,
        CCACHE_DIR=str(SHIM_CACHE.resolve()),
        CCACHE_MAXSIZE='32MiB',
        CCACHE_TEMPDIR=scratch,
        CCACHE_NODIRECT='1',
        CCACHE_COMPILERCHECK='content',
        CCACHE_BASEDIR=str(ROOT),
        CCACHE_NAMESPACE=compiler_inputs,
    )
    return [ccache, *command, f'-ffile-prefix-map={ROOT}=src', '-fdebug-compilation-dir=.'], cache_env


def build(output, sources, name, defines=(), includes=(), flags=(), shim=True, link=(), deadline=None, objects=()):
    """Compile sources and the shim into output/name; return the executable path.

    Each source is a path under the repository root or an absolute path. Include
    paths are searched after checks/host and the kernel, before include/. objects are
    linked as they are: units an earlier build compiled (unit_object) with the same
    command, which a mutant that changes another unit can reuse (pass deadline when
    runtime/deadline.c is among them).
    """
    output = Path(output)
    output.mkdir(parents=True, exist_ok=True)
    target = output / name
    flags = tuple(flags)
    command = [str(CLANG), *FLAGS, *flags, '-I' + str(HOST), '-I' + str(KERNEL / 'include'),
               *('-I' + str(i) for i in includes), '-I' + str(ROOT / 'include'),
               *('-D' + d for d in defines)]
    units = [KERNEL / k for k in KERNEL_SOURCES] + [HOST / 'host_rtos.c'] if shim else []
    if deadline is None:
        deadline = any(str(x).endswith('runtime/deadline.c') for x in sources)
    if shim and deadline:
        units.append(HOST / 'host_deadline.c')
    env = environment()
    fixture_objects = []
    for source in sources:
        path = Path(source)
        path = path if path.is_absolute() else ROOT / path
        obj = unit_object(output, path)
        subprocess.run([*command, '-c', str(path), '-o', str(obj)], check=True, env=env)
        fixture_objects.append(str(obj))
    link_command = [str(CLANG), *SANITIZE, *link]
    link_inputs = [*fixture_objects, *map(str, objects), '-o', str(target)]
    if units:
        # Keep link inputs private so cache eviction cannot remove them. The
        # gate sets TMPDIR to the check step's scratch directory.
        with TemporaryDirectory(prefix='host-shim-') as scratch:
            compile_shim, shim_env = _shim_compiler(command, scratch, env, flags)
            shim_objects = []
            for unit in units:
                # Keep third-party warnings separate from fixture diagnostics.
                quiet = ['-Wno-error', '-w'] if unit.parent == KERNEL else []
                obj = str(Path(scratch) / f'{unit.name}.o')
                subprocess.run([*compile_shim, *quiet, '-c', str(unit), '-o', obj], check=True, env=shim_env)
                shim_objects.append(obj)
            subprocess.run([*link_command, *shim_objects, *link_inputs], check=True, env=env)
    else:
        subprocess.run([*link_command, *link_inputs], check=True, env=env)
    return target


def run(target, timeout=120):
    """Execute a fixture; return the completed process with text output."""
    return subprocess.run([str(target)], capture_output=True, text=True, env=environment(), timeout=timeout)


def mutated(output, source, old, new, name=None):
    """Write a copy of a source file with one exact text replaced; return its path.

    This builds a negative control: the same check, run against code that has the
    bug it guards reintroduced, must fail. The replaced text must occur exactly once.
    """
    path = Path(source)
    path = path if path.is_absolute() else ROOT / path
    text = path.read_text()
    assert text.count(old) == 1, ('mutation site must occur once', str(path), old)
    out = Path(output) / 'mutants' / (name or path.name)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(text.replace(old, new))
    return out
