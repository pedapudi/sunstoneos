#!/usr/bin/env python3
"""Boot the SunstoneOS image on a virtual eight-core board in QEMU, through startup to the first application task.

The image is the OS as it is built for the A733 (apps/os, the
thermal, power-domain, clock-lease and rail-lease drivers, the precise-wait
runtime, the system registry, the storage service, SMP newlib and a real
application) on the FreeRTOS SMP port, with a virtual board under
platform/qemu-os in place of the A733 hardware. It boots as the A733 boots on
the bench: the check writes the runner's bench contract
(tools/board_images.py contract_bytes) with a FAT32 volume
(tools/fat32_image.py) whose /input files are the application's inputs, and
the board stamps the launcher's times and watchdog words, admits the contract
(apps/os/admission.c a733_smp_contract_valid, then os_boot_prepare) and starts
the OS (apps/os/main.c). The board also models the thermal sensors with
scripted temperatures and timing, the PMIC behind S_TWI0, the CPU PLLs, a
fixed-state USB device transport, and absent radio, Type-C, USB host, NPU and
GPU hardware. No OS source is edited; the board's hooks sit in
platform/qemu-os. No board is used.

The OS sources are the OS image's own: image_sources() configures the image
and reads its link, and EXCLUDED names, with reasons, the sources the virtual
board replaces or cannot run. An exclusion that matches nothing fails the
check, and so does a board source that the image links already.

Cases: normal start, with the volume mounted, to the first application and its
normal finish; a volume without the application's input, and a volume below
the admission floor; sensors not yet read, lost or reading CRITICAL; an OS
service that fails to start, stalls or whose transport is silent; the watchdog
renewal; application faults, thread-local storage and the pre-start yield (a
negative control that must fail with the reverted port); the application heap,
memory acquire and release, main stacks and init hooks; tasks created with
xTaskCreate beyond the boot slot count, deleted and created again, and a task
stack that overflows into its guard page; core 0's turn while the application's
cores spin; TLB invalidation, wake races,
notifications and real-time core placement. Test applications read their mode
from the volume's /input/mode (checks/qemu-os/mode.h).

Every case also counts the image's deadline-owner registrations. The board
wraps sunstone_deadline_register and reports, before each exit, how many tasks
claimed a precise-wait slot and how many were refused. A case fails when any
registration is refused, which means the image's slots (OS_DEADLINE_OWNERS)
were too few.
"""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import struct
import subprocess
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor

from elftools.elf.elffile import ELFFile

import harness
from harness import AR, CACHE, CLANG, LLD, environment

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]
QEMU = CACHE / 'host/usr/bin/qemu-system-aarch64'
PYTHON = sys.executable
OBJCOPY = '/usr/lib/llvm-21/bin/llvm-objcopy'


def freertos_dir():
    # The lock names the pinned tree; the cache also holds its .sha256 stamp
    # and may hold an earlier tree that tools/fetch-sources.py kept aside.
    name = json.loads((ROOT / 'sources.lock.json').read_text())['freertos']['directory']
    found = CACHE / 'sources' / name
    assert found.is_dir(), 'the pinned FreeRTOS kernel source is missing from the source cache'
    return found


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def run(command, log=None, **kwargs):
    command = [str(c) for c in command]
    done = subprocess.run(command, capture_output=True, text=True, **kwargs)
    if log is not None:
        with open(log, 'a') as stream:
            stream.write(' '.join(command) + '\n' + done.stdout + done.stderr)
    return done


# ---------------------------------------------------------------------------
# Image construction

DEFINES = ['-DSUNSTONE_A733_OS=1', '-DSUNSTONE_A733_SMP_DIAGNOSTIC=1', '-DSUNSTONE_BOARD_APPLICATION=1', '-DSUNSTONE_BOARD_USB2_DUAL=1', '-DSUNSTONE_TASK_DEADLINES=1',
           '-DSUNSTONE_A733_IRQ_TABLE=1', '-DSUNSTONE_CRUMBS=1', '-DSUNSTONE_DEADLINE_IMAGE_SLOTS=1',
           '-DSUNSTONE_IMAGE_TASK_COUNTS=1',
           # The patched tasks.c gives each core's current-task entry a cache line (include/sunstone_current_tcb.h).
           '-DportCURRENT_TCB_SHIFT=6', '-DSUNSTONE_SYSINFO=1', '-DSUNSTONE_SYSINFO_LOG=1',
           '-DSUNSTONE_SYSINFO_ACCOUNT=1', '-DSUNSTONE_SYSINFO_NO_RT_TASK_TIME=1', '-DSUNSTONE_SYSINFO_NET=1',
           '-DSUNSTONE_NEWLIB=1', '-DSUNSTONE_SMP_NEWLIB=1', '-D__DYNAMIC_REENT__=1']
CFLAGS = ['--target=aarch64-none-elf', '-march=armv8-a', '-mstrict-align', '-mgeneral-regs-only', '-ffreestanding',
          '-fno-builtin', '-fno-stack-protector', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
          '-Xclang', '-fstack-clash-protection', '-mstack-probe-size=4096',
          '-Wframe-larger-than=8192', '-Werror=frame-larger-than',
          '-ffunction-sections', '-fdata-sections', '-O2', '-g', '-Wall', '-Wextra', '-include', 'stdint.h']

# The image's own sources. checks/qemu-os-boot.py does not keep a copy of the OS source list: image_sources()
# configures the one OS image (sunstone-a733-os, the integration gate's "sup" variant) through the host
# configuration, CACHE/bin/cfg.sh, and reads which sources its link takes from the build files CMake writes. So a
# source added to the image's CMake lists (cmake/sunstone-os-core.cmake and the service libraries) is compiled here
# too, unless an exclusion below names it. Each exclusion gives the reason the virtual board does not run it, and
# must match a linked source: one that matches nothing fails the check, so the table cannot go stale.
IMAGE_TARGET = 'sunstone-a733-os'
IMAGE_CONFIGURE = ['-DSUNSTONE_APPLICATION=', '-DSUNSTONE_A733_OS=ON', '-DSUNSTONE_IRQ_FP_UNSAVED=ON',
                   '-DSUNSTONE_EXTERNAL_APPLICATIONS=']
EXCLUDED = [
    (r'^drivers/net/|^drivers/bluetooth/|^apps/os/bluetooth(-classic|-classic-audio|-classic-hfp)?\.c$|^apps/os/(board-radio|radio-bench)\.c$|^apps/os/radio_scan\.c$|^network/(?!allocator\.c$|ssh/)|'
     r'^apps/os/identity\.c$',
     'the AIC8800 radio, its SDIO transport, its Bluetooth controller with the controller service and its Classic '
     'profiles, the scan producer and the network task (all of which run in the radio owner), and the chip-ID '
     'read: the virtual board has no radio '
     '(platform/qemu-os/absent.c); apps/os/radio.c is linked and finds no radio. The shell (network/ssh) is linked: '
     'the console and the OS command table use it'),
    (r'^drivers/crypto/|^apps/os/ce\.c$', 'the Crypto Engine and its owner, which the virtual board does not model; '
     'absent.c starts no CE owner'),
    (r'^drivers/usb/(?!a733_usb_platform\.c$)|^apps/os/usb0\.c$|^apps/os/client\.c$|^apps/os/usb-memory\.c$|^platform/a733/typec_native\.c$|'
     r'^apps/os/host_irq\.c$',
     'the USB controllers, Type-C and the USB2 owner with its NC memory and its interrupt binding: board.c gives a fixed-state USB device transport instead; the '
     'platform adapter a733_usb_platform.c is linked'),
    (r'^drivers/storage/(sunxi_mmc|sunxi_sdio|sdio_card|a733_mmc_platform|a733_mmc_platform_native)\.c$|^apps/os/large_sd\.c$',
     'the SD/MMC and SDIO hosts and the SD0 binding: every image links platform/qemu-os/sd_hw.c, an SD0 without a card, under the '
     'SD0 owner'),
    (r'^drivers/i2c/a733_twi(_native)?\.c$', 'the TWI controller adapter: mmio.c models S_TWI0 and the PMIC behind it'),
    (r'^apps/os/gpu(-share)?\.c$|^drivers/gpu/(gpu_queue|pvr_\w+|a733_gpu_(performance|platform|platform_native|power))\.c$|'
     r'^platform/a733/gpu_\w+\.c$',
     'the PowerVR GPU, its firmware, memory and queue owner, which the virtual board does not model: absent.c answers '
     'that the GPU queue is idle and owns no performance block. runtime/gpu_call.S '
     'stays: with no dispatcher linked, its weak default refuses every GPU call'),
    (r'^drivers/gpu/gicv3_spi\.c$', 'the GICv3 SPI helper: board.c supplies gicv3_spi_mask, _rearm and _masked'),
    (r'^drivers/dram/', 'the DRAM decode probe, which needs the A733 DRAM controller'),
    (r'^apps/os/cpu-return(-entry)?\.c$', 'the CPU return: absent.c answers that no CPU return is '
     'requested'),
    (r'^apps/os/(irq|npu-observe)\.c$',
     'A733-only paths that platform/qemu-os/platform.c, board.c or absent.c supply'),
    (r'^platform/a733-smp-cached/(memory\.c|start\.S|continue\.c)$|^platform/a733/(cpu_coherence|cpu_entry|cpu_entry_native|'
     r'cpu_start|fault|memory_reservations|memory_uncached)\.(c|S)$|^runtime/memory_unaligned\.c$|'
     r'^apps/os/(boot|platform)\.c$|^apps/os/continue\.S$',
     'the A733 platform layer, with the OS image\'s EL3 boot, platform hooks and EL1 continuation: '
     'platform/qemu-os/start.S and platform.c replace it'),
    (r'^kernel/scheduler/', 'the owner scheduler: every image links its sources'),
    (r'^runtime/(cxx_terminate|new_delete)\.cc$', 'the virtual board links C applications and uses the OS SMP C library'),
]
# Sources the virtual board links that the image does not: the virtual SD hardware. The GPU call stub is the image's own
# (every image links the GPU queue).
ADDED = ['platform/qemu-os/sd_hw.c']
_IMAGE_SOURCES, _IMAGE_SOURCES_LOCK = {}, threading.Lock()


def image_sources(work):
    """The repository sources the one OS image links, in link order: configure it into work, then map each object of
    its link (link.txt) to its source through its library's build.make. Configured once per run: the images of a run
    build in parallel threads and share the one configure."""
    work = Path(work).resolve()
    with _IMAGE_SOURCES_LOCK:
        if work not in _IMAGE_SOURCES:
            _IMAGE_SOURCES[work] = configured_sources(work)
        return _IMAGE_SOURCES[work]


def image_link_args(work):
    link = shlex.split((work / 'build/CMakeFiles' / (IMAGE_TARGET + '.dir') / 'link.txt').read_text())
    # CMake moves the objects into response files (@CMakeFiles/...rsp, relative to the build directory) when the link
    # command would be too long, which depends on the build directory's path length.
    return [x for w in link for x in (shlex.split((work / 'build' / w[1:]).read_text()) if w.startswith('@') else [w])]


