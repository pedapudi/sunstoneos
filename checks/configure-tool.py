#!/usr/bin/env python3
"""Check the OS dependency paths and application selection in a scratch CMake project.

Usage: configure-tool.py --output DIR
"""
import argparse
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['tools/configure.py', 'cmake/external-applications.cmake', 'checks/image_dependencies.py',
                'sources.lock.json', 'tools/fetch-sources.py', 'tools/build-newlib-smp.py', 'tools/newlib_smp.py',
                'patches/newlib-reclaim.patch']
sys.path.insert(0, str(ROOT / 'checks'))
sys.path.insert(0, str(ROOT / 'tools'))


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check_registration(configure, cache, source, build):
    # Use the actual CMake cache and registration code, without a cross compiler.
    source.mkdir()
    (source / 'CMakeLists.txt').write_text(f"""
cmake_minimum_required(VERSION 3.24)
project(registration NONE)
set(SUNSTONE_SOURCE_ROOT "${{CMAKE_CURRENT_SOURCE_DIR}}")
include("{ROOT}/cmake/external-applications.cmake")
message(STATUS "registered=[${{registered}}]")
""")
    env = dict(os.environ, HOME=str(source), GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_SYSTEM=os.devnull)
    pinned = source / 'pinned'
    override = source / 'explicit'
    record = source / 'apps/mimus/source.json'
    record.parent.mkdir(parents=True)

    def pin(revision):
        record.write_text(json.dumps(dict(local_worktree='~/pinned', repository='https://example.invalid/mimus.git',
                                          revision=revision, branch='port/example', application_directory='sunstoneos')))
    pin('0123abc')

    def register(checkout):
        port = checkout / 'sunstoneos/cmake'
        port.mkdir(parents=True)
        (port / 'register.cmake').write_text('list(APPEND registered "${checkout}")\n')

    def check(expected, *args, error=None):
        command = configure.command(source, build, ['-DCMAKE_TOOLCHAIN_FILE=', *args], cache)
        done = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env)
        if error:
            assert done.returncode and error in ' '.join(done.stdout.split()), done.stdout
        else:
            assert done.returncode == 0 and f'registered=[{expected}]' in done.stdout, done.stdout

    select = '-DSUNSTONE_APPLICATION=mimus'
    hello = '-DSUNSTONE_APPLICATION=hello-compute'
    check('')
    check('', hello)
    check(None, select, error='git clone -b port/example https://example.invalid/mimus.git')
    register(override)
    check(override, f'-DSUNSTONE_EXTERNAL_APPLICATIONS={override}')
    check(override)
    register(pinned)
    check(f'{override};{pinned}', f'-DSUNSTONE_EXTERNAL_APPLICATIONS={override};{pinned};{override}')

    def git(*args):
        return subprocess.check_output(['git', '-C', str(pinned), *args], env=env, text=True).strip()

    git('init', '-q')
    git('add', 'sunstoneos')
    git('-c', 'user.name=Test', '-c', 'user.email=test@example.invalid', 'commit', '-qm', 'Application')
    check(None, '-DSUNSTONE_EXTERNAL_APPLICATIONS=', error='expected 0123abc')
    pin(git('rev-parse', 'HEAD'))
    check(pinned)
    check('', hello)
    check('', select, hello)
    check('', '-DSUNSTONE_APPLICATION=')


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--output', type=Path, required=True)
    out = parser.parse_args().output.resolve()
    import image_dependencies as dependencies
    configure = load('configure_check_tool', ROOT / 'tools/configure.py')
    lock = json.loads((ROOT / 'sources.lock.json').read_text())
    home = out / 'home'
    cache, source = home / '.cache/sunstoneos', out / 'src'
    sources, stacks, host = cache / 'sources', cache / 'sources/radio/stacks', cache / 'host'
    toolchain = host / lock['aarch64-newlib-toolchain']['directory']
    layout = {'freertos': sources / lock['freertos']['directory'], 'tinyusb': sources / lock['tinyusb']['directory'],
              'rsn': stacks / ('wpa_supplicant-' + lock['wpa-supplicant']['revision']),
              'headers': toolchain / 'aarch64-none-elf/include', 'newlib': toolchain,
              'bt_security': sources / 'bluetooth-security-zephyr-v4.2.1', 'bt_sbc': sources / 'bluetooth-msbc'}
    for path in layout.values():
        path.mkdir(parents=True, exist_ok=True)
    newlib = sources / lock['newlib']['directory']
    compiler = toolchain / 'libexec/gcc/aarch64-none-elf/14.3.1/cc1'
    for path in (cache / dependencies.LLVM_BIN / 'ld.lld', sources / lock['gpu-firmware']['archive'],
                 newlib / 'configure', compiler, *(toolchain / 'bin' / ('aarch64-none-elf-' + tool)
                                                  for tool in ('gcc', 'as', 'ar', 'ranlib'))):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(b'x')
    passed = []
    import newlib_smp
    prefix, _, identity = newlib_smp.distribution(cache, newlib, toolchain)
    for part in ('lib/libc.a', 'lib/libm.a', 'include/newlib.h'):
        path = prefix / 'aarch64-none-elf' / part
        path.parent.mkdir(parents=True, exist_ok=True)
        path.touch()
    assert dependencies.missing(cache) == [('newlib_smp', prefix, 'python3 tools/build-newlib-smp.py')]
    (prefix / 'build.json').write_text(json.dumps({'identity': identity}))
    shutil.copytree(prefix, host / 'newlib-smp-stale')
    os.utime(prefix, (1, 1))
    assert dependencies.paths(cache)['newlib_smp'] == prefix
    compiler.write_bytes(b'y')
    assert dependencies.missing(cache)[0][0] == 'newlib_smp'
    dependencies.cmake_arguments(cache, skip={'NEWLIB_SMP_ROOT'})
    compiler.write_bytes(b'x')
    passed.append('Newlib selection requires a completed install for the current inputs regardless of directory age')
    check_registration(configure, cache, source, out / 'registration')
    passed.append('CMake resolves only selected or explicit checkouts across cached configurations')
    # A one-off image must outlive its build tree. Capture the actual tree path
    # in the stand-in image so the test also checks cleanup after a failed build.
    with (source / 'CMakeLists.txt').open('a') as cmake:
        cmake.write("""
file(WRITE "${CMAKE_BINARY_DIR}/demo.elf" "${CMAKE_BINARY_DIR}")
add_custom_target(demo COMMAND "${CMAKE_COMMAND}" -E copy demo.elf "${CMAKE_SOURCE_DIR}/last-tree"
                       COMMAND "${CMAKE_COMMAND}" -E ${finish})
""")
    env = dict(os.environ, HOME=str(home.resolve()), SUNSTONE_HOST_SPACE='off')
    for finish in ('false', 'true'):
        image = out / finish / 'demo.elf'
        once = [sys.executable, '-B', str(ROOT / 'tools/configure.py'), '--once', str(source), str(image),
                '-DCMAKE_TOOLCHAIN_FILE=', '-Dfinish=' + finish]
        done = subprocess.run(once, capture_output=True, text=True, env=env)
        assert bool(done.returncode) == (finish == 'false'), (done.stdout, done.stderr)
        tree = (source / 'last-tree').read_text()
        assert not Path(tree).exists() and image.exists() == (finish == 'true')
    assert image.read_text() == tree and list(image.parent.iterdir()) == [image]
    done = subprocess.run(once, capture_output=True, text=True, env=env)
    assert done.returncode and 'already exists' in done.stderr and image.read_text() == tree
    passed.append('one-off builds publish only a successful image, refuse replacement and release both trees')
    # Simulate a disk fallback with scratch and output on the same volume.
    built = out / 'built.elf'
    built.write_bytes(b'elf')
    exported = out / 'exported.elf'
    configure.publish_image(built, exported)
    assert exported.samefile(built)
    isolated = out / 'isolated.elf'
    configure.publish_image(built, isolated)
    assert not isolated.samefile(built) and isolated.read_bytes() == b'elf'
    passed.append('same-volume exports reuse private images and isolate images with other links')
    # paths
    command = configure.command(source, out / 'build', ['-DSUNSTONE_A733_OS=ON', '-G', 'Ninja'], cache)
    assert command[:5] == ['cmake', '-S', str(source), '-B', str(out / 'build')] and command[-3:] == ['-DSUNSTONE_A733_OS=ON', '-G', 'Ninja'], command
    expect = {'FREERTOS_DIR': layout['freertos'], 'TINYUSB_DIR': layout['tinyusb'],
              'SUNSTONE_RSN_DIR': layout['rsn'], 'SUNSTONE_NETWORK_C_HEADERS': layout['headers'], 'NEWLIB_ROOT': layout['newlib'],
              'NEWLIB_SMP_ROOT': prefix, 'SUNSTONE_LLD': cache / dependencies.LLVM_BIN / 'ld.lld',
              'SUNSTONE_GPU_FIRMWARE': sources / lock['gpu-firmware']['archive'], 'SUNSTONE_BT_SECURITY_DIR': layout['bt_security'],
              'SUNSTONE_BT_SBC_DIR': layout['bt_sbc'], 'CMAKE_TOOLCHAIN_FILE': source / 'cmake/aarch64-clang.cmake'}
    for option, path in expect.items():
        assert '-D%s=%s' % (option, path) in command, (option, path)
    passed.append('pinned dependency options precede the caller\'s options')
    # override
    shutil.rmtree(layout['freertos'])
    command = configure.command(source, out / 'build', ['-DFREERTOS_DIR=/elsewhere'], cache)
    assert '-DFREERTOS_DIR=/elsewhere' in command and not any(c.startswith('-DFREERTOS_DIR=%s' % layout['freertos']) for c in command)
    passed.append('a -D of the caller replaces the pinned option and its dependency may be absent')
    # refusal
    shutil.rmtree(layout['rsn'])
    lean = out / 'lean'
    lean.mkdir()
    (lean / 'CMakeCache.txt').write_text('SUNSTONE_RADIO:BOOL=OFF\nSUNSTONE_GPU:BOOL=ON\n')
    args = ['-DFREERTOS_DIR=/elsewhere', '-DSUNSTONE_GPU:BOOL=OFF']
    command = configure.command(source, lean, args, cache)
    assert not any(arg.startswith(('-DSUNSTONE_RSN_DIR=', '-DSUNSTONE_GPU_FIRMWARE=', '-DSUNSTONE_BT_')) for arg in command)
    for reset in (['--fresh'], ['-U', 'SUNSTONE_RADIO']):
        try:
            configure.command(source, lean, args + reset, cache)
            raise AssertionError('re-enabling the radio should require its dependencies')
        except dependencies.MissingDependency as error:
            assert 'rsn' in str(error)
    passed.append('omitted devices need no firmware or radio libraries, including on reconfigure')
    try:
        configure.command(source, out / 'build', [], cache)
        raise AssertionError('missing dependencies were accepted')
    except dependencies.MissingDependency as error:
        text = str(error)
        assert 'freertos' in text and 'python3 tools/fetch-sources.py freertos' in text, text
        assert 'rsn' in text and 'python3 tools/fetch-sources.py wpa-supplicant' in text, text
        assert str(layout['freertos']) in text and str(layout['rsn']) in text, text
    passed.append('each missing OS dependency reports the command that supplies it')
    # cli
    done = subprocess.run([sys.executable, '-B', str(ROOT / 'tools/configure.py'), '--dry-run', str(ROOT), str(out / 'cli-build'), '-DX=1'],
                          capture_output=True, text=True, env=dict(os.environ, HOME=str(out / 'nohome')))
    assert done.returncode == 1 and 'provide it with' in done.stderr, (done.returncode, done.stderr)      # a home without a cache
    done = subprocess.run([sys.executable, '-B', str(ROOT / 'tools/configure.py'), '--dry-run', str(out), str(out / 'b')], capture_output=True, text=True)
    assert done.returncode == 2 and 'no CMakeLists.txt' in done.stderr, (done.returncode, done.stderr)
    passed.append('configure.py refuses in a home without the dependencies and for a directory that is not a source tree')
    for line in passed:
        print('PASS ' + line)


if __name__ == '__main__':
    main()
