#!/usr/bin/env python3
"""Build the pinned static PowerVR Vulkan driver for AArch64 SunstoneOS."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import tarfile

from elftools.elf.elffile import ELFFile
from elftools.elf.constants import SH_FLAGS

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
HOST = runpy.run_path(str(ROOT / 'tools/gpu-vulkan.py'))
MESA_ARCHIVE = HOST['MESA_ARCHIVE']
ARCHIVE_HASH = HOST['MESA_SHA256']
VENV = HOST['PRODUCER_VENV']
GENERATOR_TARGETS = ('src/compiler/clc/mesa_clc', 'src/compiler/spirv/vtn_bindgen2', 'src/imagination/pdsc/pdsc_precomp',
                     'src/imagination/pco/uscgen/pco_clc')
DRIVER = 'src/imagination/vulkan/libsunstone_mesa_vulkan.a'
OPTIONS = (
    '-Dbuildtype=release', '-Dvulkan-drivers=imagination', '-Dplatforms=[]',
    '-Dgallium-drivers=[]', '-Dtools=[]', '-Dopengl=false', '-Degl=disabled', '-Dglx=disabled',
    '-Dgles1=disabled', '-Dgles2=disabled', '-Dgbm=disabled', '-Dllvm=disabled',
    '-Dmesa-clc=system', '-Dprecomp-compiler=system', '-Dshader-cache=disabled',
    '-Dvalgrind=disabled', '-Dlibunwind=disabled', '-Dlmsensors=disabled',
    '-Dxmlconfig=disabled', '-Dexpat=disabled', '-Dzlib=disabled', '-Dzstd=disabled',
    '-Dvideo-codecs=[]', '-Dbuild-tests=false', '--wrap-mode=nodownload',
)
CC = Path('/usr/bin/clang-21')
CXX = Path('/usr/bin/clang++-21')
AR = Path('/usr/bin/llvm-ar-21')
OBJCOPY = Path('/usr/bin/llvm-objcopy-21')
LLD = HOST['CACHE'] / 'host/usr/lib/llvm-21/bin/ld.lld'


def call(args, *, env=None, cwd=None):
    subprocess.run([str(arg) for arg in args], check=True, env=env, cwd=cwd)


def extract(source):
    with tarfile.open(MESA_ARCHIVE) as archive:
        for member in archive:
            name = Path(member.name).parts[1:]
            if name:
                member.name = str(Path(*name))
                archive.extract(member, source, filter='data')


def native_tools(output, jobs):
    env = HOST['producer_env']()
    source, build = output / 'src', output / 'build'
    if not (build / 'build.ninja').exists():
        extract(source)
        call([VENV / 'bin/meson', 'setup', build, source, *HOST['MESA_OPTIONS']], env=env)
    call([VENV / 'bin/ninja', '-C', build, '-j', jobs, *GENERATOR_TARGETS], env=env)
    paths = [str((build / name).parent) for name in GENERATOR_TARGETS]
    # Precompilers run on the build machine and may need its LLVM shared libraries.
    return {**env, 'PATH': ':'.join([*paths, env['PATH']])}


def cross_file(path, newlib, smp, source, build):
    sysroot = newlib / 'aarch64-none-elf'
    target_lib = smp / 'aarch64-none-elf/lib'
    gcc_lib = newlib / 'lib/gcc/aarch64-none-elf/14.3.1'
    # Where the checkout, the toolchain and this build live must not reach __FILE__ and the debug information of the archive,
    # which every image links. The names are those of the image builds (cmake/aarch64-clang.cmake); the longest root goes last
    # because the compiler uses the last map that matches.
    prefix = [f'-ffile-prefix-map={root}={name}' for root, name in sorted(
        [(ROOT, 'src'), (newlib, 'newlib'), (smp, 'newlib-smp'), (source, 'mesa-src'), (build, 'mesa-build')],
        key=lambda item: len(str(item[0])))]
    c = ['--target=aarch64-none-elf', '-march=armv8.1-a+lse', '-mtune=cortex-a76',
         '-ffunction-sections', '-fdata-sections', '-ftls-model=local-exec',
         '-DHAVE_SUNSTONEOS=1', '-D_GNU_SOURCE', '-D__DYNAMIC_REENT__=1',
         '-I' + str(HERE / 'runtime/include'),
         '-isystem', str(smp / 'aarch64-none-elf/include'), '-isystem', str(sysroot / 'include'),
         '-idirafter', str(ROOT / 'include'), '-include', 'alloca.h', *prefix]
    cxx = ['-fno-use-cxa-atexit', '-isystem', str(sysroot / 'include/c++/14.3.1'),
           '-isystem', str(sysroot / 'include/c++/14.3.1/aarch64-none-elf'), *c]
    link = ['--target=aarch64-none-elf', '--ld-path=' + str(LLD), '-nostdlib',
            '-L' + str(target_lib), '-L' + str(sysroot / 'lib'), '-L' + str(gcc_lib)]
    path.write_text(f"""[binaries]