def configured_sources(work):
    work.mkdir(parents=True, exist_ok=True)
    done = run([CACHE / 'bin/cfg.sh', ROOT, work / 'build', '-DPython3_EXECUTABLE=' + PYTHON, *IMAGE_CONFIGURE],
               work / 'configure.log')
    assert done.returncode == 0, 'the OS image configure failed:\n' + done.stdout[-2000:] + done.stderr[-2000:]
    build = work / 'build'
    files = build / 'CMakeFiles'
    # Objects from an entire CMake object library can have absolute paths.
    # Match their build rules by the same relative paths as local objects.
    objects = [str((build / w).relative_to(build)) for w in image_link_args(work) if w.endswith('.obj')]
    source_of = {}
    for library in sorted({o.split('/')[1] for o in objects}):
        for line in (files / library / 'build.make').read_text().splitlines():
            m = re.match(r'^(CMakeFiles/\S+\.obj): (\S+)$', line)
            if m and not m.group(2).endswith(('flags.make', 'compiler_depend.ts')):
                source_of[m.group(1)] = m.group(2)
    root, sources = str(ROOT) + '/', []
    for o in objects:
        assert o in source_of, ('no source for a linked object', o)
        # Generated units and the pinned third-party sources live outside the tree; the virtual board builds its own.
        if source_of[o].startswith(root) and source_of[o][len(root):] not in sources:
            sources.append(source_of[o][len(root):])
    assert 'apps/os/start.c' in sources and len(sources) > 100, ('implausible OS image source list', len(sources))
    return sources


def qemu_sources(work):
    """The OS and driver sources of the virtual board's image: the OS image's, without the exclusions, then ADDED."""
    linked = image_sources(work)
    unmatched = [pattern for pattern, _ in EXCLUDED if not any(re.search(pattern, s) for s in linked)]
    assert not unmatched, ('an exclusion matches no source the OS image links; remove it', unmatched)
    linked_too = [s for s in ADDED + BOARD_SOURCES if s in linked]
    assert not linked_too, ('a source the virtual board adds is linked by the OS image already', linked_too)
    return [s for s in linked if not any(re.search(p, s) for p, _ in EXCLUDED)] + ADDED


# Units that include the A733 platform's boot.h.
QUOTE_A733 = {'drivers/gpu/a733_gpu_resources_native.c', 'drivers/i2c/a733_i2c.c'}
# The virtual board.
BOARD_SOURCES = ['platform/qemu-os/start.S', 'platform/qemu-os/platform.c', 'platform/qemu-os/board.c',
                 'platform/qemu-os/mmio.c', 'platform/qemu-os/absent.c']


class Image:
    """Compile and link one image of the virtual board.

    Objects are shared between the images of one run when their source and
    flags are the same."""

    def __init__(self, work, services_source=None, extra_defines=(), extra_sources=(), latency=False,
                 board_source=None, replace=None, extra_units=(), scheduler_dir=None, extra_libraries=()):
        self.work = Path(work)
        # Further replacements of image sources ({repository path: file}) and units outside the repository.
        self.replace = {ROOT / k: Path(v) for k, v in (replace or {}).items()}
        self.extra_units = list(extra_units)
        self.extra_libraries = list(extra_libraries)
        # A directory holding a replacement kernel/scheduler/freertos.c, searched before kernel/scheduler; None keeps the repository's file.
        self.scheduler_dir = Path(scheduler_dir) if scheduler_dir else None
        self.extra_sources = list(extra_sources)
        self.latency = latency
        self.services_source = Path(services_source) if services_source else ROOT / 'apps/os/services.c'
        self.board_source = Path(board_source) if board_source else ROOT / 'apps/os/main.c'
        self.defines = DEFINES + list(extra_defines)
        self.kernel = freertos_dir()
        self.log = self.work / 'build.log'

    def patch(self, output, source, patch):
        done = run(['patch', '--fuzz=0', '--reject-file=-', '--output', output, source, ROOT / 'patches' / patch], self.log)
        assert done.returncode == 0, 'patch failed: ' + patch + '\n' + done.stdout + done.stderr

    def prepare_kernel(self):
        k, port = self.work / 'freertos', self.kernel / 'portable/GCC/ARM_CR82'
        k.mkdir(parents=True, exist_ok=True)
        self.patch(k / 'port-base.c', port / 'port.c', 'freertos-smp-c.patch')
        self.patch(k / 'port-priv.c', k / 'port-base.c', 'freertos-smp-privileged.patch')
        self.patch(k / 'portASM-base.S', port / 'portASM.S', 'freertos-smp-asm.patch')
        self.patch(k / 'portmacro-base.h', port / 'portmacro.h', 'freertos-smp-macro.patch')
        if self.latency:
            # The latency diagnostic's instrumented port (cmake/latency-instrumentation.cmake).
            self.patch(k / 'port.c', k / 'port-priv.c', 'freertos-latency-c.patch')
            self.patch(k / 'portASM.S', k / 'portASM-base.S', 'freertos-latency-asm.patch')
            self.patch(k / 'portmacro.h', k / 'portmacro-base.h', 'freertos-latency-macro.patch')
        else:
            for name, source in (('port.c', 'port-priv.c'), ('portASM.S', 'portASM-base.S'), ('portmacro.h', 'portmacro-base.h')):
                shutil.copy(k / source, k / name)
        # The private owner scheduler (cmake/scheduler-partitioned.cmake, sunstone_scheduler_partitioned_prepare).
        self.patch(k / 'tasks-smp.c', self.kernel / 'tasks.c', 'freertos-smp-tasks.patch')
        include = k / 'include'
        include.mkdir(exist_ok=True)
        for header in (self.kernel / 'include').glob('*.h'):
            shutil.copy(header, include / header.name)
        self.patch(include / 'FreeRTOS.h', self.kernel / 'include/FreeRTOS.h', 'freertos-partitioned-layout.patch')
        self.patch(k / 'tasks-layout.c', k / 'tasks-smp.c', 'freertos-partitioned-tasks.patch')
        self.patch(k / 'tasks.c', k / 'tasks-layout.c', 'freertos-partitioned-api.patch')
        self.patch(k / 'portASM-owner.S', k / 'portASM.S', 'freertos-partitioned-port-asm.patch')
        shutil.copy(k / 'portASM-owner.S', k / 'portASM.S')
        for name in ('queue', 'event_groups', 'stream_buffer', 'timers'):
            shutil.copy(self.kernel / (name + '.c'), k / (name + '.c'))
        done = run(['patch', '--fuzz=0', '--reject-file=-', '-d', k, '-p0', '-i',
                    ROOT / 'patches/freertos-partitioned-objects.patch'], self.log)
        assert done.returncode == 0, 'patch failed: freertos-partitioned-objects.patch\n' + done.stdout + done.stderr
        return k

    def includes(self, generated):
        sources = CACHE / 'sources/radio/stacks'
        rsn = [d for d in sorted(sources.glob('wpa_supplicant-*')) if d.is_dir()][0]
        first = [*([self.scheduler_dir] if self.scheduler_dir else []), ROOT / 'kernel/scheduler', self.work / 'freertos/include']
        return ['-I' + str(p) for p in (
            *first, generated, ROOT / 'platform/qemu-os', ROOT / 'apps/os', ROOT / 'apps/os/config',
            ROOT / 'platform/a733-smp-cached', ROOT / 'include',
            self.kernel / 'include', self.work / 'freertos', ROOT / 'network/include', ROOT / 'network',
            ROOT / 'network/ssh',
            rsn / 'src', rsn / 'src/utils')] + [
            '-isystem', str(self.libc.parent.parent / 'include')]

    def compile_all(self, units, generated):
        self.work.mkdir(parents=True, exist_ok=True)
        flags = CFLAGS + self.defines + self.includes(generated)
        flags += ['-march=armv8.1-a+lse']
        objects, jobs = [], []
        for source, extra in units:
            source = Path(source)
            unit_flags = flags if source.suffix != '.S' else [f for f in flags if f not in (
                '-mgeneral-regs-only', '-Xclang', '-fstack-clash-protection', '-mstack-probe-size=4096',
                '-Wframe-larger-than=8192', '-Werror=frame-larger-than')]
            if source.suffix == '.S':
                i = unit_flags.index('-include')
                unit_flags = unit_flags[:i] + unit_flags[i + 2:]
            obj = self.work / 'obj' / (hashlib.sha1(str(source).encode()).hexdigest()[:8] + '-' + source.stem + '.o')
            obj.parent.mkdir(exist_ok=True)
            objects.append(obj)
            jobs.append(([CLANG, *unit_flags, *extra, '-c', source, '-o', obj], source))
        def one(job):
            command, source = job
            done = run(command, self.log)
            assert done.returncode == 0, 'compile failed: %s\n%s' % (source, done.stderr)
        with ThreadPoolExecutor(max_workers=min(12, os.cpu_count() or 4)) as pool:
            list(pool.map(one, jobs))
        return objects

    def object(self, source, extra=()):
        return (Path(source), tuple(extra))

    def application(self, name, sources):
        """The wrapper that reports one application's first instruction, and its units. The image's tables
        (apps/os/image-tables.c) are compiled with the application's name and entry, as cmake/sunstone-image.cmake does."""
        cname = name.replace('-', '_')
        generated = self.work / 'app' / name
        generated.mkdir(parents=True, exist_ok=True)
        (generated / 'wrap.c').write_text(
            '#include "sunstone_app.h"\n#include "qemu_os.h"\n'
            'extern void __real_%s_main(void);\n'
            'void __wrap_%s_main(void)\n'
            '{ qemu_os_app_entry("%s"); __real_%s_main(); }\n' % (cname, cname, name, cname))
        units = [(generated / 'wrap.c', ())] + [(ROOT / s, ()) for s in sources]
        tables = ('-DSUNSTONE_APPLICATION_NAME="%s"' % name, '-DSUNSTONE_APPLICATION_ENTRY=%s' % cname)
        return generated, units, '--wrap=%s_main' % cname, tables

    def build(self, application, services_source=None, define=(), cache=None, wraps=(), linker=None):
        """Link the image; returns the ELF path."""
        generated, app_units, wrap, tables = application
        k = self.prepare_kernel()
        configuration = self.work.parent / 'os-image-sources'
        sources = qemu_sources(configuration)
        link = image_link_args(configuration)
        self.libc = next(Path(arg) for arg in link if arg.endswith('/libc.a'))
        libgcc = next(Path(arg) for arg in link if arg.endswith('/libgcc.a'))
        heap = next(arg.split('=')[-1] for arg in link if '--defsym=__runtime_heap_size=' in arg)
        units = [(ROOT / s, ('-iquote', str(ROOT / 'platform/a733')) if s in QUOTE_A733 else
                  tables if s == 'apps/os/image-tables.c' else ())
                 for s in sources + BOARD_SOURCES + [e for e in self.extra_sources if e not in sources]]
        assert 'apps/os/image-tables.c' in sources, 'the OS image no longer links apps/os/image-tables.c'
        app_first = len(units)
        units += app_units + self.extra_units
        units += [(k / 'tasks.c', ()), (k / 'port.c', ('-Dnpu_service_task_privileged=a733_storage_native_task_privileged',)),
                  (k / 'portASM.S', ()), (k / 'queue.c', ()),
                  (self.kernel / 'list.c', ())]
        units += [(k / name, ()) for name in ('event_groups.c', 'stream_buffer.c', 'timers.c')]
        units += [(ROOT / 'kernel/scheduler' / name, ()) for name in
                  ('owner.c', 'notification.c', 'deadline.c', 'freertos_registry.c', 'freertos_control.c')]
        replaced = {ROOT / 'apps/os/services.c': self.services_source, ROOT / 'apps/os/main.c': self.board_source,
                    **self.replace}
        # A replacement includes its original's quoted headers from the original's directory.
        units = [(replaced[u[0]], u[1] + ('-iquote', str(u[0].parent))) if replaced.get(u[0], u[0]) != u[0] else u
                 for u in units]
        objects = self.compile_all(units, generated)
        # The application's objects form libsunstone-app.a, which platform/qemu-os/link.ld places in the application image
        # area, as cmake/sunstone-image.cmake does for the board. A new archive replaces the last one whole.
        app_objects = objects[app_first:app_first + len(app_units)]
        objects = objects[:app_first] + objects[app_first + len(app_units):]
        archive = generated / 'libsunstone-app.a'
        fresh = generated / ('libsunstone-app.%d.a' % os.getpid())
        done = run([AR, 'rcsD', fresh, *app_objects], self.log)
        assert done.returncode == 0, 'archive failed:\n' + done.stderr
        os.replace(fresh, archive)
        elf = self.work / 'os.elf'
        # Every image counts its deadline registrations (platform/qemu-os/board.c, DEADLINE-OWNERS) and creates the
        # board's monitor once the OS has prepared its task records.
        done = run([LLD, '--error-limit=0', '-nostdlib', '-static', '--gc-sections', wrap, '--wrap=sunstone_deadline_register',
                    '--wrap=vApplicationGetPassiveIdleTaskMemory', '--wrap=os_scheduler_tasks_prepare',
                    *['--wrap=' + w for w in wraps],
                    *(['--wrap=vApplicationIRQHandler'] if self.latency else []),
                    '-T', linker or ROOT / 'platform/qemu-os/link.ld', '-Map', self.work / 'os.map',
                    '--wrap=_impure_ptr', '--defsym=__runtime_heap_size=' + heap,
                    '-o', elf, *objects, '--whole-archive', archive, '--no-whole-archive',
                    *self.extra_libraries, self.libc, libgcc], self.log)
        assert done.returncode == 0, 'link failed:\n' + done.stderr
        return elf


