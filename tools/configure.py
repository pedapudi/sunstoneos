#!/usr/bin/env python3
"""Configure a SunstoneOS cross build with the pinned OS dependencies.

Usage: configure.py [--dry-run] SRC BUILD [cmake options...]
       configure.py --once SRC PATH/TARGET.elf [-DNAME=VALUE ...]

--once builds TARGET in temporary storage and exports just the ELF to a new
path. Use CMAKE_BUILD_PARALLEL_LEVEL to set the job count. For repeated edits,
configure a persistent BUILD once and run cmake --build there.

The tool selects SRC's AArch64 Clang toolchain and the dependency paths from
checks/image_dependencies.py. A -D option overrides the corresponding path.
Missing OS dependencies are reported with their fetch commands. --dry-run
prints the command. CMake resolves application checkouts when it runs.

Build the target afterwards with the same PATH, for example
    PATH=~/.cache/sunstoneos/host/usr/lib/llvm-21/bin:$PATH cmake --build BUILD --target sunstone-a733-os -j8
"""
import errno
from fnmatch import fnmatchcase
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
sys.path.insert(0, str(ROOT / 'checks'))
import host_space
from host_evidence import copy_evidence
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
    arguments = dependencies.cmake_arguments(cache, skip=given)
    toolchain = [] if 'CMAKE_TOOLCHAIN_FILE' in given else ['-DCMAKE_TOOLCHAIN_FILE=%s' % (source / 'cmake/aarch64-clang.cmake')]
    return ['cmake', '-S', str(source), '-B', str(build), *toolchain, *arguments, *extra]


def temporary_build():
    ram = Path('/dev/shm')
    try:
        if (not os.statvfs(ram).f_flag & os.ST_NOEXEC and
                all(free >= floor for free, floor in zip(host_space.volume(ram), host_space.TMP_MINIMUM))):
            return tempfile.TemporaryDirectory(prefix='sunstone-image-', dir=ram)
    except OSError:
        pass  # The host may impose a per-user quota even when the volume has space.
    return tempfile.TemporaryDirectory(prefix='sunstone-image-', dir=host_space.use_disk_tmp(dependencies.CACHE / 'build'))


def publish_image(image, output):
    # The private build tree goes away on exit. Keep its inode if no other
    # name can alias the exported image, including when scratch fell back to disk.
    if image.stat().st_nlink == 1:
        try:
            os.link(image, output)
            return
        except OSError as error:
            if error.errno != errno.EXDEV:
                raise
    # Stage a sparse copy on the destination volume. Both paths refuse replacement.
    with tempfile.TemporaryDirectory(dir=output.parent) as staging:
        ready = Path(staging) / output.name
        copy_evidence(image, ready)
        os.link(ready, output)


def build_once(source, output, extra, env):
    """Use a private tree for a single image. Publish only after the post-link checks pass."""
    if output.suffix != '.elf' or not re.fullmatch(r'[A-Za-z0-9_][A-Za-z0-9_.+-]*', output.stem):
        raise ValueError('expected PATH/TARGET.elf')
    if any(not option.startswith('-D') or '=' not in option for option in extra):
        raise ValueError('--once accepts only -DNAME=VALUE options')
    if os.path.lexists(output):
        raise FileExistsError(f'output already exists: {output}')
    with temporary_build() as work:
        build = Path(work) / 'build'
        env.update(TMPDIR=work, TMP=work, TEMP=work)
        env.setdefault('CMAKE_BUILD_PARALLEL_LEVEL', '8')
        for step in (command(source, build, extra), ['cmake', '--build', str(build), '--target', output.stem]):
            status = subprocess.run(step, env=env).returncode
            if status:
                return status
        image = build / output.name
        if image.is_symlink() or not image.is_file():
            raise ValueError(f'target did not produce {output.name} in the build root')
        output.parent.mkdir(parents=True, exist_ok=True)
        publish_image(image, output)
        print(output, flush=True)
    return 0


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    if argv and argv[0] in ('-h', '--help'):
        print(__doc__)
        return 0
    mode = argv.pop(0) if argv and argv[0] in ('--dry-run', '--once') else None
    if len(argv) < 2:
        print(__doc__, file=sys.stderr)
        return 2
    source, build, extra = Path(argv[0]).resolve(), Path(argv[1]), argv[2:]
    if not (source / 'CMakeLists.txt').is_file():
        print('%s is not a source tree (no CMakeLists.txt)' % source, file=sys.stderr)
        return 2
    try:
        if mode == '--dry-run':
            print(shlex.join(command(source, build.resolve(), extra)))
            return 0
        if mode != '--once':
            host_space.use_disk_tmp(dependencies.CACHE / 'build')
        env = dict(os.environ, PATH=dependencies.host_path() + os.pathsep + os.environ.get('PATH', ''))
        if mode == '--once':
            return build_once(source, build, extra, env)
        return subprocess.run(command(source, build.resolve(), extra), env=env).returncode
    except (OSError, ValueError, RuntimeError) as error:
        print('refused: %s' % error, file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
