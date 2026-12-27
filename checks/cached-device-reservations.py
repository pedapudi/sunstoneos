#!/usr/bin/env python3
"""Check the cached shared mappings, the eight-core barrier and the local device pools on eight QEMU CPUs.

The image links the table builder (platform/a733-smp-cached/memory.c), the cache enable (platform/a733/cpu_coherence.*), the
OS's barrier and preparation guard (apps/os/platform.c) and the local pools with the OS's linker script (apps/os/link.ld),
which reserves a 2 MiB write-back and a 2 MiB non-cacheable pool here. checks/cached-device-reservations.S replaces only the
release of the cores. Every core translates both pools and their borders at EL3 and at EL1."""
import argparse
import hashlib
import json
import os
import shlex
import shutil
import struct
import subprocess
from pathlib import Path
from elftools.elf.elffile import ELFFile
import harness  # noqa: E402
import guest_run

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['drivers/gpu', 'drivers/npu', 'kernel/scheduler', 'platform/a733', 'platform/a733-smp-cached',
                'platform/qemu-smp']
GATE_RUNS = [
    ['--output', '{output}', '--freertos', '{cache}/sources/FreeRTOS-Kernel-97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2', '--qemu', '{cache}/host/usr/bin/qemu-system-aarch64', '--lld', '{cache}/host/usr/lib/llvm-21/bin/ld.lld'],
]
CHECK_INPUTS = ['apps/os/platform.c', 'apps/os/link.ld', 'platform/a733-smp-cached/memory.c']


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--build-only', action='store_true')
    parser.add_argument('--resume-build', action='store_true')
    for name in ('freertos', 'qemu', 'lld'):
        parser.add_argument('--' + name, type=Path, required=True)
    args = parser.parse_args()
    out = args.output.resolve()
    if args.resume_build and (not out.is_dir() or (out / 'execute.log').exists()):
        raise RuntimeError('build resumption requires an existing directory without execution')
    out.mkdir(parents=True, exist_ok=args.resume_build)
    project, build = out / 'project', out / 'build'
    project.mkdir(exist_ok=args.resume_build)
    (project / 'CMakeLists.txt').write_text(f'''cmake_minimum_required(VERSION 3.24)
project(cached_device_check LANGUAGES C ASM)
set(SUNSTONE_SOURCE_ROOT "{ROOT}")
set(FREERTOS_DIR "{args.freertos.resolve()}")
include("{ROOT}/cmake/a733-smp-cached.cmake")
set(sources platform/a733-smp-cached/memory.c apps/os/platform.c
  platform/a733/cpu_coherence.c platform/a733/cpu_coherence.S platform/a733/cpu_start.c arch/aarch64/device_memory.c
  runtime/memory.c runtime/memmove.c runtime/device_memory_pool.c
  platform/a733/memory_reservations.c platform/a733/memory_uncached.c
  checks/cached-device-reservations.c checks/cached-device-reservations.S
  "${{FREERTOS_DIR}}/tasks.c" "${{FREERTOS_DIR}}/queue.c" "${{FREERTOS_DIR}}/list.c"
  "${{a733_build}}/port.c" "${{a733_build}}/portASM.S")
set(absolute_sources)
foreach(source IN LISTS sources)
  if(NOT IS_ABSOLUTE "${{source}}")
    set(source "{ROOT}/${{source}}")
  endif()
  list(APPEND absolute_sources "${{source}}")
endforeach()
add_executable(cached-device-check ${{absolute_sources}})
target_include_directories(cached-device-check PRIVATE "{ROOT}/platform/a733-smp-cached"
  "{ROOT}/include" "{ROOT}/runtime/include" "${{FREERTOS_DIR}}/include" "${{a733_build}}")
target_compile_definitions(cached-device-check PRIVATE SUNSTONE_SECURE_MONITOR=1 SUNSTONE_A733_SMP_DIAGNOSTIC=1)
target_compile_options(cached-device-check PRIVATE -march=armv8-a -mstrict-align
  $<$<COMPILE_LANGUAGE:C>:-mgeneral-regs-only> -ffreestanding -fno-builtin -fno-stack-protector
  -fno-unwind-tables -fno-asynchronous-unwind-tables -ffunction-sections -fdata-sections
  -O2 -g -Wall -Wextra -Werror)
target_link_options(cached-device-check PRIVATE -nostdlib -static -Wl,--gc-sections
  -Wl,--wrap=platform_panic -Wl,--defsym=__device_pool_size=2097152
  -Wl,--defsym=__uncached_pool_size=2097152
  "-Wl,-T,{ROOT}/apps/os/link.ld" "-Wl,-Map,{build}/cached-device-check.map")
set_target_properties(cached-device-check PROPERTIES SUFFIX ".elf"
  LINK_DEPENDS "{ROOT}/apps/os/link.ld")
# The image links the SMP port, which runs the partitioned kernel only (cmake/scheduler-partitioned.cmake).
sunstone_scheduler_partitioned_bind(cached-device-check "${{a733_build}}")
# Compile the actual primary handoff caller as well; the harness does not run GIC setup.
add_library(cached-device-continuation OBJECT "{ROOT}/platform/a733-smp-cached/continue.c")
foreach(property IN ITEMS INCLUDE_DIRECTORIES COMPILE_OPTIONS COMPILE_DEFINITIONS)
  get_target_property(value cached-device-check ${{property}})
  set_property(TARGET cached-device-continuation PROPERTY ${{property}} "${{value}}")
endforeach()
''')
    # Minimal immutable reset ROM: branch to the loaded image from secure EL3.
    rom = out / 'reset-rom.bin'
    rom.write_bytes(struct.pack('<IIQ', 0x58000040, 0xd61f0000, 0x41000000))
    environment = os.environ.copy()
    environment['PATH'] = str(args.lld.resolve().parent) + os.pathsep + environment.get('PATH', '')
    commands = []
    def run(name, command, timeout=None):
        commands.append(command)
        log, suffix = out / (name + '.log'), 0
        while log.exists():
            suffix += 1
            log = out / (name + '-' + str(suffix) + '.log')
        log.write_text('')
        try:
            r = guest_run.until_booted(lambda: subprocess.run(command, cwd=ROOT, text=True, stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, timeout=timeout, env=environment), lambda done: (done.stdout or '') + (done.stderr or ''))
        except subprocess.TimeoutExpired as error:
            output = error.stdout or b''
            log.write_text(output.decode(errors='replace') if isinstance(output, bytes) else output)
            raise
        log.write_text(r.stdout)
        if r.returncode:
            raise RuntimeError(f'{name} failed ({r.returncode}): {r.stdout[-6000:]}')
        return r.stdout
    try:
        run('configure', ['cmake', '-S', str(project), '-B', str(build),
            '-DCMAKE_TOOLCHAIN_FILE=' + str(ROOT / 'cmake/aarch64-clang.cmake'),
            '-DCMAKE_EXPORT_COMPILE_COMMANDS=ON',
            '-DSUNSTONE_LLD=' + str(args.lld.absolute()),
            '-DCMAKE_EXE_LINKER_FLAGS=--ld-path=' + str(args.lld.absolute())])
        run('build', ['cmake', '--build', str(build), '--target',
                      'cached-device-check', 'cached-device-continuation', '-j4'])
        binary = out / 'cached-device-reservations.elf'
        shutil.copy2(build / 'cached-device-check.elf', binary)
        with binary.open('rb') as stream:
            elf = ELFFile(stream)
            symbols = {s.name: s['st_value'] for s in elf.get_section_by_name('.symtab').iter_symbols()}
            layout = {name: symbols[name] for name in ('__bss_start', '__bss_end', '__heap_end',
                '__device_pool_start', '__device_pool_end', '__uncached_pool_start', '__uncached_pool_end',
                '__tables_start', '__tables_end', '__monitor_bss_start', '__monitor_bss_end')}
        assert layout['__device_pool_end'] - layout['__device_pool_start'] == 2097152
        assert layout['__bss_end'] <= layout['__device_pool_start'] < layout['__device_pool_end'] <= 0x41c00000
        assert layout['__uncached_pool_start'] == 0x41c00000 and layout['__uncached_pool_end'] == 0x41e00000
        assert layout['__tables_end'] - layout['__tables_start'] == 5 * 4096 + 64
        (out / 'layout.json').write_text(json.dumps(layout, indent=2) + '\n')
        dependencies = set()
        for path in build.rglob('*.obj.d'):
            data = path.read_text().replace('\\\n', ' ')
            dependencies.update(Path(p) for p in shlex.split(data.split(':', 1)[1]))
        dependencies.update([ROOT / 'checks/cached-device-reservations.py',
            ROOT / 'apps/os/link.ld', ROOT / 'cmake/a733-smp-cached.cmake',
            project / 'CMakeLists.txt', build / 'compile_commands.json'])
        inputs = {}
        for index, source in enumerate(sorted(p.resolve() for p in dependencies)):
            target = out / 'inputs' / str(index) / source.name
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(source, target)
            inputs[str(source)] = {'snapshot': str(target.relative_to(out)), 'sha256': sha(target)}
        (out / 'inputs.json').write_text(json.dumps(inputs, indent=2) + '\n')
        (out / 'execution-input.json').write_text(json.dumps({'elf_sha256': sha(binary),
            'rom_sha256': sha(rom), 'qemu_sha256': sha(args.qemu.resolve())}, indent=2) + '\n')
        if not args.build_only:
            run('execute', [str(args.qemu.resolve()), '-machine', 'virt,secure=on,virtualization=on',
                '-icount', 'shift=0,sleep=off', '-cpu', 'cortex-a55', '-smp', '8', '-m', '128M', '-nographic', '-monitor', 'none',
                '-serial', 'none', '-semihosting-config', 'enable=on,target=native',
                '-bios', str(rom), '-device', 'loader,file=' + str(binary)], timeout=60)
            (out / 'result.json').write_text(json.dumps({'passed': True, 'cores': 8,
                'limits': 'Actual AT/table/cache instructions and pool preparation with QEMU CPUs; no A733 cache/interconnect, CPU release, watchdog, device or scheduler qualification.'}, indent=2) + '\n')
    finally:
        (out / 'commands.json').write_text(json.dumps(commands, indent=2) + '\n')


if __name__ == '__main__':
    main()
