#!/usr/bin/env python3
"""Configure a SunstoneOS cross build with the pinned OS dependencies.

Usage: configure.py [--dry-run] SRC BUILD [cmake options...]

The tool selects SRC's AArch64 Clang toolchain and the dependency paths from
checks/image_dependencies.py. A -D option overrides the corresponding path.
Missing OS dependencies are reported with their fetch commands. --dry-run
prints the command. CMake resolves application checkouts when it runs.

Build the target afterwards with the same PATH, for example
    PATH=~/.cache/sunstoneos/host/usr/lib/llvm-21/bin:$PATH cmake --build BUILD --target sunstone-a733-os -j8
"""
from fnmatch import fnmatchcase
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
sys.path.insert(0, str(ROOT / 'checks'))
import host_space
import image_dependencies as dependencies


def command(source, build, extra, cache=dependencies.CACHE):
    """The cmake argument list for SRC and BUILD, with the pinned dependency options before the caller's own."""
    # Respect the last -D and CMake's remembered device choices on reconfigure.
    settings = build / 'CMakeCache.txt'
    values = {}
    if '--fresh' not in extra and settings.is_file():
        values.update(re.findall(r'^(SUNSTONE_(?:GPU|RADIO|BLUETOOTH)):[^=]+=(.*)$', settings.read_text(), re.M))
    given = set()
    options = iter(extra)
    for item in options:
        if item in ('-D', '-U'):
            item += next(options, '')
        if item.startswith('-U'):
            values = {key: value for key, value in values.items() if not fnmatchcase(key, item[2:])}
        match = re.fullmatch(r'-D(\w+)(?::[^=]*)?=(.*)', item)
        if match:
            name, value = match.groups()
            given.add(name)
            values[name] = value

    def disabled(device):
        value = values.get('SUNSTONE_' + device, 'ON').upper()
        return value in ('', '0', 'OFF', 'FALSE', 'NO', 'N', 'IGNORE', 'NOTFOUND') or value.endswith('-NOTFOUND')

    if disabled('GPU'):
        given.add('SUNSTONE_GPU_FIRMWARE')
    if disabled('RADIO'):
        given.add('SUNSTONE_RSN_DIR')
    if disabled('RADIO') or disabled('BLUETOOTH'):
        given.update(('SUNSTONE_BT_SECURITY_DIR', 'SUNSTONE_BT_SBC_DIR'))
    arguments = dependencies.cmake_arguments(cache, supervised=True, skip=given)
    toolchain = [] if 'CMAKE_TOOLCHAIN_FILE' in given else ['-DCMAKE_TOOLCHAIN_FILE=%s' % (source / 'cmake/aarch64-clang.cmake')]
    return ['cmake', '-S', str(source), '-B', str(build), *toolchain, *arguments, *extra]


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    dry = False
    if argv and argv[0] in ('-h', '--help'):
        print(__doc__)
        return 0
    if argv and argv[0] == '--dry-run':
        dry = True
        argv = argv[1:]
    if len(argv) < 2:
        print('usage: configure.py [--dry-run] SRC BUILD [cmake options...]', file=sys.stderr)
        return 2
    source, build, extra = Path(argv[0]).resolve(), Path(argv[1]).resolve(), argv[2:]
    if not (source / 'CMakeLists.txt').is_file():
        print('%s is not a source tree (no CMakeLists.txt)' % source, file=sys.stderr)
        return 2
    try:
        cmake = command(source, build, extra)
    except dependencies.MissingDependency as error:
        print('refused: %s' % error, file=sys.stderr)
        return 1
    if dry:
        print(' '.join(shlex.quote(item) for item in cmake))
        return 0
    try:
        host_space.use_disk_tmp(dependencies.CACHE / 'build')
    except (OSError, ValueError, RuntimeError) as error:
        print('refused: %s' % error, file=sys.stderr)
        return 1
    env = dict(os.environ, PATH=dependencies.host_path() + os.pathsep + os.environ.get('PATH', ''))
    return subprocess.run(cmake, env=env).returncode


if __name__ == '__main__':
    sys.exit(main())