# ---------------------------------------------------------------------------
# What the runner uploads: the bench contract, the bench volume, and the board's scenario

memory_layout = load('memory_layout', ROOT / 'tools/memory_layout.py')
board_images = load('board_images', ROOT / 'tools/board_images.py')
fat32_image = load('fat32_image', ROOT / 'tools/fat32_image.py')
CONTRACT_ADDRESS, SCENARIO_ADDRESS = 0x41e01000, 0x41e00000
# The bench volume, where the runner may place one: in the OS's memory ledger from 0x48000000 (apps/os/admission.c
# OS_VOLUME_FLOOR), on a 2 MiB boundary, outside the image and its application image area (0x80000000 here).
VOLUME_ADDRESS = 0x48000000
CARD_ADDRESS = 0x44000000           # platform/qemu-os/qemu_os.h QEMU_OS_CARD_ADDRESS
PL_PULL, PL_DRIVE = 1, 2  # platform/qemu-os/qemu_os.h
INFINITY = 2 ** 64 - 1


def elf_symbol(elf, symbol):
    """(address, size, section) of one symbol of a linked ELF."""
    info = ELFFile(open(elf, 'rb'))
    found = [s for s in info.get_section_by_name('.symtab').iter_symbols() if s.name == symbol]
    assert len(found) == 1, symbol
    return found[0]['st_value'], found[0]['st_size'], info.get_section(found[0]['st_shndx'])


def elf_bytes(elf, symbol, size):
    """The initialized bytes of one object in a linked ELF."""
    address, _, section = elf_symbol(elf, symbol)
    offset = address - section['sh_addr']
    return section.data()[offset:offset + size]