c = {str(CC)!r}
cpp = {str(CXX)!r}
ar = {str(AR)!r}
strip = '/usr/bin/llvm-strip-21'
pkg-config = '/usr/bin/pkg-config'

[host_machine]
system = 'sunstone'
cpu_family = 'aarch64'
cpu = 'cortex-a76'
endian = 'little'

[built-in options]
c_args = {c!r}
cpp_args = {cxx!r}
c_link_args = {link!r}
cpp_link_args = {link!r}
b_staticpic = false

[properties]
needs_exe_wrapper = true
pkg_config_libdir = []
""")


def prepare(source, build_id, context_patch):
    extract(source)
    for patch in ('build.patch', 'portability.patch', 'bo-cache-flags.patch', 'pco-compute.patch',
                  'pco-prefetch.patch', 'pco-recurrence-unroll.patch', 'pco-register-affinity.patch',
                  'pco-float-groups.patch', 'pco-shared-offsets.patch',
                  'pco-general-groups.patch', 'pco-fp16.patch', 'pco-loop-coalesce.patch',
                  'winsys/platform.patch'):
        call(['patch', '--batch', '--forward', '--fuzz=0', '-p1', '-i', HERE / patch], cwd=source)
    subprocess.run(['patch', '--batch', '--forward', '--fuzz=0', '-p1'],
                   cwd=source, input=context_patch, check=True)
    destination = source / 'src/imagination/vulkan/winsys/sunstone'
    destination.mkdir()
    for file in sorted((HERE / 'winsys').glob('pvr_sunstone*')):
        shutil.copyfile(file, destination / file.name)
    (destination / 'pvr_sunstone_build_id.h').write_text(f'#define PVR_SUNSTONE_BUILD_ID "{build_id}"\n')
    call(['patch', '--batch', '--forward', '--fuzz=0', '-p1', '-i', HERE / 'winsys/compute-batch.patch'], cwd=source)


def link_driver(build, target):
    # Generated Vulkan dispatch tables name implementations through weak
    # references. Expose definitions from every archive member before GC.
    obj = target / 'mesa-vulkan.o'
    call([LLD, '-r', '--gc-sections', '-u', 'vk_icdGetInstanceProcAddr',
          '-u', 'vk_icdNegotiateLoaderICDInterfaceVersion', '-u', 'vk_icdGetPhysicalDeviceProcAddr',
          '--whole-archive', build / DRIVER, '--no-whole-archive', '-o', obj])
    size = dict(text=0, rodata=0, data=0, bss=0)
    constructors = []
    with obj.open('rb') as stream:
        elf = ELFFile(stream)
        assert elf['e_machine'] == 'EM_AARCH64' and elf['e_type'] == 'ET_REL'
        for section in elf.iter_sections():
            if section['sh_type'] == 'SHT_INIT_ARRAY':
                suffix = section.name.removeprefix('.init_array')
                # Ordinary data avoids creating a second ELF startup array.
                constructors.extend(['--set-section-type', f'{section.name}=1',
                                     '--rename-section', f'{section.name}=.sunstone_task_init_array{suffix}'
                                                         ',alloc,load,readonly,data,contents'])
            flags = section['sh_flags']
            if flags & SH_FLAGS.SHF_ALLOC:
                kind = ('rodata' if section['sh_type'] == 'SHT_INIT_ARRAY' else
                        'bss' if section['sh_type'] == 'SHT_NOBITS' else
                        'text' if flags & SH_FLAGS.SHF_EXECINSTR else
                        'data' if flags & SH_FLAGS.SHF_WRITE else 'rodata')
                size[kind] += section['sh_size']
        symbols = elf.get_section_by_name('.symtab')
        assert symbols.get_symbol_by_name('pvr_rogue_CreateGraphicsPipelines')
        assert symbols.get_symbol_by_name('vk_icdGetInstanceProcAddr')
    # Mesa constructors use the running application's TLS and pthread locks.
    if constructors:
        call([OBJCOPY, *constructors, obj])
    archive = target / 'libsunstone_mesa_sdk.a'
    call([AR, 'rcs', archive, obj])
    return archive, size


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--newlib', required=True, type=Path)
    parser.add_argument('--smp-newlib', required=True, type=Path)
    parser.add_argument('--jobs', default=6, type=int)
    args = parser.parse_args()
    with MESA_ARCHIVE.open('rb') as archive:
        digest = hashlib.file_digest(archive, 'sha256').hexdigest()
    if digest != ARCHIVE_HASH:
        parser.error('Mesa source does not match the pinned archive')
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    env = native_tools(out / 'native', args.jobs)
    # Never pass build-machine flags or package metadata to target compilers.
    for var in ('CC', 'CXX', 'CFLAGS', 'CXXFLAGS', 'LDFLAGS', 'PKG_CONFIG_PATH', 'LLVM_CONFIG'):
        env.pop(var, None)

    # Inputs address the patched source and its build. An edited overlay gets
    # a fresh source directory so no previous patch or Meson cache defines it.
    inputs = [Path(__file__), *sorted(HERE.glob('*.patch')), *sorted((HERE / 'winsys').glob('*')),
              *sorted((HERE / 'runtime/include').rglob('*.h')), ROOT / 'include/sunstone_app.h',
              ROOT / 'include/sunstone_gpu_vulkan.h']
    context_file = HERE / 'winsys/context-switch.patch'
    context_patch = context_file.read_bytes()
    key = hashlib.sha256()
    key.update(ARCHIVE_HASH.encode())
    for file in inputs:
        if file.is_file():
            key.update(file.relative_to(ROOT).as_posix().encode())
            key.update(context_patch if file == context_file else file.read_bytes())
    # The toolchain by its name and the SMP runtime by the digests of its installed files, not by where they are: the identity,
    # which is compiled into the driver, must not change with the directory they sit in.
    key.update(args.newlib.resolve().name.encode())
    key.update(json.dumps(json.loads((args.smp_newlib / 'build.json').read_text())['outputs'], sort_keys=True).encode())
    for compiler in (CC, CXX):
        key.update(subprocess.check_output([compiler, '--version']))
    key.update(repr(OPTIONS).encode())
    build_id = key.hexdigest()
    target = out / build_id[:16]
    target.mkdir(exist_ok=True)
    source, build = target / 'src', target / 'build'
    ini = target / 'sunstone.ini'
    if not (target / 'source-ready').exists():
        if source.exists():
            source.rename(target / f'interrupted-src-{os.getpid()}')
        prepare(source, build_id, context_patch)
        (target / 'source-ready').touch()
    if not (build / 'build.ninja').exists():
        cross_file(ini, args.newlib.resolve(), args.smp_newlib.resolve(), source, build)
        call([VENV / 'bin/meson', 'setup', build, source, '--cross-file', ini, *OPTIONS], env=env)
    call([VENV / 'bin/ninja', '-C', build, '-j', args.jobs, DRIVER], env=env)
    archive, size = link_driver(build, target)
    description = {'archive': str(archive), 'headers': str(source / 'include'), 'build_id': build_id,
                   'linked_driver_bytes': size,
                   'context_switch_sha256': hashlib.sha256(context_patch).hexdigest()}
    (out / 'artifacts.json').write_text(json.dumps(description, indent=2) + '\n')
    print(' '.join(f'{section}={count}' for section, count in size.items()))
    print(out / 'artifacts.json')


if __name__ == '__main__':
    main()
