#!/usr/bin/env python3
"""Resolve image inputs for tools/configure.py and clean builds.

Run this module to print the CMake options, one per line.
"""
import json
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import newlib_smp

CACHE = Path.home() / '.cache/sunstoneos'
LOCK = ROOT / 'sources.lock.json'
LLVM_BIN = 'host/usr/lib/llvm-21/bin'


class MissingDependency(FileNotFoundError):
    """One or more image dependencies are absent; the message names each with the command that provides it."""


def cadence_source(sources):
    return sources / json.loads(LOCK.read_text())['pcie-sunxi-cadence-combophy-c']['archive']


def _runtime(cache, source, toolchain):
    build = 'python3 tools/build-newlib-smp.py'
    try:
        prefix, _, identity = newlib_smp.distribution(cache, source, toolchain)
    except OSError as error:
        return error.filename or source, False, build

    # The installer creates the directory before it writes the build record.
    try:
        record = json.loads((prefix / 'build.json').read_text())
        target = prefix / 'aarch64-none-elf'
        ready = record['identity'] == identity and all(
            (target / part).is_file() for part in ('lib/libc.a', 'lib/libm.a', 'include/newlib.h'))
    except (OSError, ValueError, TypeError, KeyError):
        ready = False
    return prefix, ready, build


def locations(cache=CACHE, skip=()):
    """Map each required input to its path, availability and installation command."""
    cache = Path(cache)
    lock = json.loads(LOCK.read_text())
    sources = cache / 'sources'
    toolchain = cache / 'host' / lock['aarch64-newlib-toolchain']['directory']
    fetch = 'python3 tools/fetch-sources.py '
    install = fetch + '--cache ~/.cache/sunstoneos/host aarch64-newlib-toolchain'
    inputs = {}

    def add(name, path, command, *, file=False):
        if OPTIONS[name] not in skip:
            inputs[name] = path, path.is_file() if file else path.is_dir(), command

    for name in ('freertos', 'tinyusb'):
        add(name, sources / lock[name]['directory'], fetch + name)
    add('rsn', sources / 'radio/stacks' / ('wpa_supplicant-' + lock['wpa-supplicant']['revision']), fetch + 'wpa-supplicant')
    add('newlib', toolchain, install)
    add('headers', toolchain / 'aarch64-none-elf/include', install)
    add('lld', cache / LLVM_BIN / 'ld.lld', 'install LLVM 21 or pass -DSUNSTONE_LLD=/path/to/ld.lld', file=True)
    add('gpu_firmware', sources / lock['gpu-firmware']['archive'], fetch + 'gpu-firmware', file=True)
    add('bt_security', sources / 'bluetooth-security-zephyr-v4.2.1', fetch + 'bluetooth-security')
    add('bt_sbc', sources / 'bluetooth-msbc', fetch + 'bluetooth-msbc')
    if OPTIONS['newlib_smp'] not in skip:
        inputs['newlib_smp'] = _runtime(cache, sources / lock['newlib']['directory'], toolchain)
    return inputs


def missing(cache=CACHE):
    """List missing inputs and the commands to install them."""
    return [(name, path, command) for name, (path, ready, command) in locations(cache).items() if not ready]


def paths(cache=CACHE, skip=()):
    found = locations(cache, skip)
    absent = ['  %s: %s\n    provide it with: %s' % (name, path, command)
              for name, (path, ready, command) in found.items() if not ready]
    if absent:
        raise MissingDependency('image dependencies missing under %s:\n%s' % (cache, '\n'.join(absent)))
    return {name: path for name, (path, _, _) in found.items()}


# CMake cache variable of each dependency.
OPTIONS = {'freertos': 'FREERTOS_DIR', 'tinyusb': 'TINYUSB_DIR', 'rsn': 'SUNSTONE_RSN_DIR',
           'headers': 'SUNSTONE_NETWORK_C_HEADERS', 'newlib': 'NEWLIB_ROOT', 'newlib_smp': 'NEWLIB_SMP_ROOT',
           'lld': 'SUNSTONE_LLD', 'gpu_firmware': 'SUNSTONE_GPU_FIRMWARE', 'bt_security': 'SUNSTONE_BT_SECURITY_DIR',
           'bt_sbc': 'SUNSTONE_BT_SBC_DIR'}


def cmake_arguments(cache=CACHE, skip=()):
    """Return pinned build options. Skip dependencies supplied by the caller."""
    return ['-D%s=%s' % (OPTIONS[name], path) for name, path in paths(cache, skip).items()]


def host_path(cache=CACHE):
    """The directory of the host LLVM tools that the configure and the build put first on PATH."""
    return str(Path(cache) / LLVM_BIN)


if __name__ == '__main__':
    try:
        print('\n'.join(cmake_arguments()))
    except MissingDependency as error:
        sys.exit(str(error))