def bench_volume(files):
    """The bench volume as the runner builds it (tools/board_images.py prepare): a FAT32 disk holding the run's files
    (path, bytes), the files' size and the runner's free-space margin rounded up to 2 MiB, never below the FAT32 floor.
    Returns the tools/fat32_image.py Volume; its image is what the runner uploads."""
    content = sum(len(data) for _, data in files)
    block = board_images.BLOCK
    size = max(-(-(content + board_images.VOLUME_MARGIN) // block) * block, -(-fat32_image.minimum_size() // block) * block)
    return fat32_image.build(size, files)


def contract_for(elf, volume, epoch=0x1101, generation=0x2202, lease=0x3303, volume_base=VOLUME_ADDRESS,
                 *, bench_sd_write=None):
    """The bench contract page the runner uploads for the image (tools/board_images.py contract_bytes): version 3, boot
    source 2, the volume at VOLUME_ADDRESS, the run's identities and the image's build ID. The board's launcher
    (platform/qemu-os/board.c) fills the timing and watchdog words and publishes the magic, as apps/os/bench-launch.c does."""
    identity = elf_bytes(elf, 'a733_smp_build_id', 32)
    return board_images.contract_bytes(identity, epoch, generation, lease, volume_base, volume.size, bench_sd_write)


SCENARIO = struct.Struct('<3Q2I5Q5i5iQQQQQQ3Q')


def scenario(fault=0, first_ms=(2, 2, 2, 2, 2), temperature_c=(52, 60, 48, 55, 50), slope_mc=(0,) * 5,
             period_us=25000, usb_ready_ms=30, linger_us=0, limit_ms=8000, trace=0, hold_ms=0):
    """The board's behavior in one run; see platform/qemu-os/qemu_os.h."""
    first = [INFINITY if t is None else t * 1000 for t in first_ms]
    raw = SCENARIO.pack(0x514f535343454e31, 1, SCENARIO.size, fault, period_us, *first,
                        *[int(t * 1000) for t in temperature_c], *slope_mc,
                        usb_ready_ms * 1000, linger_us, limit_ms * 1000, trace, hold_ms * 1000, *([0] * 4))
    return raw


# ---------------------------------------------------------------------------
# Running the image

def adler32(data):
    a, b = 1, 0
    for byte in data:
        a = (a + byte) % 65521
        b = (b + a) % 65521
    return b << 16 | a


def mode_file(mode):
    """The /input/mode file of a test application (checks/qemu-os/mode.h)."""
    return ('/input/mode', struct.pack('<Q', mode))


# Every image's application lies in the application image area from 0x80000000 (platform/qemu-os/link.ld), in the upper
# memory of the 4 GiB virtual board that the platform maps (platform/qemu-os/platform.c).
MEMORY = '4G'


# QEMU runs the eight cores one after the other on one thread, and guest time advances by the instructions of the core whose
# turn it is. A turn lasts an eighth of the time to the machine's next timer (accel/tcg/tcg-accel-ops-icount.c
# icount_percpu_budget). When core 0's alarm has fired but core 0 has not had its turn, no OS timer may be armed, and
# the next one is QEMU's own 100 ms switch timer: each busy core then runs up to 12.5 ms, 33 ms of guest time, before core 0
# runs at all. On the board the cores run at once. A packet filter on the unused network device is a periodic timer that
# the guest cannot see. Its period is one OS tick, the shortest time an OS task sleeps between polls, so that a whole round of
# turns ends within a tick: 24000 counts of QEMU's 62.5 MHz counter (platform/qemu-os/platform.c a733_smp_counter).
ROUND_US = 384
BOUNDED_TURNS = ['-nic', 'user,id=turns', '-object', 'filter-buffer,id=round,netdev=turns,interval=%d' % ROUND_US]


def boot(elf, contract, volume, scenario_bytes, log, timeout=60, memory=MEMORY, extra=(), volume_base=VOLUME_ADDRESS):
    """One QEMU run: the image, the contract and the scenario at their pages, and the used part of the bench volume at
    VOLUME_ADDRESS (the rest of the volume is free clusters, which the emulator's RAM holds as zero, as the runner relies
    on). Returns the console text, the exit status and the wall seconds."""
    work = Path(elf).parent
    files = {'contract.bin': (contract, CONTRACT_ADDRESS), 'scenario.bin': (scenario_bytes, SCENARIO_ADDRESS),
             'volume.bin': (volume.image, volume_base)}
    files.update({'extra-%#x.bin' % address: (data, address) for address, data in extra})
    loaders = []
    for name, (data, address) in files.items():
        path = work / (Path(log).stem + '-' + name)
        path.write_bytes(data)
        loaders += ['-device', 'loader,file=%s,addr=%#x,force-raw=on' % (path, address)]
    # Guest time counts instructions, not the wall time of a loaded host: a service window or a
    # sensor deadline of the board then cannot expire because a vCPU thread was descheduled, nor, with BOUNDED_TURNS,
    # because other cores had long turns.
    command = [QEMU, '-machine', 'virt,gic-version=3,secure=off,virtualization=off',
               '-accel', 'tcg,thread=single', '-icount', 'shift=0,sleep=off',
               '-cpu', 'cortex-a76', '-smp', '8', '-m', memory, '-nographic', '-monitor', 'none',
               '-semihosting-config', 'enable=on,target=native', *BOUNDED_TURNS, '-kernel', elf, *loaders]
    start = time.monotonic()
    done = harness.run_qemu([str(c) for c in command], timeout)      # a kill twice is inconclusive (harness.KillInconclusive)
    output, status = done.stdout + done.stderr, done.returncode
    seconds = time.monotonic() - start
    Path(log).write_text(output)
    return output, status, seconds


def fields(line):
    return dict(re.findall(r'(\w+)=(\S+)', line))


def lines(output, tag):
    return [fields(l) | {'line': l} for l in output.splitlines() if l.startswith(tag)]


# ---------------------------------------------------------------------------
# Cases

FAILURES = ('PANIC', 'EXCEPTION', 'TIMEOUT', 'FAILURE-RECORD', 'STOP', 'SP-EL0-VIOLATION')


class Case:
    """The result of one boot: what the console said and what the cases may ask of it."""

    def __init__(self, name, output, status, seconds, log):
        self.name, self.output, self.status, self.seconds, self.log = name, output, status, seconds, log
        self.failure = (lines(output, 'FAILURE-RECORD') or [None])[0]
        self.main = (lines(output, 'APP-MAIN') or [None])[0]
        self.finished = (lines(output, 'APP-FINISHED') or [None])[0]
        self.cleared = (lines(output, 'THROTTLE-CLEARED') or [None])[0]
        # The tasks that registered a deadline owner and the first registrations refused.
        self.owners = (lines(output, 'DEADLINE-OWNERS') or [None])[0]

    def require(self, condition, message):
        assert condition, '%s: %s\n--- console (%s) ---\n%s' % (self.name, message, self.log, self.output[-3000:])

    def clean(self):
        """The run ended without a failure record, panic, exception, stop or timeout."""
        bad = [l for l in self.output.splitlines() if l.startswith(FAILURES)]
        self.require(not bad and self.status == 0, 'unexpected end: status %d, %s' % (self.status, bad[:3]))
        self.require(self.owners is not None, 'the run ended without its DEADLINE-OWNERS report')

    def owners_within_slots(self):
        """Every task that registered a deadline owner found a slot: no first registration was refused, so the image's
        slots (OS_DEADLINE_OWNERS, apps/os/os-services.h) were enough."""
        if self.owners is None:
            return
        registered, refused = (int(self.owners[k]) for k in ('registered', 'refused'))
        self.require(refused == 0, '%d tasks registered a deadline owner and %d were refused' % (registered, refused))

    def ran_on_after(self, group):
        """A device fault: the service named group recorded it and reported "no device", and the OS ran on. The run
        ended at the board's own end (status 0) with no stop, panic, exception or watchdog reset
        (apps/os/quiesce.c os_quiesce_fault_at)."""
        self.require(self.failure is not None and self.failure['group'] == group,
                     'no %s fault record: %s' % (group, self.failure and self.failure['line']))
        bad = [l for l in self.output.splitlines() if l.startswith(('PANIC', 'EXCEPTION', 'STOP', 'WATCHDOG-RESET', 'TIMEOUT'))]
        self.require(not bad and self.status == 0, 'the device fault stopped the board: status %d, %s' % (self.status, bad[:3]))

    def failed_with(self, group, detail=None):
        self.require(self.failure is not None and self.status == 3, 'no failure record (status %d)' % self.status)
        self.require(self.failure['group'] == group, 'failure names %s, expected %s' % (self.failure['group'], group))
        if detail is not None:
            self.require(int(self.failure['detail'], 16) == detail, 'failure detail %s, expected %#x' % (self.failure['detail'], detail))


def check_mmio_header():
    """platform/qemu-os/a733_mmio.h differs from include/a733_mmio.h only in its eight plain accessors."""
    real = (ROOT / 'include/a733_mmio.h').read_text()
    for width, ctype in ((8, 'uint8_t'), (16, 'uint16_t'), (32, 'uint32_t'), (64, 'uint64_t')):
        real = real.replace('{ return *(volatile const %s *)address; }' % ctype,
                            '{ return (%s)qemu_os_mmio_read(address, %d); }' % (ctype, width // 8))
        real = real.replace('{ *(volatile %s *)address = value; }' % ctype,
                            '{ qemu_os_mmio_write(address, %d, value); }' % (width // 8))
    marker = 'static inline uint8_t a733_mmio_read8('
    shadow = (ROOT / 'platform/qemu-os/a733_mmio.h').read_text()
    assert real[real.index(marker):].strip() == shadow[shadow.index(marker):].strip(), \
        'platform/qemu-os/a733_mmio.h no longer matches include/a733_mmio.h'


def unguarded_prestart_scheduler(work):
    """The directory of a kernel/scheduler/freertos.c from before the owner scheduler refused to
    yield or wait for an owner while the scheduler is not running (round 10 of the series).
    The board's first task changes its core affinity before the start; the old file then marks
    its own core for rescheduling and yields before any task stack is installed in SP_EL0."""
    source = (ROOT / 'kernel/scheduler/freertos.c').read_text()
    guard = '    if (!xSchedulerRunning) return false;\n'
    assert source.count(guard) == 1, 'ssKernelCanPreempt no longer refuses to yield before the start'
    source = source.replace(guard, '')
    begin = source.index('    if (!xSchedulerRunning) {\n        /* Boot has no running owner')
    end = source.index('        return changed;\n    }\n', begin) + len('        return changed;\n    }\n')
    source = source[:begin] + source[end:]
    directory = Path(work)
    directory.mkdir(parents=True, exist_ok=True)
    (directory / 'freertos.c').write_text(source)
    return directory


def a55_board(work):
    """An apps/os/main.c whose PMIC task is created on the A55 cluster, where every OS service created without an
    affinity ran before the service core became the default (include/os_space.h). Its vTaskCoreAffinitySet to core 0
    before the start is then a change, which the unguarded scheduler above turns into a yield."""
    source = (ROOT / 'apps/os/main.c').read_text()
    create = '        board.handles[i]=xTaskCreateStatic(functions[i].entry,names[i],stack_words,NULL,functions[i].priority,board.stacks[i],&board.tasks[i]);\n'
    assert source.count(create) == 1, 'apps/os/main.c no longer creates its tasks without an affinity'
    source = source.replace(create, create.replace('xTaskCreateStatic(', 'xTaskCreateStaticAffinitySet(').replace(
        '&board.tasks[i]);', '&board.tasks[i],A733_SMP_A55_MASK);'))
    assert source.count('            vTaskCoreAffinitySet(board.handles[i],1u);\n') == 1, \
        'the PMIC task no longer moves to core 0 before the start'
    directory = Path(work)
    directory.mkdir(parents=True, exist_ok=True)
    (directory / 'main.c').write_text(source)
    return directory / 'main.c'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    out = args.output
    out.mkdir(parents=True, exist_ok=False)
    assert QEMU.exists(), 'the cached QEMU is missing: ' + str(QEMU)
    started = time.monotonic()
    check_mmio_header()
    data = bytes((i * 7 + 3) & 255 for i in range(65536))
    expected = struct.pack('<IIQ', adler32(data), 0, len(data))
    results = []

    def build(name, application, sources, extra_defines=(), **kw):
        image = Image(out / name, extra_defines=list(extra_defines), **{k: v for k, v in kw.items() if k != 'linker' and k != 'wraps'})
        return image.build(image.application(application, sources), linker=kw.get('linker'), wraps=kw.get('wraps', ()))

    def build_hello(name, extra_defines=()):
        return build(name, 'hello-compute', ['apps/hello-compute/main.c'], extra_defines)

    def build_prestart_yield(scheduler, board):
        """The hello-compute image on an older kernel/scheduler directory and a board whose first task changes its core
        affinity before the scheduler starts."""
        return build('build-prestart-yield', 'hello-compute', ['apps/hello-compute/main.c'], scheduler_dir=scheduler,
                     board_source=board)

    def build_thread_local(name, keep_pointer=True, phase=32, zero_only=False):
        """The thread-local application. Without keep_pointer, the port's context restore
        leaves TPIDR_EL0 as it was (the negative control)."""
        class Unrestored(Image):
            def prepare_kernel(self):
                k = super().prepare_kernel()
                port = k / 'portASM.S'
                text = port.read_text()
                restore = '   MSR TPIDR_EL0, X0\n'
                assert text.count(restore) == 1, 'the port no longer restores TPIDR_EL0 in one place'
                port.write_text(text.replace(restore, ''))
                return k
        image_type = Image if keep_pointer else Unrestored
        image = image_type(out / name, extra_defines=['-DQEMU_TLS_ZERO_ONLY=1'] if zero_only else [])
        # Exercise legal first-byte offsets of the fixture's 64-byte-aligned
        # PT_TLS independently of the sizes of the kernel and libc data.
        image.work.mkdir(parents=True, exist_ok=True)
        linker = image.work / 'tls.ld'
        text = (ROOT / 'platform/qemu-os/link.ld').read_text()
        assert text.count('.tdata :') == 1
        linker.write_text(text.replace('.tdata :', f'.tdata (ALIGN(., 64) + {phase}) :'))
        application = image.application('thread-local', ['checks/qemu-os/thread-local-main.c'])
        return image.build(application, linker=linker)

    upper = ['-DQEMU_OS_UPPER=1']
    STORAGE_WRITE = ['apps/storage-write-test/main.c', 'apps/storage-write-test/sha256_ce.S']
    old_scheduler = unguarded_prestart_scheduler(out / 'prestart-yield-scheduler')
    with ThreadPoolExecutor(max_workers=8) as pool:
        jobs = {
            'os': pool.submit(build_hello, 'build-os'),
            # A CPU CRITICAL trip of 60 C (apps/os/thermal.c SUNSTONE_THERMAL_TEST_CRITICAL_MC): the board model's sensors
            # top out near 65 C, below the vendor's 110 C.
            'critical': pool.submit(build_hello, 'build-critical', ['-DSUNSTONE_THERMAL_TEST_CRITICAL_MC=60000']),
            'prestart': pool.submit(build_prestart_yield, old_scheduler, a55_board(out / 'prestart-yield-board')),
            'el0': pool.submit(build, 'build-el0-abort', 'el0-abort', ['checks/qemu-os/el0-abort-main.c']),
            'tls': pool.submit(build_thread_local, 'build-thread-local'),
            'tls_aligned': pool.submit(build_thread_local, 'build-thread-local-aligned', phase=0),
            'tls_zero': pool.submit(build_thread_local, 'build-thread-local-zero', phase=8, zero_only=True),
            'tls_unrestored': pool.submit(build_thread_local, 'build-thread-local-unrestored', False),
            'heap': pool.submit(build, 'build-heap', 'heap-test', ['checks/qemu-os/heap-main.c'], upper),
            'heap_ctor': pool.submit(build, 'build-heap-ctor', 'heap-test', ['checks/qemu-os/heap-ctor-main.c'], upper),
            # Tasks created with xTaskCreate from the init hook and the main task (checks/qemu-os/tasks-main.c).
            'tasks': pool.submit(build, 'build-tasks', 'tasks-test', ['checks/qemu-os/tasks-main.c'], upper),
            'slot1': pool.submit(build, 'build-slot1', 'slot1-test', ['checks/qemu-os/slot1-main.c'], upper),
            # The init hook creates its task by a direct FreeRTOS call.
            'slot1_direct': pool.submit(build, 'build-slot1-direct', 'slot1-test', ['checks/qemu-os/slot1-main.c'],
                                        upper + ['-DSLOT1_DIRECT_CREATE=1']),
            # A main stack of one 2 MiB block and 8 KiB, and one larger than the board's memory.
            'slot1_block': pool.submit(build, 'build-slot1-stack-block', 'slot1-test', ['checks/qemu-os/slot1-main.c'],
                                       upper + ['-DSLOT1_STACK_BYTES=0x202000u']),
            'slot1_huge': pool.submit(build, 'build-slot1-stack-huge', 'slot1-test', ['checks/qemu-os/slot1-main.c'],
                                      upper + ['-DSLOT1_STACK_BYTES=0xfffffff8u']),
            # The same application taking 1 GiB, which lies in level-1 slot 2, above the unmapped hole (step 6b).
            'upper': pool.submit(build, 'build-upper', 'slot1-test', ['checks/qemu-os/slot1-main.c'],
                                 upper + ['-DSLOT1_BYTES=0x40000000']),
            'memory': pool.submit(build, 'build-memory', 'memory-test', ['checks/qemu-os/memory-main.c'], upper),
            'notify': pool.submit(build, 'build-notify', 'notify-test', ['checks/qemu-os/notify-main.c']),
            'wake_race': pool.submit(build, 'build-wake-race', 'wake-race', ['checks/qemu-os/wake-race-main.c'],
                                     extra_sources=['checks/qemu-os/wake-race.c'], wraps=['board_service_blocked_wait']),
            'rt_declared': pool.submit(build, 'build-rt-declared', 'rt-cores-test', ['checks/qemu-os/rt-cores-main.c'],
                                       upper + ['-DTEST_RT_CORES_MASK=0xc2u']),
            'rt_spread': pool.submit(build, 'build-rt-spread', 'rt-cores-test', ['checks/qemu-os/rt-cores-main.c'],
                                     upper + ['-DTEST_RT_CORES_MASK=0xc2u', '-DA733_SMP_SERVICE_MASK=0x1Fu']),
            'rt_undeclared': pool.submit(build, 'build-rt-undeclared', 'rt-cores-test', ['checks/qemu-os/rt-cores-main.c'], upper),
            'rt_invalid': pool.submit(build, 'build-rt-invalid', 'rt-cores-test', ['checks/qemu-os/rt-cores-main.c'],
                                      upper + ['-DTEST_RT_CORES_MASK=0x03u']),
            # The storage-write application, which opens the card (ss_card_open) through the SD owner (apps/os/sd_owner.c) over
            # the board's RAM card (platform/qemu-os/sd_hw.c); with the upper memory mapped, so that the application's main
            # task has a tag; and with the service mask spread over cores 0 to 4
            # (include/a733_smp_placement.h A733_SMP_SERVICE_MASK).
            'storage_write': pool.submit(build, 'build-storage-write', 'storage-write', STORAGE_WRITE),
            'storage_write_space': pool.submit(build, 'build-storage-write-space', 'storage-write', STORAGE_WRITE, upper),
            'storage_write_spread': pool.submit(build, 'build-storage-write-spread', 'storage-write', STORAGE_WRITE,
                                                upper + ['-DA733_SMP_SERVICE_MASK=0x1Fu']),
        }
        # The invalidation task of apps/os/tlbi-issuer.c on core 5, in each form and period.
        for form, period in ((0, 1), (1, 1), (2, 10), (3, 1)):
            jobs['tlbi', form, period] = pool.submit(
                build, 'build-tlbi-%d-%d' % (form, period), 'tlbi-test', ['checks/qemu-os/tlbi-main.c'],
                ['-DSUNSTONE_TLBI_ISSUER=%d' % form, '-DSUNSTONE_TLBI_PERIOD_TICKS=%d' % period, '-DSUNSTONE_TLBI_CORE=5'],
                extra_sources=['apps/os/tlbi-issuer.c'])
        elfs = {k: v.result() for k, v in jobs.items()}
    built = time.monotonic() - started
    os_elf, el0_elf, prestart_elf = elfs['os'], elfs['el0'], elfs['prestart']
    tls_elf, tls_unrestored_elf = elfs['tls'], elfs['tls_unrestored']
    heap_elf, slot1_elf, slot1_direct_elf, upper_elf = elfs['heap'], elfs['slot1'], elfs['slot1_direct'], elfs['upper']
    tasks_elf = elfs['tasks']
    slot1_block_elf, slot1_huge_elf = elfs['slot1_block'], elfs['slot1_huge']
    memory_elf, notify_elf, wake_race_elf = elfs['memory'], elfs['notify'], elfs['wake_race']
    rt_declared_elf, rt_spread_elf = elfs['rt_declared'], elfs['rt_spread']
    rt_undeclared_elf, rt_invalid_elf = elfs['rt_undeclared'], elfs['rt_invalid']
    storage_write_elf, storage_write_space_elf = elfs['storage_write'], elfs['storage_write_space']
    storage_write_spread_elf = elfs['storage_write_spread']
    tlbi_elfs = {(f, p): elfs['tlbi', f, p] for f, p in ((0, 1), (1, 1), (2, 10), (3, 1))}

    class Pending:
        def __init__(self, value): self.value = value
        def result(self): return self.value
    tls_aligned, tls_zero, heap_ctor = Pending(elfs['tls_aligned']), Pending(elfs['tls_zero']), Pending(elfs['heap_ctor'])

    def run_case(name, elf, scenario_bytes, files=None, memory=MEMORY, extra=(), volume_base=VOLUME_ADDRESS,
                 *, bench_sd_write=None):
        """One boot of the image from a bench contract whose volume holds files (by default hello-compute's input,
        /input/data); extra are further (address, bytes) loads of the board's DRAM."""
        volume = bench_volume([('/input/data', data)] if files is None else list(files))
        contract = contract_for(elf, volume, volume_base=volume_base, bench_sd_write=bench_sd_write)
        output, status, seconds = boot(elf, contract, volume, scenario_bytes, out / (name + '.log'), memory=memory,
                                       extra=extra, volume_base=volume_base)
        case = Case(name, output, status, seconds, out / (name + '.log'))
        case.owners_within_slots()
        results.append(case)
        return case

    usb_delay_ms = 30
    # 1. Normal start from the bench contract: the launcher's stamps pass the OS's admission, the boot record names the
    # volume, the storage service mounts it, and the application reads its input from it (/input/data), finishes and
    # returns the Adler-32 of the file.
    c = run_case('normal-start', os_elf, scenario(usb_ready_ms=usb_delay_ms))
    c.clean()
    c.require(c.main is not None and c.main['name'] == 'hello-compute' and c.main['live'] == '1',
              'the application did not reach its main entry with the OS live')
    # The volume was mounted writable before the application started (apps/os/storage.c os_storage_mounted 2).
    c.require(c.main['storage'] == '2', 'the bench volume was not mounted when the application started: %s' % c.main['storage'])
    # hello-compute asks for no placement: its main task runs on any Cortex-A55 core (cores 0 to 5).
    c.require(int(c.main['core']) < 6, 'application placement differs')
    c.require(c.finished is not None and c.finished['status'] == '1', 'the application did not finish')
    c.require(bytes.fromhex(c.finished['result']) == expected, 'the result differs from the Adler-32 of the input file')
    # The result word beside the stop reason (SVC #0x5c0f): the payload's first word, the Adler-32, and its length.
    crumb = lines(c.output, 'RESULT-CRUMB')
    c.require(len(crumb) == 1 and int(crumb[0]['word'], 16) == adler32(data) and crumb[0]['bytes'] == str(len(expected)),
              'the result word differs from the result record: %s' % crumb)
    c.require(int(c.main['t_us']) <= int(c.finished['t_us']), 'the application finished before it started')
    c.require(c.cleared is not None, 'the OS never cleared the thermal throttle')
    boot_line = lines(c.output, 'BOOT')[0]
    c.require(boot_line['cores'] == '8' and int(boot_line['volume'], 16) == VOLUME_ADDRESS and int(boot_line['volume_bytes']) > 0,
              'the boot record does not name the bench volume: %s' % boot_line['line'])
    # The thermal service is created without an affinity, so it runs on the service core alone (include/os_space.h,
    # os_space_default_affinity). On the A55 mask it landed on CPU2, where the stage 7b latency series (2026-11-15)
    # showed slow busy wakes every 25 ms, the service's read period.
    space = lines(c.output, 'TASK-SPACE')
    c.require(len(space) == 1 and space[0].get('thermal_cores') == '1',
              'the thermal service may run outside the service core: %s' % (space,))

    # The volume is where the input came from: the same boot with a volume that lacks /input/data ends in the
    # application's own failure (apps/hello-compute/main.c, ss_fail(2) when the open fails).
    c = run_case('volume-without-input', os_elf, scenario(usb_ready_ms=usb_delay_ms), files=[('/input/other', data)])
    c.failed_with('APPLICATION')
    c.require(c.main is not None and c.finished is None, 'the application finished without its input file')
    # A contract whose volume lies below the ledger's floor (apps/os/admission.c OS_VOLUME_FLOOR) is refused before the
    # OS starts: the board's launcher reports the refusal.
    c = run_case('volume-below-floor-refused', os_elf, scenario(usb_ready_ms=usb_delay_ms), volume_base=0x46000000)
    c.require('launch contract refused' in c.output and c.main is None,
              'a contract with its volume below 0x48000000 was not refused: status %d' % c.status)

    # 2. Sensors not yet read when the application starts: the OS holds the throttle, the
    # application starts and finishes, and the throttle clears when the last sensor answers
    # (after the one-second freshness window, so the unread sensors also read as stale).
    c = run_case('sensors-not-yet-read', os_elf, scenario(first_ms=(2, 2, 2, 1500, 1500), usb_ready_ms=usb_delay_ms))
    c.clean()
    c.require(c.main is not None and c.main['throttled'] == '1' and int(c.main['t_us']) < 1_500_000,
              'the application did not start while sensors were unread')
    c.require(c.cleared is not None and int(c.cleared['t_us']) >= 1_500_000,
              'the throttle cleared before the last sensor was read')
    c.require(c.finished is not None and c.finished['status'] == '1', 'the application did not finish')

    # 3. A sensor that never answers: after five seconds without a reading the thermal owner
    # stops the OS and names itself.
    c = run_case('sensor-lost', os_elf, scenario(first_ms=(2, 2, None, 2, 2), usb_ready_ms=usb_delay_ms, limit_ms=9000,
                                                 hold_ms=9000))
    c.failed_with('THERMAL')
    c.require(5_000_000 <= int(c.failure['t_us']) < 6_500_000, 'the lost sensor was reported at %s us' % c.failure['t_us'])

    # 3b. A sensor that reads above the critical limit: the stop record carries the reading that caused it (a stop returns no
    # report; the runner reads this record after the reset). Channel 3 at 62 C against the image's 60 C test trip.
    c = run_case('sensor-critical-reading', elfs['critical'],
                 scenario(temperature_c=(52, 60, 48, 62, 50), usb_ready_ms=usb_delay_ms, limit_ms=9000))
    c.failed_with('THERMAL')
    word = int(c.failure['value'], 16)
    c.require(word >> 31 == 1 and not word >> 30 & 1 and (word >> 24 & 7) == 3 and 61_000 <= (word & 0xffffff) <= 63_000,
              'the stop record holds %#x, not channel 3 near 62000 mC' % word)

    # 4. A device fault is a "no device", not a stop: erased sensor calibration fails the thermal service at its start, the
    # record names it, and the OS runs on and serves the application's storage. Without readings the throttle never
    # clears, so no clock rises. The PMIC supplies every rail: its failure still stops the OS with a named record.
    c = run_case('service-start-fault-1', os_elf, scenario(fault=1, usb_ready_ms=usb_delay_ms))
    c.ran_on_after('THERMAL')
    c.require(int(c.failure['t_us']) < 1_000_000, 'the record came late: %s us' % c.failure['t_us'])
    c.require(c.finished is not None and bytes.fromhex(c.finished['result']) == expected,
              'the application did not finish while the thermal service was unavailable')
    c.require(c.cleared is None, 'the throttle cleared with no thermal service')
    c = run_case('service-start-fault-3', os_elf, scenario(fault=3, usb_ready_ms=usb_delay_ms))
    c.failed_with('PMIC')
    c.require(int(c.failure['t_us']) < 1_000_000, 'the record came late: %s us' % c.failure['t_us'])
    # A closed sensor clock is a state the thermal owner establishes itself: it reads GPADC24M before its lease, takes
    # the clock exclusively and configures it, so the application finishes.
    c = run_case('thermal-clock-closed', os_elf, scenario(fault=2, usb_ready_ms=usb_delay_ms))
    c.clean()
    c.require(c.finished is not None and bytes.fromhex(c.finished['result']) == expected,
              'the application did not finish after the thermal owner configured the closed sensor clock')

    # 5. The watchdog: the launcher arms WDT0 for four seconds and the OS never re-arms it; the supervisor renews it
    # while every service reports. A healthy boot outlives the first expiry and keeps renewing after the application
    # completes; a transport that stalls after it was ready is named by the supervisor; a transport that never reports
    # is reset by the watchdog at the first expiry.
    c = run_case('watchdog-renewed', os_elf, scenario(usb_ready_ms=usb_delay_ms, hold_ms=5000))
    c.clean()
    c.require(c.finished is not None and bytes.fromhex(c.finished['result']) == expected
              and int(c.finished['t_us']) >= 5_000_000, 'the boot did not outlive the first watchdog expiry')
    crumb = lines(c.output, 'RESULT-CRUMB')
    c.require(len(crumb) == 1 and int(crumb[0]['word'], 16) == adler32(data), 'the result word differs: %s' % crumb)
    c = run_case('service-stall', os_elf, scenario(fault=5, usb_ready_ms=usb_delay_ms, hold_ms=4000))
    c.failed_with('BOARD')
    c.require('STOP status=5 detail=2' in c.output, 'the supervisor did not name the stalled transport')
    word = int(c.failure['caller'], 16)
    c.require(word >> 28 == 4 and word >> 24 & 15 == 2, 'the stop record %#x does not name the stale transport' % word)
    c.require(1_000_000 <= int(c.failure['t_us']) < 2_500_000, 'the stall was reported at %s us' % c.failure['t_us'])
    c = run_case('service-silent', os_elf, scenario(fault=4, usb_ready_ms=usb_delay_ms, limit_ms=9000, hold_ms=5000))
    # At the launcher's first expiry (4 s) the supervisor, which runs every 20 ms, refuses renewal because the
    # transport never reported, and the armed watchdog expires at the same instant. Which happens first
    # depends on the phase between the two, which the deterministic clock fixes for a given image. Both
    # are the designed stop: the board's reset, or the supervisor's named stop of the silent transport.
    reset = lines(c.output, 'WATCHDOG-RESET')
    if reset:
        c.require(c.status == 5 and 4_000_000 <= int(reset[0]['t_us']) < 4_300_000, 'the reset came at the wrong time')
    else:
        c.failed_with('BOARD')
        c.require('STOP status=5 detail=2' in c.output, 'the supervisor did not name the silent transport')
        word = int(c.failure['caller'], 16)
        c.require(word >> 28 == 3 and word >> 24 & 15 == 2, 'the stop record %#x does not name the silent transport' % word)
        c.require(4_000_000 <= int(c.failure['t_us']) < 4_300_000, 'the stop came at %s us' % c.failure['t_us'])

    # 8. A data abort in an application task. The task runs at EL1, so the fault is an EL1 exception: the vector reports
    # it with the syndrome, the faulting instruction and the address, and the board stops (status 4).
    c = run_case('application-data-abort', el0_elf, scenario(usb_ready_ms=usb_delay_ms))
    c.require(c.main is not None and c.main['name'] == 'el0-abort' and c.main['core'] == '2', 'the application did not start')
    exception = lines(c.output, 'EXCEPTION')
    c.require(c.status == 4 and len(exception) == 1, 'no exception report (status %d)' % c.status)
    # EC 0x25: a data abort taken without a change of exception level; WnR and a level 2 translation fault (0x46).
    c.require(int(exception[0]['ESR'], 16) == 0x96000046 and int(exception[0]['FAR'], 16) == 0x7a000000,
              'the exception report differs: %s' % exception[0]['line'])
    symbol = [x for x in ELFFile(open(el0_elf, 'rb')).get_section_by_name('.symtab').iter_symbols()
              if x.name == 'el0_abort_main'][0]
    c.require(symbol['st_value'] <= int(exception[0]['ELR'], 16) < symbol['st_value'] + symbol['st_size'],
              'the faulting instruction %s lies outside the application main' % exception[0]['ELR'])
    c.require(c.finished is None, 'the application went on past the fault')
    # A board failure, not an application failure: the OS does not halt to serve its result (no stop, status 6); the
    # shortened WDT0 ends the run on the board (apps/os/boot.patch a733_smp_stop).
    c.require('STOP status=6' not in c.output, 'the OS took a stop after the EL1 fault')

    # 8a. C11 thread_local at EL0 (checks/qemu-os/thread-local-main.c): two tasks on core 2 switch at every tick
    # interrupt and every delay of the peer; each keeps its own block and thread pointer. The image's thread-local
    # template is the PT_TLS segment that the port's linker script lays out.
    tls_cases = [('thread-local', tls_elf, 32), ('thread-local-aligned', tls_aligned.result(), 0),
                 ('thread-local-zero', tls_zero.result(), 0)]
    for name, elf, phase in tls_cases:
        c = run_case(name, elf, scenario(usb_ready_ms=usb_delay_ms))
        c.clean()
        c.require(c.finished is not None and c.finished['status'] == '1', 'the application did not finish')
        failures, rounds, main, peer, first = struct.unpack('<5Q', bytes.fromhex(c.finished['result']))
        c.require(failures == 0 and rounds == 200, 'thread-local failures %d in %d rounds' % (failures, rounds))
        c.require(main and peer and main != peer and not ((main | peer) & 63), 'task thread pointers %#x %#x' % (main, peer))
        with open(elf, 'rb') as stream:
            image = ELFFile(stream)
            tls = next(p for p in image.iter_segments() if p['p_type'] == 'PT_TLS')
            value = image.get_section_by_name('.symtab').get_symbol_by_name('value')[0]
            expected = 16 + (tls['p_vaddr'] - 16) % tls['p_align'] + value['st_value']
            c.require(tls['p_align'] == 64 and tls['p_vaddr'] % 64 == phase and first - main == expected,
                      'PT_TLS first byte %#x, symbol offset %d, observed TP offset %d' %
                      (tls['p_vaddr'], value['st_value'], first - main))
            c.require((tls['p_filesz'] == 0) == (name == 'thread-local-zero'), 'unexpected TLS initializer size')
    # Negative control: a restore that leaves TPIDR_EL0 unchanged lets a task use another task's block, or a thread
    # pointer of 0, and the application must not finish clean.
    c = run_case('thread-local-unrestored', tls_unrestored_elf, scenario(usb_ready_ms=usb_delay_ms))
    c.require(c.finished is None or c.finished['status'] != '1' or
              struct.unpack('<Q', bytes.fromhex(c.finished['result'])[:8])[0] != 0,
              'the application finished clean without the TPIDR_EL0 restore')

    # 9. The board's first task changes its core affinity before the scheduler starts, and the cores enter
    # with an SP_EL0 that lies in the read-only code block (platform/qemu-os/start.S). The vectors check
    # SP_EL0 at every exception taken from a task, which is where the port saves a context: it must lie in a
    # task stack. The normal-start and latency-main-entry cases above run clean under that check.
    # Negative control: the scheduler as it was when the board run failed, with the PMIC task placed as it was then
    # (a55_board). The first yield is taken before any task has installed its stack, on core 0, with SP_EL0 in the
    # code block.
    c = run_case('prestart-yield-reverted', prestart_elf, scenario(usb_ready_ms=usb_delay_ms))
    c.require(c.status == 6 and lines(c.output, 'SP-EL0-VIOLATION'), 'the old scheduler passed the SP_EL0 check')
    violation = lines(c.output, 'SP-EL0-VIOLATION')[0]
    c.require(violation['core'] == '0' and 0x41000000 <= int(violation['SP_EL0'], 16) < 0x41200000,
              'the violation is not the code-block SP_EL0 on core 0: %s' % violation['line'])
    c.require(c.main is None, 'the application started after the violation')

    stale = bytes([0xa5]) * (8 << 20)
    stale_at = [(0x50000000, stale), (0x50800000, stale), (0x51000000, stale)]
    heap_input = lambda mode: [mode_file(mode)]
    c = run_case('heap-from-ledger', heap_elf, scenario(usb_ready_ms=usb_delay_ms), heap_input(0), '4G', stale_at)
    c.clean()
    c.require(c.finished is not None and c.finished['status'] == '1', 'the heap application did not finish')
    tag, base, peak, error, linked = struct.unpack('<5Q', bytes.fromhex(c.finished['result']))
    # The first extent is page aligned and above the linked heap; the break reached 3 MiB: the first extent's 1 MiB, then
    # 2 MiB more that cross its end. The request for more memory than the machine has failed with ENOMEM.
    c.require(tag == 0x48454150204f4b and base and not base & 0xfff and peak == 3 << 20 and error == 12,
              'heap result tag %#x base %#x peak %#x errno %d' % (tag, base, peak, error))
    heap_base = base
    c = run_case('heap-grows-past-blocked-end', heap_elf, scenario(usb_ready_ms=usb_delay_ms), heap_input(5), '4G', stale_at)
    c.clean()
    c.require(c.finished is not None and c.finished['status'] == '1', 'the heap application did not finish')
    tag, hole, base, blocker, growth = struct.unpack('<5Q', bytes.fromhex(c.finished['result']))
    c.require(tag == 0x48454150204f4b and base == hole + (4 << 20) and blocker == base + (1 << 20)
              and growth >= blocker + (2 << 20),
              'heap result tag %#x hole %#x base %#x blocker %#x growth %#x' % (tag, hole, base, blocker, growth))
    # A worker of the application writes the heap and the main task reads it.
    c = run_case('heap-worker-shares', heap_elf, scenario(usb_ready_ms=usb_delay_ms), heap_input(3), '4G', stale_at)
    c.clean()
    tag, base, size, peak, fold = struct.unpack('<5Q', bytes.fromhex(c.finished['result']))
    expected_fold = 0
    for i in range(4096):
        expected_fold ^= (0x9e3779b97f4a7c15 * (i + 1)) & (2 ** 64 - 1)
    c.require(tag == 0x48454150204f4b and fold == expected_fold and peak == 1, 'worker result %#x fold %#x, expected %#x; writer shares the main task tag: %d' % (tag, fold, expected_fold, peak))
    # A task of a task of the application creates a task that writes the heap: each carries the application's tag with no call.
    c = run_case('heap-grandchild-shares', heap_elf, scenario(usb_ready_ms=usb_delay_ms), heap_input(4), '4G', stale_at)
    c.clean()
    tag, base, size, peak, fold = struct.unpack('<5Q', bytes.fromhex(c.finished['result']))
    c.require(tag == 0x48454150204f4b and fold == expected_fold and peak == 1, 'grandchild result %#x fold %#x, expected %#x; writer shares the main task tag: %d' % (tag, fold, expected_fold, peak))
    # A static constructor that takes memory from sbrk runs before the scheduler, where the ledger cannot serve: its block is
    # the start of the linked heap, zero, and the main task's block follows it in the same heap.
    c = run_case('heap-constructor-allocates', heap_ctor.result(), scenario(usb_ready_ms=usb_delay_ms), heap_input(0), '4G', stale_at)
    c.clean()
    tag, block, dirty, own, peak, linked = struct.unpack('<6Q', bytes.fromhex(c.finished['result']))
    c.require(tag == 0x4354524f48454150 and linked <= block and dirty == 0 and own >= block + 1024 and peak == own + 1024 - linked,
              'constructor result tag %#x block %#x dirty %d main block %#x peak %d linked heap %#x' % (tag, block, dirty, own, peak, linked))
    # Dynamic task creation (checks/qemu-os/tasks-main.c): the init hook's task runs; the main task's 300 tasks, more
    # than the image's boot slot count, all run, so the slot table grew; after they are deleted, 300 more run, and their
    # stacks reuse the deleted ones' addresses (the lowest stack address of each round is the same).
    c = run_case('tasks-created-deleted-recreated', tasks_elf, scenario(usb_ready_ms=usb_delay_ms), heap_input(0), '4G')
    c.clean()
    tag, created, ran, again, ran_again, lowest, lowest_again, init = struct.unpack('<8Q', bytes.fromhex(c.finished['result']))
    c.require(tag == 0x5441534b53204f4b and (created, ran, again, ran_again) == (300,) * 4 and init == 1 and
              lowest and lowest_again == lowest,
              'tasks result tag %#x created %d ran %d, again %d ran %d, lowest stacks %#x %#x, init task ran %d' %
              (tag, created, ran, again, ran_again, lowest, lowest_again, init))
    # A stop needs nothing from the application (apps/os/application.c application_quiesce_step): an OS task's calls
    # suspend an application blocked in OS calls and a task that waits for ever holding a mutex of its own, leave a task
    # that holds an OS mutex running until it releases it,
    # then suspend that task too while it spins (checks/qemu-os/tasks-main.c mode 2).
    c = run_case('stop-suspends-application-without-cooperation', tasks_elf, scenario(usb_ready_ms=usb_delay_ms),
                 heap_input(2), '4G')
    c.clean()
    tag, calls, first, held_ran, states, free, still, _ = struct.unpack('<8Q', bytes.fromhex(c.finished['result']))
    c.require(tag == 0x5441534b53204f4b, 'stop result: %d calls, first count %d, holder ran holding %d, suspended %#x, '
              'mutex free %d, spin stopped %d' % (calls, first, held_ran, states, free, still))
    # The virtual board gives core 0 its turn while cores 2 to 5 spin (BOUNDED_TURNS; checks/qemu-os/tasks-main.c mode 3):
    # a one-tick sleep on core 0 takes the rest of the tick and the rounds of turns in which its alarm fires and it runs.
    # The longest is the same on every run of one image (60 of 60) and moves with the image's layout, which sets the
    # alarm's phase in the rounds: 2.5 to 3.5 ms over seven builds. One busy core's turn without the bound is 33 ms
    # of guest time, so 10 ms separates the two.
    c = run_case('service-core-turn', tasks_elf, scenario(usb_ready_ms=usb_delay_ms), heap_input(3), '4G')
    c.clean()
    tag, sleeps, longest = struct.unpack('<3Q', bytes.fromhex(c.finished['result']))
    c.require(tag == 0x5441534b53204f4b and sleeps == 200 and longest < 10000,
              'of %d one-tick sleeps on core 0 the longest took %d us' % (sleeps, longest))
    # A task whose recursion runs off the bottom of its stack writes the unmapped guard page below it. On the virtual
    # board the exception entry finds SP_EL0 there, outside every task stack (platform/qemu-os/start.S, check_task_sp),
    # and stops the board: the overflow ends the run instead of writing memory below the stack.
    c = run_case('task-stack-overflow-guard', tasks_elf, scenario(usb_ready_ms=usb_delay_ms), heap_input(1), '4G')
    violation = lines(c.output, 'SP-EL0-VIOLATION')
    c.require(c.status == 6 and len(violation) == 1 and c.finished is None, 'the overflow did not stop the board: status %d' % c.status)
    sp = int(violation[0]['SP_EL0'], 16)
    c.require(sp >= 1 << 36 and sp & 0xfff >= 0xf00, 'SP_EL0 %#x is not just below a stack page' % sp)

    # Memory that ss_memory_acquire takes above the 48 MiB window lies in level-1 slot 1.
    c = run_case('memory-in-slot-1', slot1_elf, scenario(usb_ready_ms=usb_delay_ms), heap_input(0), '4G')
    c.clean()
    tag, address, size, fold = struct.unpack('<4Q', bytes.fromhex(c.finished['result']))
    expected_fold = 0xffffffffffffffff
    for i in range(0, (64 << 20) // 8, 512):
        expected_fold ^= (0x9e3779b97f4a7c15 * (i + 1)) & (2 ** 64 - 1)
    c.require(tag == 0x534c4f5431 and 0x48000000 <= address and address + size <= 0x79000000 and not address & 0xfff
              and size == 64 << 20 and fold == expected_fold,
              'slot 1 memory result %#x at %#x, %#x bytes, fold %#x' % (tag, address, size, fold))

    # 1 GiB: level-1 slot 2.
    c = run_case('memory-in-upper', upper_elf, scenario(usb_ready_ms=usb_delay_ms, limit_ms=60000), heap_input(0), '4G')
    c.clean()
    tag, address, size, fold = struct.unpack('<4Q', bytes.fromhex(c.finished['result']))
    expected_fold = 0xffffffffffffffff
    for i in range(0, (1 << 30) // 8, 512):
        expected_fold ^= (0x9e3779b97f4a7c15 * (i + 1)) & (2 ** 64 - 1)
    c.require(tag == 0x534c4f5431 and address >= 0x80000000 and not address & 0x3fffffff and size == 1 << 30 and fold == expected_fold,
              'upper memory result %#x at %#x, %#x bytes, fold %#x' % (tag, address, size, fold))

    # The main stack's virtual span starts above installed DRAM and leaves its first page unmapped.
    # The main task runs at EL1 on SP_EL0: its first store into the guard faults, and the vector, which checks SP_EL0 at
    # every exception taken from a task, reports a stack pointer in the guard page (status 6).
    c = run_case('main-stack-overflow-hits-guard', slot1_elf, scenario(usb_ready_ms=usb_delay_ms), heap_input(2), '4G')
    violation = lines(c.output, 'SP-EL0-VIOLATION')
    c.require(c.status == 6 and len(violation) == 1 and violation[0]['core'] == '2',
              'no stack-pointer report from the main task (status %d)' % c.status)
    guard = int(violation[0]['SP_EL0'], 16)
    guard_base = memory_layout.record()['upper_area'][1]
    c.require(guard_base <= guard < guard_base + 4096, 'SP_EL0 %#x is outside the stack guard page' % guard)
    c = run_case('main-stack-exceeds-one-block', slot1_block_elf, scenario(usb_ready_ms=usb_delay_ms), heap_input(0), '4G')
    c.clean()
    c = run_case('main-stack-exceeds-free-memory', slot1_huge_elf, scenario(usb_ready_ms=usb_delay_ms), heap_input(0), '4G')
    c.require(c.status == 2 and c.failure is not None and c.failure['group'] == 'BOARD' and
              int(c.failure['value'], 16) == 0x200c, 'admission did not report stack backing exhaustion')

    # A task that the application creates in its init hook, which the OS calls before the scheduler where no task creates
    # anything, stores to the main task's ledger stack and to a region, and the main task reads both. The child carries the
    # application's tag.
    c = run_case('init-hook-task-shares-space', slot1_elf, scenario(usb_ready_ms=usb_delay_ms), heap_input(3), '4G')
    c.clean()
    tag, stack_word, region_word, child_tag, service_tag = struct.unpack('<5Q', bytes.fromhex(c.finished['result']))
    c.require(tag == 0x534c4f5433 and stack_word == 0x1111222233334444 and region_word == 0x5555666677778888 and child_tag != 0,
              'init-hook task result %#x stack %#x region %#x tag %#x' % (tag, stack_word, region_word, child_tag))
    # An OS task that the hook starts through os_task_create_static(NULL, ...) carries no application tag.
    c.require(service_tag == 0, 'the OS service task started in the init hook took the application tag %#x' % service_tag)
    # A task that the hook creates by a direct FreeRTOS call is the application's as well, with the same result.
    c = run_case('init-hook-direct-creation', slot1_direct_elf, scenario(usb_ready_ms=usb_delay_ms), heap_input(3), '4G')
    c.clean()
    tag, stack_word, region_word, child_tag, service_tag = struct.unpack('<5Q', bytes.fromhex(c.finished['result']))
    c.require(tag == 0x534c4f5433 and stack_word == 0x1111222233334444 and region_word == 0x5555666677778888 and child_tag != 0
              and service_tag == 0,
              'direct init-hook task result %#x stack %#x region %#x tag %#x service tag %#x'
              % (tag, stack_word, region_word, child_tag, service_tag))

    # Memory while the application runs: zeroed after an earlier owner wrote it, usable from a worker core, 1 GiB at once,
    # and only memory the call returned can be given back.
    c = run_case('memory-acquire-release', memory_elf, scenario(usb_ready_ms=usb_delay_ms, limit_ms=60000), heap_input(0), '4G')
    c.clean()
    tag, first, second, nonzero, worker, gib, refusals, gpu, small = struct.unpack('<6QqQQ', bytes.fromhex(c.finished['result']))
    c.require(tag == 0x4d454d4f5259 and first and second and not (first | second | gib) & 0xfff,
              'memory result %#x, bases %#x %#x %#x' % (tag, first, second, gib))
    # Three small extents (1, 5000 and 8192 bytes) lie within 2 MiB of each other: a page is the unit, and each reads zero,
    # holds what is written and survives the release of its neighbour.
    c.require(small == 0, '%d failures among three small extents' % small)
    c.require(nonzero == 0, '%d words of the second acquire were not zero' % nonzero)
    c.require(worker == 0, 'the worker task\'s acquire and release returned %d' % worker)
    # Second release, static application data, an address inside an extent: not owned (3); no bytes, write-only access: invalid (1).
    c.require(refusals == 0x0101030303, 'refusals %#x' % refusals)
    # GPU memory that no queue leases is given back; uncached memory takes CPU and GPU write and reads back what the CPU
    # wrote; write-back memory refuses CPU and GPU write together (invalid, 1).
    c.require(gpu == 0x0100000000, 'GPU memory word %#x' % gpu)

    # The invalidation task of the scheduler soak (apps/os/tlbi-issuer.c): one wake per period on core 5, at the EL1 the TLBI needs,
    # an invalidation at each wake in the forms 1 to 3 and none in the control (form 0).
    for (form, period), elf in tlbi_elfs.items():
        c = run_case('tlbi-issuer-form-%d-period-%d' % (form, period), elf, scenario(usb_ready_ms=usb_delay_ms), [])
        c.clean()
        tag, wakes, issued, core, largest = struct.unpack('<5Q', bytes.fromhex(c.finished['result']))
        expected = 200 // period
        c.require(tag == 0x54424c49 and core == 5 and expected * 0.6 <= wakes <= expected * 1.2,
                  'form %d: %d wakes on core %d in 200 ms, expected about %d on core 5' % (form, wakes, core, expected))
        # Under -icount shift=0 one instruction is 1 ns and one 24 MHz counter tick is about 42 instructions, so the
        # measured TLBI, DSB and ISB span zero or one tick. A larger cost records an interrupt taken inside the
        # window, not the invalidation; only the control form's zero cost is a property of the image.
        c.require(issued == (wakes if form else 0) and (form or largest == 0),
                  'form %d: %d invalidations for %d wakes, largest %d ticks' % (form, issued, wakes, largest))
    # An OS wake-up between the test and the registration of the wait is kept: a host request offered there, and a USB
    # state change there, end ss_host_recv and ss_usb_wait at the event and not at their two-second timeout.
    for mode, what in ((0, 'host-request'), (1, 'usb-change')):
        c = run_case('wake-between-test-and-wait-' + what, wake_race_elf, scenario(usb_ready_ms=usb_delay_ms),
                     [mode_file(mode)])
        c.clean()
        tag, result, e = struct.unpack('<3Q', bytes.fromhex(c.finished['result']))
        c.require(tag == 0x57414b45 and result == 1 and e < 500000,
                  '%s between the test and the wait ended the call after %d us with result %d' % (what, e, result))

    # The OS gives the main task its usb-ready and live-state notifications while the main task sleeps in the deadline
    # wait and in ss_host_recv: each ends at its own condition (the deadline; the timeout), not at the OS's notification.
    c = run_case('os-notifications-do-not-end-waits', notify_elf, scenario(usb_ready_ms=usb_delay_ms), [mode_file(0)])
    c.clean()
    tag, wait, e1, recv, e2 = struct.unpack('<5q', bytes.fromhex(c.finished['result']))
    c.require(wait == 1 and e1 >= 30000, 'the deadline wait ended with status %d after %d us, expected expiry after 30000 us' % (wait, e1))
    c.require(recv == 0 and e2 >= 30000, 'ss_host_recv returned %d after %d us, expected the timeout (0) after 30000 us' % (recv, e2))
    # Index 0 belongs to the application: its own give during an OS wait, and during a deadline wait, is still there afterwards.
    c = run_case('application-give-survives-os-wait', notify_elf, scenario(usb_ready_ms=usb_delay_ms), [mode_file(1)])
    c.clean()
    tag, recv, e, take = struct.unpack('<4q', bytes.fromhex(c.finished['result']))
    c.require(recv == 0 and e >= 30000 and take == 1,
              'ss_host_recv returned %d after %d us and the application find %d notifications at index 0; expected the timeout and its own give' % (recv, e, take))
    c = run_case('application-give-does-not-end-deadline-wait', notify_elf, scenario(usb_ready_ms=usb_delay_ms), [mode_file(2)])
    c.clean()
    tag, wait, e, take = struct.unpack('<4q', bytes.fromhex(c.finished['result']))
    c.require(wait == 1 and e >= 30000 and take == 1,
              'the deadline wait ended with status %d after %d us, take %d; expected expiry after 30000 us and the give still pending' % (wait, e, take))
    # A device hint ends the deadline wait early; nothing of it may end the application's next wait on index 0.
    c = run_case('deadline-hint-leaves-index-0-alone', notify_elf, scenario(usb_ready_ms=usb_delay_ms), [mode_file(3)])
    c.clean()
    tag, wait, e, take, e3 = struct.unpack('<5q', bytes.fromhex(c.finished['result']))
    c.require(wait == 0 and e < 20000, 'the hint did not end the deadline wait early: status %d after %d us' % (wait, e))
    c.require(take == 0 and e3 >= 38000, 'the next wait on index 0 ended after %d us with %d notifications; expected the 40 ms timeout' % (e3, take))

    # The storage-write application opens the card (mode 4: open and report, no mount, no write) through the SD owner over
    # the board's RAM card. The card holds a partition table whose FAT32 partition begins at the fence's floor
    # (include/a733_storage_fence.h), so the owner builds and binds the card's fence; its mode is the volume's /input/mode.
    storage_host = load('storage_write_host', ROOT / 'apps/storage-write-test/host.py')
    card_sectors, fence_floor = 0x7a00000, 139264          # platform/qemu-os/sd_hw.c CARD_SECTORS; the fence's floor
    card_proof = (0x12345678, 0x9abcdef0, 0x0fedcba9, 0x87654321, card_sectors)

    def card_image():
        disk = bytearray(2048 * 512)
        entry = struct.pack('<B3sB3sII', 0, b'\0' * 3, 0x0c, b'\0' * 3, fence_floor, card_sectors - fence_floor)
        disk[446:446 + 16] = entry
        disk[510:512] = b'\x55\xaa'
        return bytes(disk)
    card = [(CARD_ADDRESS, card_image())]
    mode4 = [('/input/mode', storage_host.mode_input(4))]

    def decode_result(c):
        chunks = sorted((int(l['offset']), l['hex']) for l in lines(c.output, 'APP-RESULT'))
        c.require(chunks and [o for o, _ in chunks] == list(range(0, 512, 96)), 'the 512-byte result was not printed whole')
        return storage_host.decode(bytes.fromhex(''.join(h for _, h in chunks)))

    def opened(c, what):
        c.clean()
        d = decode_result(c)
        c.require(d['status'] == 0 and d['au_sectors'] == 8192,
                  '%s: status %d, diagnostic %s' % (what, d['status'], [d['diag%d' % i] for i in range(4)]))
        return lines(c.output, 'TASK-SPACE')
    def run_card(name, elf, scenario_bytes, memory=MEMORY):
        return run_case(name, elf, scenario_bytes, mode4, memory, card, bench_sd_write=card_proof)

    c = run_case('storage-write-card-without-proof', storage_write_elf, scenario(usb_ready_ms=usb_delay_ms),
                 [('/input/mode', storage_host.mode_input(0))], MEMORY, card)
    c.clean()
    d = decode_result(c)
    c.require(d['status'] == 1 and d['detail'] == 1 and not d['written_bytes'],
              'the unapproved card must open read-only and refuse the write: %s' % d)
    opened(run_card('storage-write-card-open', storage_write_elf, scenario(usb_ready_ms=usb_delay_ms)),
           'the card did not open')
    # The SD owner is created by the OS start list and opens the card for the application's first storage call, made from a
    # tagged task: the owner is an OS task and must carry no application tag, so that it takes the service cores and a stop
    # does not suspend it as an application task (include/os_space.h). The main task, by contrast, is tagged.
    c = run_card('storage-write-owner-untagged', storage_write_space_elf, scenario(usb_ready_ms=usb_delay_ms), '4G')
    space = opened(c, 'the card did not open with a tagged main task')
    c.require(len(space) == 1 and space[0].get('main') == '1' and space[0].get('sdowner') == '0',
              'the application main task must be tagged and the SD owner untagged: %s' % (space,))
    c.require(space[0].get('sdowner_cores') == '1' and space[0].get('thermal_cores') == '1',
              'the SD owner or the thermal service runs outside the service core: %s' % (space,))
    # With the service mask spread over cores 0 to 4 (docs/designs/service-placement.md, stage 2), which leaves core 5 to the
    # application, both services take that mask, and the card opens.
    c = run_card('storage-write-services-spread', storage_write_spread_elf, scenario(usb_ready_ms=usb_delay_ms), '4G')
    space = opened(c, 'the card did not open with the services spread')
    c.require(len(space) == 1 and space[0].get('sdowner_cores') == '31' and space[0].get('thermal_cores') == '31',
              'the SD owner or the thermal service does not take the spread service mask: %s' % (space,))
    # The board's placement leaves the SD owner on core 0, so a second run moves it and the thermal service to cores 1 to 4 at
    # the board's start: both then work away from core 0, where the OS image routes their interrupts.
    c = run_card('storage-write-services-off-core-0', storage_write_spread_elf, scenario(usb_ready_ms=usb_delay_ms, fault=14), '4G')
    space = opened(c, 'the card did not open with the services off core 0')
    served = int(space[0].get('sdowner_served', '0')) if len(space) == 1 else 0
    c.require(space[0].get('thermal_cores') == '30' and served and not served & 1,
              'the SD owner or the thermal service did not run off core 0: %s' % (space,))
    # A hint on the application's default notification index during the owner's open (a USB-change event, as application.c sends
    # them) must not end the wait: the card opens. The host check's mutant of the wait (checks/event-sd.py) is the control.
    opened(run_card('storage-write-open-stray-notification', storage_write_elf, scenario(usb_ready_ms=usb_delay_ms, fault=10)),
           'a stray notification ended the owner wait')
    # A failed controller transaction during the fence's binding gives the platform register lock back
    # (a733_platform_lock_retain): the fault stays the SD controller's own. The thermal service keeps reading its sensors and
    # the supervisor keeps reloading the watchdog through the 9 s the binding stalls, and the card then opens.
    opened(run_card('storage-write-lock-retained', storage_write_elf, scenario(usb_ready_ms=usb_delay_ms, fault=11, limit_ms=14000)),
           'a released register lock stopped the board')
    # A failed clock provider ends the thermal owner's liveness: the record names the term (bit 2) and not a reading. The
    # provider is a clock parent, so its users see their device unavailable and the OS runs on.
    c = run_card('storage-write-clocks-failed', storage_write_elf, scenario(usb_ready_ms=usb_delay_ms, fault=12, limit_ms=8000))
    c.ran_on_after('THERMAL')
    word = int(c.failure['value'], 16)
    c.require(word >> 29 == 1 and word >> 2 & 1, 'the record %#x does not name the failed clock provider' % word)
    # A failed open leaves its stage as the first failure record, so a later thermal or watchdog stop cannot hide it.
    c = run_card('storage-write-open-fails', storage_write_elf, scenario(usb_ready_ms=usb_delay_ms, fault=13))
    c.require(c.failure is not None and c.failure['group'] == 'APPLICATION', 'a failed SD open left no application failure record')
    word = int(c.failure['value'], 16)
    # A failed identification (stage 7) has its own layout (apps/os/sd_owner.c diag_word): bit 31, the platform stage in 11:8 and the
    # result in 14:12 (detail 0x0903: stage 9, result 3), no ENTER_1V8 observation and no PF bank fields (the RAM card has none).
    c.require(word == 1 << 31 | 9 << 8 | 3 << 12, 'the record %#x does not carry stage 7 with platform stage 9 and result 3' % word)

    # Declared real-time cores: placement masks, spread service-mask exclusion, EL0 registry reading and refusal of core 0.
    # The last word is the application tasks' priorities (checks/qemu-os/rt-cores-main.c priorities): a child created at
    # 7 keeps 7, also across an affinity change, and the main task runs at the default 1. Nothing lowers an application
    # task (docs/designs/scheduler-realtime.md, "Priorities").
    TASK_PRIORITIES = 7 | 7 << 8 | 1 << 16
    def decode_rt_result(c):
        chunks = sorted((int(l['offset']), l['hex']) for l in lines(c.output, 'APP-RESULT'))
        c.require(chunks, 'rt-cores result was not printed')
        raw = bytes.fromhex(''.join(h for _, h in chunks))
        c.require(len(raw) == 19 * 8, 'unexpected rt-cores result length %d' % len(raw))
        return struct.unpack('<19Q', raw)

    c = run_case('rt-cores-declared', rt_declared_elf, scenario(usb_ready_ms=usb_delay_ms), [], '4G')
    c.clean()
    words = decode_rt_result(c)
    c.require(words == (0x5254434f52455331, 0xc2, 0x3c, 0x3c, 0x3c, 1, 0xc2, 0xc3, 0x3c, 4, 12, 0x1e,
                        4900, 7200, 3800, 6400, 19400, 20600,
                        TASK_PRIORITIES),
              'rt-cores-declared reported unexpected state: %s' % (words,))
    space = lines(c.output, 'TASK-SPACE')
    c.require(len(space) == 1 and space[0].get('thermal_cores') == '1',
              'rt-cores-declared thermal_cores unexpected: %s' % (space,))

    c = run_case('rt-cores-declared-spread', rt_spread_elf, scenario(usb_ready_ms=usb_delay_ms), [], '4G')
    c.clean()
    words = decode_rt_result(c)
    c.require(words == (0x5254434f52455331, 0xc2, 0x20, 0x20, 0x20, 1, 0xc2, 0xdf, 0x20, 4, 12, 0x1e,
                        4900, 7200, 3800, 6400, 19400, 20600,
                        TASK_PRIORITIES),
              'rt-cores-declared-spread reported unexpected state: %s' % (words,))
    space = lines(c.output, 'TASK-SPACE')
    c.require(len(space) == 1 and space[0].get('thermal_cores') == '29',
              'rt-cores-declared-spread did not exclude declared RT core 1 from service mask (0x1f & ~0x02 = 29): %s' % (space,))

    c = run_case('rt-cores-undeclared', rt_undeclared_elf, scenario(usb_ready_ms=usb_delay_ms), [], '4G')
    c.clean()
    words = decode_rt_result(c)
    c.require(words == (0x5254434f52455331, 0x00, 0xfe, 0x3e, 0x3e, 0, 0, 0, 0xfe, 0, 16, 0,
                        0, 0, 0, 0, 30000, 244800,
                        TASK_PRIORITIES),
              'rt-cores-undeclared reported unexpected state: %s' % (words,))

    c = run_case('rt-cores-invalid', rt_invalid_elf, scenario(usb_ready_ms=usb_delay_ms), [], '4G')
    c.require(c.main is None and c.finished is None and c.status != 0,
              'invalid ss_rt_cores containing core 0 was not refused before application entry: status %d' % c.status)

    elapsed = time.monotonic() - started
    summary = {'passed': True, 'physical_access': False, 'seconds': round(elapsed, 2), 'build_seconds': round(built, 2),
               'qemu_sha256': hashlib.sha256(QEMU.read_bytes()).hexdigest(),
               'images': {p.parent.name: hashlib.sha256(p.read_bytes()).hexdigest()
                          for p in (os_elf, el0_elf, tls_elf, prestart_elf)},
               'cases': [{'name': r.name, 'status': r.status, 'wall_seconds': round(r.seconds, 3),
                          'failure': r.failure and r.failure['line'], 'main': r.main and r.main['line'],
                          'deadline_owners': r.owners and r.owners['line'],
                          'finished': r.finished and r.finished['line'][:80]} for r in results]}
    (out / 'result.json').write_text(json.dumps(summary, indent=2) + '\n')
    print('PASS qemu-os-boot: %d cases in %.1f s (build %.1f s)' % (len(results), elapsed, built))
    for r in results:
        print('  %-32s status %d  %.2f s' % (r.name, r.status, r.seconds))


if __name__ == '__main__':
    main()
