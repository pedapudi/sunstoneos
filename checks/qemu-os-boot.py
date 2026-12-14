#!/usr/bin/env python3
"""Boot the SunstoneOS image on a virtual eight-core board in QEMU, through startup to the first application task.

The image is the OS as it is built for the A733 (apps/os, apps/board, the
thermal, power-domain, clock-lease and rail-lease drivers, the precise-wait
runtime, the system registry, SMP newlib and a real application) on the FreeRTOS SMP port, with a virtual board
under platform/qemu-os in place of the A733 hardware. The board description
supplies the sealed session and launch contract that the stage-2 loader seals,
a model of the thermal sensors with scripted temperatures and timing, the PMIC
and power-domain providers, the clock and CPU-operating-point providers, a
fixed-state USB device transport and absent NPU and GPU services. No OS
source is edited; the board's hooks sit in platform/qemu-os. No board is used.

The OS sources are the OS image's own: image_sources() configures the image
and reads its link, and EXCLUDED names, with reasons, the sources the virtual
board replaces or cannot run. An exclusion that matches nothing fails the
check, and so does a board source that the image links already.

Cases: normal start to the first application and its normal finish; the zero
sealed deadline that refused every application wait with failure 0x757
(negative control: the check must fail with the earlier apps/os/services.c);
sensors not yet read at application start; an OS service that fails to start.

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

DEFINES = ['-DSUNSTONE_A733_OS=1', '-DSUNSTONE_A733_SMP_DIAGNOSTIC=1', '-DSUNSTONE_BOARD_APPLICATION=1',
           '-DSUNSTONE_BOARD_SUPERVISED=1', '-DSUNSTONE_BOARD_USB2_DUAL=1', '-DSUNSTONE_TASK_DEADLINES=1',
           '-DSUNSTONE_A733_IRQ_TABLE=1', '-DSUNSTONE_CRUMBS=1', '-DSUNSTONE_DEADLINE_IMAGE_SLOTS=1',
           '-DSUNSTONE_IMAGE_TASK_COUNTS=1',
           # The patched tasks.c gives each core's current-task entry a cache line (include/sunstone_current_tcb.h).
           '-DportCURRENT_TCB_SHIFT=6', '-DSUNSTONE_SYSINFO=1', '-DSUNSTONE_SYSINFO_LOG=1',
           '-DSUNSTONE_SYSINFO_ACCOUNT=1', '-DSUNSTONE_SYSINFO_NO_RT_TASK_TIME=1', '-DSUNSTONE_SYSINFO_NET=1',
           '-DSUNSTONE_NEWLIB=1', '-DSUNSTONE_SMP_NEWLIB=1', '-D__DYNAMIC_REENT__=1']
CFLAGS = ['--target=aarch64-none-elf', '-march=armv8-a', '-mstrict-align', '-mgeneral-regs-only', '-ffreestanding',
          '-fno-builtin', '-fno-stack-protector', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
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
    (r'^drivers/net/|^drivers/bluetooth/|^apps/os/bluetooth(-classic|-classic-audio|-classic-hfp)?\.c$|^apps/board/radio\.c$|^apps/os/radio_profile(_supervised)?\.c$|^apps/os/radio_scan\.c$|^network/(?!allocator\.c$|ssh/)|'
     r'^apps/os/identity\.c$',
     'the AIC8800 radio, its SDIO transport, its Bluetooth controller with the controller service and its Classic '
     'profiles, the scan producer and the network task (all of which run in the radio owner), and the chip-ID '
     'read: the virtual board has no radio '
     '(platform/qemu-os/absent.c); apps/os/radio.c is linked and stays ungranted. The shell (network/ssh) is linked: '
     'the console and the OS command table use it'),
    (r'^drivers/crypto/|^apps/os/ce\.c$', 'the Crypto Engine and its owner, which the virtual board does not model; '
     'absent.c starts no CE owner'),
    (r'^drivers/usb/(?!a733_usb_platform\.c$)|^apps/os/usb0\.c$|^apps/os/client\.c$|^apps/os/usb-memory\.c$|^platform/a733/typec_native\.c$',
     'the USB controllers, Type-C and the USB2 owner with its NC memory: board.c gives a fixed-state USB device transport instead; the '
     'platform adapter a733_usb_platform.c is linked'),
    (r'^drivers/storage/(sunxi_mmc|sunxi_sdio|sdio_card|a733_mmc_platform|a733_mmc_platform_native)\.c$|^apps/os/large_sd\.c$',
     'the SD/MMC and SDIO hosts and the SD0 binding: every image links platform/qemu-os/sd_hw.c, a RAM card, under the '
     'SD0 owner'),
    (r'^drivers/i2c/a733_twi(_native)?\.c$', 'the TWI controller adapter: mmio.c models S_TWI0 and the PMIC behind it'),
    (r'^apps/os/gpu(-share)?\.c$|^drivers/gpu/(gpu_queue|pvr_\w+|a733_gpu_(performance|platform|platform_native|power))\.c$|'
     r'^platform/a733/gpu_\w+\.c$',
     'the PowerVR GPU, its firmware, memory and queue owner, which the virtual board does not model: absent.c answers '
     'that the GPU queue is idle and owns no performance block, as for a session without the GPU grant. The GPU call '
     'stub runtime/gpu_call.S stays: the patched port links it'),
    (r'^drivers/gpu/gicv3_spi\.c$', 'the GICv3 SPI helper: board.c supplies gicv3_spi_mask, _rearm and _masked'),
    (r'^drivers/dram/', 'the DRAM decode probe, which needs the A733 DRAM controller'),
    (r'^apps/os/cpu-return(-entry|-spi)?\.c$', 'the CPU-return lifetime: absent.c answers that no CPU return is '
     'requested'),
    (r'^apps/os/lifetime\.c$', 'replaced by platform/qemu-os/lifetime.c'),
    (r'^apps/os/(irq|supervisor-wait|npu-observe)\.c$|^apps/board/audio\.c$',
     'A733-only paths that platform/qemu-os/platform.c, board.c or absent.c supply'),
    (r'^platform/a733-smp-cached/(memory\.c|start\.S)$|^platform/a733/(cpu_coherence|cpu_entry|cpu_entry_native|'
     r'cpu_start|fault|memory_reservations|memory_uncached)\.(c|S)$|^runtime/memory_unaligned\.c$',
     'the A733 platform layer: platform/qemu-os/start.S and platform.c replace it'),
    (r'^kernel/scheduler/', 'the owner scheduler: every image links its sources'),
    (r'^runtime/(cxx_terminate|new_delete)\.cc$', 'the virtual board links C applications and uses the OS SMP C library'),
]
# Sources the virtual board links that the image does not: apps/board/main.c, which the image links patched as
# os-image/main.c, and the virtual SD hardware. The GPU call stub is the image's own (every image links the GPU queue).
ADDED = ['apps/board/main.c', 'platform/qemu-os/sd_hw.c']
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
BOARD_SOURCES = ['platform/qemu-os/start.S', 'platform/qemu-os/platform.c', 'platform/qemu-os/board.c', 'platform/qemu-os/lifetime.c',
                 'platform/qemu-os/mmio.c', 'platform/qemu-os/absent.c']


# The session options of each linked image's application (Image.application), which session_for reads.
SESSIONS = {}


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
        # Every image admits both lifetimes; the scenario's lifetime picks one at launch. The resident supervisor
        # renews WDT0 while every service reports.
        self.extra_sources = list(extra_sources)
        self.latency = latency
        self.services_source = Path(services_source) if services_source else ROOT / 'apps/os/services.c'
        self.board_source = Path(board_source) if board_source else ROOT / 'apps/board/main.c'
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
        self.patch(k / 'portASM-gpu.S', k / 'portASM-base.S', 'freertos-gpu-call.patch')
        self.patch(k / 'portmacro-base.h', port / 'portmacro.h', 'freertos-smp-macro.patch')
        if self.latency:
            # The latency diagnostic's instrumented port (cmake/latency-instrumentation.cmake).
            self.patch(k / 'port.c', k / 'port-priv.c', 'freertos-latency-c.patch')
            self.patch(k / 'portASM.S', k / 'portASM-gpu.S', 'freertos-latency-asm.patch')
            self.patch(k / 'portmacro.h', k / 'portmacro-base.h', 'freertos-latency-macro.patch')
        else:
            for name, source in (('port.c', 'port-priv.c'), ('portASM.S', 'portASM-gpu.S'), ('portmacro.h', 'portmacro-base.h')):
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
            *first, generated, ROOT / 'platform/qemu-os', ROOT / 'apps/os', ROOT / 'apps/board',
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
            unit_flags = flags if source.suffix != '.S' else [f for f in flags if f not in ('-mgeneral-regs-only',)]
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

    def application(self, name, sources, devices=(), run_us=2_000_000, return_reserve_us=5_000_000, result_bytes=64,
                    outputs=(), large=None):
        """The wrapper that reports one application's first instruction, its units, and the options of the session that
        runs it: the devices it is granted, its run and return-reserve times, the result size, its outputs' sizes and the
        large regions the session lists (tools/sunstone_abi.py large_records). The image's tables
        (apps/os/image-tables.c) are compiled with the application's name and entry, as cmake/sunstone-image.cmake does."""
        cname = name.replace('-', '_')
        generated = self.work / 'app' / name
        generated.mkdir(parents=True, exist_ok=True)
        (generated / 'wrap.c').write_text(
            '#include "sunstone_app.h"\n#include "qemu_os.h"\n'
            'extern void __real_%s_main(const struct ss_grant *);\n'
            'void __wrap_%s_main(const struct ss_grant *grant)\n'
            '{ qemu_os_app_entry("%s", grant); __real_%s_main(grant); }\n' % (cname, cname, name, cname))
        units = [(generated / 'wrap.c', ())] + [(ROOT / s, ()) for s in sources]
        session = {'devices': sum(host.abi.DEVICES[d] for d in devices), 'run_us': run_us,
                   'return_reserve_us': return_reserve_us, 'result_bytes': result_bytes, 'outputs': list(outputs),
                   'large': large}
        tables = ('-DSUNSTONE_APPLICATION_NAME="%s"' % name, '-DSUNSTONE_APPLICATION_ENTRY=%s' % cname)
        return generated, units, '--wrap=%s_main' % cname, session, tables

    def build(self, application, services_source=None, define=(), cache=None, wraps=(), linker=None):
        """Link the image; returns the ELF path."""
        generated, app_units, wrap, session, tables = application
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
        replaced = {ROOT / 'apps/os/services.c': self.services_source, ROOT / 'apps/board/main.c': self.board_source,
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
        # Every image counts its deadline registrations (platform/qemu-os/board.c, DEADLINE-OWNERS).
        done = run([LLD, '--error-limit=0', '-nostdlib', '-static', '--gc-sections', wrap, '--wrap=sunstone_deadline_register',
                    '--wrap=vApplicationGetPassiveIdleTaskMemory',
                    *['--wrap=' + w for w in wraps],
                    # The upper-memory images' loader reads board.c's RAM disk, not the SD owner's card.
                    *(['--wrap=os_large_device'] if '-DQEMU_OS_UPPER=1' in self.defines and
                      '-DQEMU_OS_SD_OWNER=1' not in self.defines else []),
                    *(['--wrap=vApplicationIRQHandler'] if self.latency else []),
                    '-T', linker or ROOT / 'platform/qemu-os/link.ld', '-Map', self.work / 'os.map',
                    '--wrap=_impure_ptr', '--defsym=__runtime_heap_size=' + heap,
                    '-o', elf, *objects, '--whole-archive', archive, '--no-whole-archive',
                    *self.extra_libraries, self.libc, libgcc], self.log)
        assert done.returncode == 0, 'link failed:\n' + done.stderr
        SESSIONS[elf] = session
        return elf


# ---------------------------------------------------------------------------
# What the stage-2 loader seals: the session, the launch contract and the scenario

host = load('os_host_records', ROOT / 'apps/os/host.py')
hw_facts = load('hw_facts', ROOT / 'tools/hw_facts.py')
SESSION_ADDRESS, CONTRACT_ADDRESS, SCENARIO_ADDRESS = 0x41f00000, 0x41e01000, 0x41e00000
BOARD_SESSION_MAGIC, OS_SERVICE_MAGIC = 0x4153373342535332, 0x415337334f534131
PL_PULL, PL_DRIVE = 1, 2  # platform/qemu-os/qemu_os.h
INFINITY = 2 ** 64 - 1
# apps/os/os.h struct os_session and include/a733_board_application.h struct a733_board_session.
BOARD = struct.Struct('<6Q32s32s4Q4IQQQ4Q32s32s32sQ32s2Q32s2I2Q2I2Q2I4Q3I3I5I3I4II6B12B6B4x')
assert BOARD.size == 592


def elf_bytes(elf, symbol, size):
    """The initialized bytes of one object in a linked ELF."""
    info = host.ELFFile(open(elf, 'rb'))
    found = [s for s in info.get_section_by_name('.symtab').iter_symbols() if s.name == symbol]
    assert len(found) == 1, symbol
    section = info.get_section(found[0]['st_shndx'])
    offset = found[0]['st_value'] - section['sh_addr']
    return section.data()[offset:offset + size]


def board_prefix(identity, lifetime, epoch=0x1101, generation=0x2202, lease=0x3303):
    """A supervised board session for workload 2 that lasts lifetime seconds: no USB host, no radio.

    The values are the loader's claims; the OS validates their form
    (apps/board/admission.c) and the board's registers are seeded to agree
    with the ones that name inherited state (the PMIC bus pins)."""
    digest = lambda n: hashlib.sha256(n.encode()).digest()
    values = [BOARD_SESSION_MAGIC, 2, 592, epoch, generation, lease, identity, digest('qualification'),
              0, 0, 0, 0, 0, 0, 0, lifetime,       # reload and recovery times, RTC fields, session lifetime
              0, 0, 0,                             # deadline_us, session_start_ticks, reload_after_ticks
              1, 2, 3, 4, digest('wiring'), digest('memory'), digest('qualification'),
              0, bytes(32), 0, 0, bytes(32),       # SID authority and evidence, radio profile
              2, 0,                                # workload, USB topology
              0, 0, 0, 0, 0, 0, 0, 0,              # latches
              0x70c1c, 0x75b0, 0, 0,               # PMIC and USB0 owners, no Type-C or USB2 owner
              0, 0x80000000, 0x80000000, 24000000, 24000000, 24000000, 3300000, 3300000, 1800000, 1200000, 0,
              1, 0, 0,                             # USB0 cold reference, USB2 revision, PCK client
              0, 0, 0, 0, 0]
    pins = [2, PL_PULL, PL_DRIVE] * 2
    raw = BOARD.pack(*values, *pins, *([0] * 12), *([0] * 6))
    assert struct.unpack_from('<I', raw, 400)[0] == 2
    return raw


def thermal_service(total, cpu_critical=0, apb1=(0, 24000000)):
    """The thermal owner's record (struct os_session after the board prefix). apb1 is the record's APB1 word and rate."""
    h = lambda n: hashlib.sha256(n.encode()).digest()
    record = struct.pack('<5Q', OS_SERVICE_MAGIC, 1, total, 0x7e40a1, 0x7e40a2)
    record += h('thermal-initial') + h('thermal-electrical') + h('thermal-clocks') + h('thermal-supervision')
    record += struct.pack('<2I4B', *apb1, 0, 31, 31, 0)
    for hot, hysteresis, critical in ((1500, 1600, 1400),) * 5:
        record += struct.pack('<3H', hot, hysteresis, critical)
    record += bytes(2) + struct.pack('<I', cpu_critical)       # cpu_critical_millicelsius; zero keeps the 110 C default
    assert len(record) == host.SERVICE_BYTES[host.THERMAL], len(record)
    return record


def session_for(elf, input_bytes, cpu_critical=0, lifetime=None, apb1=(0, 24000000), output_base=None, run_us=None):
    """The complete sealed session of the image's application, its launch contract and the run description. The
    application's session options (Image.application) give its devices, run and return-reserve times, result size, outputs
    and large regions; the inputs come from the case, and the host places them (tools/sunstone_abi.py place). The session
    lasts lifetime seconds, by default the lifetime tools/session.py derives from the run description. run_us, when given,
    replaces the application's run bound."""
    options = SESSIONS[Path(elf)]
    given = input_bytes if isinstance(input_bytes, list) else [input_bytes] if input_bytes is not None else []
    run = host.run_description(given, options['outputs'], options['run_us'] if run_us is None else run_us,
                               options['return_reserve_us'],
                               options['result_bytes'], taken=host.memory_layout.app_extents(elf))
    if output_base is not None:
        # The virtual board keeps the first 128 MiB of slot 1 for its RAM disk
        # and other fixtures. Place these pinned blocks after that interval.
        run['outputs'] = [(output_base+i*host.abi.BLOCK, count) for i, (_, count) in enumerate(run['outputs'])]
    lifetime = lifetime or host.session_lifetime.derive(options['run_us'], run['return_reserve_us'])
    identity = elf_bytes(elf, 'a733_smp_build_id', 32)
    services = {host.THERMAL: thermal_service(host.PREFIX_BYTES + host.SERVICE_BYTES[host.THERMAL], cpu_critical, apb1)}
    if options['large']:
        services[host.LARGE] = host.abi.large_records(options['large'])
    raw = host.session_bytes(board_prefix(identity, lifetime), services, run, options['devices'], host.BIND_SID)
    epoch, generation, lease = struct.unpack_from('<3Q', raw, 24)
    # The supervised launch contract (apps/board/prepare.py request_bytes): the loader
    # stamps the times and the magic when it launches.
    h = hashlib.sha256(raw).digest()
    contract = struct.pack('<6Q', 0, 2, 224, epoch, generation, generation ^ (2 ** 64 - 1)) + identity
    contract += struct.pack('<14Q', 0, 0, 0, 0, lease, 0, 0, 0, 0, 0, 0, 0, SESSION_ADDRESS, len(raw)) + h
    return raw, contract + bytes(4096 - len(contract)), run


SCENARIO = struct.Struct('<3Q2I5Q5i5iQQQQQQ3Q')


def scenario(fault=0, first_ms=(2, 2, 2, 2, 2), temperature_c=(52, 60, 48, 55, 50), slope_mc=(0,) * 5,
             period_us=25000, usb_ready_ms=30, linger_us=0, limit_ms=8000, trace=0, hold_ms=0, lifetime=1):
    """The board's behavior in one run; see platform/qemu-os/qemu_os.h."""
    first = [INFINITY if t is None else t * 1000 for t in first_ms]
    raw = SCENARIO.pack(0x514f535343454e31, 1, SCENARIO.size, fault, period_us, *first,
                        *[int(t * 1000) for t in temperature_c], *slope_mc,
                        usb_ready_ms * 1000, linger_us, limit_ms * 1000, trace, hold_ms * 1000, lifetime, *([0] * 3))
    return raw


# ---------------------------------------------------------------------------
# Running the image

def adler32(data):
    a, b = 1, 0
    for byte in data:
        a = (a + byte) % 65521
        b = (b + a) % 65521
    return b << 16 | a


# Large regions: the file the loader reads is the first 4 MiB of the region test stream, on a RAM disk.
region_stream = load('region_test_file', ROOT / 'tools/region_test_file.py')
fat_writer = load('fat32_ro_check', ROOT / 'checks/fat32-ro.py')
LARGE_FILE = b''.join(region_stream.stream(4 << 20))[:4 << 20]
LARGE_DIGEST = hashlib.sha256(LARGE_FILE).hexdigest()
LARGE_FOLD = 0
for _word in struct.iter_unpack('<Q', LARGE_FILE):
    LARGE_FOLD ^= _word[0]
RAMDISK_ADDRESS = 0x48000000


def large_region(file, digest=None):
    """The large regions of the large-region test application's session: one 1 GiB region loaded from a 4 MiB file, with its
    digest or without. The application also opens capture, which holds a buffer from the memory service for its tasks
    (checks/qemu-os/large-main.c)."""
    return [{'name': 'weights', 'bytes': 1 << 30, 'source_bytes': len(file), 'access': ['read'],
             'file': '/sunstone-test/sunstone-region-test.bin', **({'sha256': digest} if digest else {})}]


def ramdisk(work, tag, tree):
    """A 40 MiB FAT32 volume with the tree, written by the independent writer of checks/fat32-ro.py."""
    part = Path(work) / (tag + '.disk')
    with part.open('xb') as stream:
        stream.seek(81920 * 512 - 1)
        stream.write(b'\0')
    done = run(['/usr/sbin/mkfs.fat', '-F', '32', '-s', '1', '-n', 'SUNSTONE', '-i', '5a733004', part])
    assert done.returncode == 0, done.stderr
    image = bytearray(part.read_bytes())
    volume = fat_writer.Fat32(image, 0)
    volume.populate(tree, {})
    return bytes(image)


# Every image's application lies in the application image area from 0x80000000 (platform/qemu-os/link.ld), in the upper
# memory of the 4 GiB virtual board that the platform maps (platform/qemu-os/platform.c).
MEMORY = '4G'


def boot(elf, raw_session, contract, scenario_bytes, inputs, log, timeout=60, memory=MEMORY):
    """One QEMU run. Returns the console text, the exit status and the wall seconds."""
    work = Path(elf).parent
    files = {'session.bin': raw_session, 'contract.bin': contract, 'scenario.bin': scenario_bytes}
    loaders = []
    for (name, data), address in zip(files.items(), (SESSION_ADDRESS, CONTRACT_ADDRESS, SCENARIO_ADDRESS)):
        path = work / (Path(log).stem + '-' + name)
        path.write_bytes(data)
        loaders += ['-device', 'loader,file=%s,addr=%#x,force-raw=on' % (path, address)]
    for address, data in inputs:
        path = work / (Path(log).stem + '-input-%#x.bin' % address)
        path.write_bytes(data)
        loaders += ['-device', 'loader,file=%s,addr=%#x,force-raw=on' % (path, address)]
    # Guest time counts instructions, not the wall time of a loaded host: a service window or a
    # sensor deadline of the board then cannot expire because a vCPU thread was descheduled.
    command = [QEMU, '-machine', 'virt,gic-version=3,secure=off,virtualization=off',
               '-accel', 'tcg,thread=single', '-icount', 'shift=0,sleep=off',
               '-cpu', 'cortex-a76', '-smp', '8', '-m', memory, '-nographic', '-monitor', 'none',
               '-semihosting-config', 'enable=on,target=native', '-kernel', elf, *loaders]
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


def reverted_services(work):
    """apps/os/services.c as it was before the application's waits were bounded by the
    absolute runtime deadline: the wait certificate compares with the sealed session's
    deadline field, which is zero (include/a733_board_application.h, supervised session)."""
    source = (ROOT / 'apps/os/services.c').read_text()
    fixed = 'deadline>board_runtime_deadline_us()||'
    assert source.count(fixed) == 1, 'apps/os/services.c no longer holds the runtime deadline comparison'
    path = Path(work) / 'services-reverted.c'
    path.write_text(source.replace(fixed, 'deadline>session->board.deadline_us||'))
    return path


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
    """An apps/board/main.c whose PMIC task is created on the A55 cluster, where every OS service created without an
    affinity ran before the service core became the default (include/os_space.h). Its vTaskCoreAffinitySet to core 0
    before the start is then a change, which the unguarded scheduler above turns into a yield."""
    source = (ROOT / 'apps/board/main.c').read_text()
    create = '        board.handles[i]=xTaskCreateStatic(functions[i].entry,names[i],stack_words,NULL,!i?3:i==2||i==3?5:4,board.stacks[i],&board.tasks[i]);\n'
    assert source.count(create) == 1, 'apps/board/main.c no longer creates its tasks without an affinity'
    source = source.replace(create, create.replace('xTaskCreateStatic(', 'xTaskCreateStaticAffinitySet(').replace(
        '&board.tasks[i]);', '&board.tasks[i],A733_SMP_A55_MASK);'))
    assert source.count('        if(!i)vTaskCoreAffinitySet(board.handles[i],1);\n') == 1, 'the PMIC task no longer moves to core 0 before the start'
    directory = Path(work)
    directory.mkdir(parents=True, exist_ok=True)
    (directory / 'main.c').write_text(source)
    return directory / 'main.c'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--services-source', type=Path,
                        help='build the images from this apps/os/services.c; the earlier file must fail the normal start')
    args = parser.parse_args()
    out = args.output
    out.mkdir(parents=True, exist_ok=False)
    assert QEMU.exists(), 'the cached QEMU is missing: ' + str(QEMU)
    started = time.monotonic()
    check_mmio_header()
    data = bytes((i * 7 + 3) & 255 for i in range(65536))
    expected = struct.pack('<IIQ', adler32(data), 0, len(data))
    results = []

    def build_hello(name, services=None, usb=True):
        image = Image(out / name, services_source=services)
        # The USB scenarios are granted the modeled device they exercise.
        application = image.application('hello-compute', ['apps/hello-compute/main.c'],
                                        devices=['usb-device'] if usb else [])
        return image.build(application)

    def build_latency():
        image = Image(out / 'build-latency', extra_defines=['-DSUNSTONE_LATENCY=1'],
                      extra_sources=['runtime/latency.c',
                                     'runtime/latency_irq.c'], latency=True)
        application = image.application('latency', ['apps/latency/native.c', 'apps/latency/workload.c'],
                                        run_us=12_000_000, result_bytes=65536)
        return image.build(application)

    def build_latency_direct():
        """The latency application with its workload's task creations turned into direct FreeRTOS calls: a mutation of the
        real init hook, which creates its tasks through the kit's ss_task_create_static_affinity_set (apps/latency/workload.c)."""
        mutated = out / 'latency-direct-workload.c'
        text = (ROOT / 'apps/latency/workload.c').read_text()
        # Two creations for the wake and load tasks, two for the band probe and background tasks (SUNSTONE_LATENCY_BAND_SWITCH).
        assert text.count('ss_task_create_static_affinity_set(') == 4, 'the latency workload no longer creates its tasks through the kit'
        mutated.write_text(text.replace('ss_task_create_static_affinity_set(', 'xTaskCreateStaticAffinitySet('))
        image = Image(out / 'build-latency-direct', extra_defines=['-DSUNSTONE_LATENCY=1', '-I' + str(ROOT / 'apps/latency')],
                      extra_sources=['runtime/latency.c', 'runtime/latency_irq.c'], latency=True)
        application = image.application('latency', ['apps/latency/native.c', mutated], run_us=12_000_000, result_bytes=65536)
        return image.build(application)

    def build_prestart_yield(scheduler, board):
        """The hello-compute image on an older kernel/scheduler directory and a board whose first task changes its core
        affinity before the scheduler starts."""
        image = Image(out / 'build-prestart-yield', scheduler_dir=scheduler, board_source=board)
        application = image.application('hello-compute', ['apps/hello-compute/main.c'], devices=['usb-device'])
        return image.build(application)

    def build_el0_abort():
        image = Image(out / 'build-el0-abort')
        application = image.application('el0-abort', ['checks/qemu-os/el0-abort-main.c'])
        return image.build(application)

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

    def build_large(name, large):
        """An application whose session lists large regions, on the board with 4 GiB of RAM and the upper map."""
        image = Image(out / name, extra_defines=['-DQEMU_OS_UPPER=1'])
        application = image.application('large-test', ['checks/qemu-os/large-main.c'], large=large)
        return image.build(application)

    def build_6g(name, large):
        """The 6 GiB test application (apps/large-6g) with a region of the emulator's size."""
        image = Image(out / name, extra_defines=['-DQEMU_OS_UPPER=1'])
        application = image.application('large-6g', ['apps/large-6g/main.c'], run_us=50_000_000, result_bytes=512, large=large)
        return image.build(application)

    def build_storage_write(name='build-storage-write', extra_defines=()):
        """The storage-write application on the write-capable owner (apps/os/sd_owner.c) over the board's RAM-disk card."""
        # Its session grants card writes, with the runner's bounds blob as the first input (apps/os/sd_owner.c write_granted).
        image = Image(out / name, extra_defines=list(extra_defines))
        application = image.application('storage-write', ['apps/storage-write-test/main.c', 'apps/storage-write-test/sha256_ce.S'],
                                        devices=['card-write'], run_us=55_000_000, result_bytes=512)
        # Catch unexpected FAT reservations without overriding the registry's newlib allocator.
        application[1].append((ROOT / 'drivers/storage/fat32_rw.c',
                               ('-Drealloc=qemu_fat_realloc', '-Dfree=qemu_fat_free')))
        return image.build(application)

    def build_storage_write_space(name='build-storage-write-space', service_mask=()):
        """The storage-write image with the upper memory mapped, so that the application has an address space and its
        main task a tag; the owner is created by the OS start list. service_mask, when given, defines the build's
        A733_SMP_SERVICE_MASK (include/a733_smp_placement.h)."""
        return build_storage_write(name, ['-DQEMU_OS_UPPER=1', '-DQEMU_OS_SD_OWNER=1', *service_mask])

    def build_default_placement():
        """An application with no init hook and a session of the default options: its placement, grant, run time and result
        size are the defaults."""
        image = Image(out / 'build-default-placement')
        return image.build(image.application('no-manifest', ['apps/no-manifest/main.c'], run_us=0, result_bytes=48))

    def build_notify():
        """An application that is given the OS's notifications while it waits (docs/notifications.md)."""
        image = Image(out / 'build-notify')
        application = image.application('notify-test', ['checks/qemu-os/notify-main.c'])
        return image.build(application)

    def build_tlbi(name, form, period):
        """The invalidation task of apps/os/tlbi-issuer.c, on core 5."""
        image = Image(out / name, extra_defines=['-DSUNSTONE_TLBI_ISSUER=%d' % form, '-DSUNSTONE_TLBI_PERIOD_TICKS=%d' % period,
                                                 '-DSUNSTONE_TLBI_CORE=5'], extra_sources=['apps/os/tlbi-issuer.c'])
        application = image.application('tlbi-test', ['checks/qemu-os/tlbi-main.c'])
        return image.build(application)

    def build_wake_race():
        """An application whose waits are given their event between the test and the registration."""
        image = Image(out / 'build-wake-race', extra_sources=['checks/qemu-os/wake-race.c'])
        application = image.application('wake-race', ['checks/qemu-os/wake-race-main.c'], devices=['usb-device'])
        return image.build(application, wraps=['board_service_blocked_wait'])

    def build_heap(name):
        """An application whose heap grows beyond the linked 4096 bytes, so that the ledger serves it (step 1 of
        docs/designs/application-memory-layout.md). The C library's sbrk is linked in; its allocator is not."""
        image = Image(out / name, extra_defines=['-DQEMU_OS_UPPER=1'])
        application = image.application('heap-test', ['checks/qemu-os/heap-main.c'])
        return image.build(application)

    def build_heap_ctor(name):
        """The heap application whose static constructor takes a block from sbrk before the main task runs."""
        image = Image(out / name, extra_defines=['-DQEMU_OS_UPPER=1'])
        application = image.application('heap-test', ['checks/qemu-os/heap-ctor-main.c'])
        return image.build(application)

    def build_usb_race():
        """An application that is started while the transport becomes ready between its liveness test and its wait."""
        image = Image(out / 'build-usb-race', extra_sources=['checks/qemu-os/usb-race.c'])
        application = image.application('hello-compute', ['apps/hello-compute/main.c'], devices=['usb-device'])
        return image.build(application, wraps=['board_service_blocked_wait'])

    def build_slot1():
        """An application with memory in level-1 slot 1 above the EL0 window."""
        image = Image(out / 'build-slot1', extra_defines=['-DQEMU_OS_UPPER=1'])
        application = image.application('slot1-test', ['checks/qemu-os/slot1-main.c'])
        return image.build(application)

    def build_slot1_direct():
        """The same application, whose init hook creates its task by a direct FreeRTOS call."""
        image = Image(out / 'build-slot1-direct', extra_defines=['-DQEMU_OS_UPPER=1', '-DSLOT1_DIRECT_CREATE=1'])
        application = image.application('slot1-test', ['checks/qemu-os/slot1-main.c'])
        return image.build(application)

    def build_memory():
        """An application that takes and gives back memory while it runs (ss_memory_acquire)."""
        image = Image(out / 'build-memory', extra_defines=['-DQEMU_OS_UPPER=1'])
        application = image.application('memory-test', ['checks/qemu-os/memory-main.c'], run_us=60_000_000)
        return image.build(application)

    def build_upper():
        """The same application taking 1 GiB, which lies in level-1 slot 2, above the unmapped hole (step 6b)."""
        image = Image(out / 'build-upper', extra_defines=['-DQEMU_OS_UPPER=1', '-DSLOT1_BYTES=0x40000000'])
        application = image.application('slot1-test', ['checks/qemu-os/slot1-main.c'])
        return image.build(application)

    def build_many_session_records():
        image = Image(out / 'build-many-records', extra_defines=['-DQEMU_OS_UPPER=1'])
        application = image.application('hello-compute', ['apps/hello-compute/main.c'], devices=['usb-device'],
                                        outputs=[1] * 224, large=[{'bytes': host.abi.BLOCK} for _ in range(11)])
        return image.build(application)

    def build_facts():
        image = Image(out / 'build-hw-facts', extra_defines=['-DSUNSTONE_A733_HW_FACTS=1'],
                      extra_sources=['platform/a733/hw_facts.c'])
        application = image.application('hw-facts', ['apps/hw-facts/main.c'], result_bytes=hw_facts.TABLE_BYTES)
        return image.build(application)

    def build_rt_cores(name, extra_defines=()):
        """An application testing declared real-time cores, placement masks and rt/* registry bounds."""
        image = Image(out / name, extra_defines=['-DQEMU_OS_UPPER=1', *extra_defines])
        application = image.application('rt-cores-test', ['checks/qemu-os/rt-cores-main.c'], result_bytes=160)
        return image.build(application)

    old_scheduler = unguarded_prestart_scheduler(out / 'prestart-yield-scheduler')
    with ThreadPoolExecutor(max_workers=8) as pool:
        prestart_elf = pool.submit(build_prestart_yield, old_scheduler, a55_board(out / 'prestart-yield-board'))
        os_elf = pool.submit(build_hello, 'build-os', args.services_source)
        no_usb_elf = pool.submit(build_hello, 'build-no-usb', None, False)
        (out / 'build-reverted').mkdir()
        control_elf = pool.submit(build_hello, 'build-reverted-services', reverted_services(out / 'build-reverted'))
        latency_elf = pool.submit(build_latency)
        latency_direct_elf = pool.submit(build_latency_direct)
        el0_elf = pool.submit(build_el0_abort)
        tls_elf = pool.submit(build_thread_local, 'build-thread-local')
        tls_aligned = pool.submit(build_thread_local, 'build-thread-local-aligned', phase=0)
        tls_zero = pool.submit(build_thread_local, 'build-thread-local-zero', phase=8, zero_only=True)
        tls_unrestored_elf = pool.submit(build_thread_local, 'build-thread-local-unrestored', False)
        facts_elf = pool.submit(build_facts)
        large_elf = pool.submit(build_large, 'build-large', large_region(LARGE_FILE, LARGE_DIGEST))
        many_records_elf = pool.submit(build_many_session_records)
        large_nodigest_elf = pool.submit(build_large, 'build-large-nodigest', large_region(LARGE_FILE))
        # Three regions of 1.5, 1.5 and 1 GiB, more than the board's upper memory holds.
        too_big = [{'name': n, 'bytes': b, 'source_bytes': 1 << 20, 'file': '/%s.bin' % n, 'sha256': LARGE_DIGEST}
                   for n, b in (('a', 3 << 29), ('b', 3 << 29), ('c', 1 << 30))]
        large_big_elf = pool.submit(build_large, 'build-large-too-big', too_big)
        # The emulator's region: 256 MiB, readable and writable, with no source.
        large_6g_elf = pool.submit(build_6g, 'build-large-6g', [{'name': 'big', 'bytes': 256 << 20, 'access': ['read', 'write']}])
        storage_write_elf = pool.submit(build_storage_write)
        heap_elf = pool.submit(build_heap, 'build-heap')
        heap_ctor = pool.submit(build_heap_ctor, 'build-heap-ctor')
        slot1_elf = pool.submit(build_slot1).result()
        slot1_direct_elf = pool.submit(build_slot1_direct).result()
        heap_elf = heap_elf.result()
        notify_elf = pool.submit(build_notify).result()
        default_elf = pool.submit(build_default_placement).result()
        tlbi_elfs = {k: pool.submit(build_tlbi, 'build-tlbi-%d-%d' % k, *k).result() for k in ((0, 1), (1, 1), (2, 10), (3, 1))}
        upper_elf = pool.submit(build_upper).result()
        memory_elf = pool.submit(build_memory).result()
        usb_race_elf = pool.submit(build_usb_race).result()
        wake_race_elf = pool.submit(build_wake_race).result()
        storage_write_space_elf = pool.submit(build_storage_write_space).result()
        storage_write_spread_elf = pool.submit(build_storage_write_space, 'build-storage-write-spread',
                                               ['-DA733_SMP_SERVICE_MASK=0x1Fu']).result()
        rt_declared_elf = pool.submit(build_rt_cores, 'build-rt-declared', ['-DTEST_RT_CORES_MASK=0xc2u']).result()
        rt_spread_elf = pool.submit(build_rt_cores, 'build-rt-spread',
                                    ['-DTEST_RT_CORES_MASK=0xc2u', '-DA733_SMP_SERVICE_MASK=0x1Fu']).result()
        rt_undeclared_elf = pool.submit(build_rt_cores, 'build-rt-undeclared').result()
        rt_invalid_elf = pool.submit(build_rt_cores, 'build-rt-invalid', ['-DTEST_RT_CORES_MASK=0x03u']).result()
        large_elf, large_big_elf, large_6g_elf, large_nodigest_elf = large_elf.result(), large_big_elf.result(), large_6g_elf.result(), large_nodigest_elf.result()
        storage_write_elf = storage_write_elf.result()
        latency_direct_elf = latency_direct_elf.result()
        os_elf, control_elf, latency_elf, el0_elf, prestart_elf, facts_elf = (
            os_elf.result(), control_elf.result(), latency_elf.result(), el0_elf.result(),
            prestart_elf.result(), facts_elf.result())
    built = time.monotonic() - started
    no_usb_elf = no_usb_elf.result()
    tls_elf, tls_unrestored_elf = tls_elf.result(), tls_unrestored_elf.result()

    def run_case(name, elf, scenario_bytes, input_bytes=data, memory=MEMORY, extra_inputs=(), cpu_critical=0, lifetime=None,
                 apb1=(0, 24000000), output_base=None, run_us=None):
        raw, contract, run = session_for(elf, input_bytes, cpu_critical, lifetime, apb1, output_base, run_us)
        inputs = list(run['inputs'])
        inputs += list(extra_inputs)
        output, status, seconds = boot(elf, raw, contract, scenario_bytes, inputs, out / (name + '.log'), memory=memory)
        case = Case(name, output, status, seconds, out / (name + '.log'))
        case.owners_within_slots()
        results.append(case)
        return case

    usb_delay_ms = 30
    c = run_case('normal-start-no-usb', no_usb_elf,
                 scenario(fault=4, usb_ready_ms=60000, limit_ms=2000))
    c.clean()
    c.require(c.finished is not None and bytes.fromhex(c.finished['result']) == expected,
              'the application without USB0 did not complete')
    c.require('USB0-START' not in c.output, 'an ungranted USB0 task started')
    c = run_case('many-session-records', many_records_elf.result(), scenario(usb_ready_ms=usb_delay_ms),
                 memory='4G', output_base=0x50000000)
    c.clean()
    c.require(c.main is not None and c.main['regions'] == '225', 'all input and output spans are granted')
    c.require(len(lines(c.output, 'LARGE-ADMITTED')) == 11, 'all eleven large regions are admitted')
    c.require(c.finished is not None and bytes.fromhex(c.finished['result']) == expected, 'application returns checksum')

    # 1. Normal start: the OS reports live, the application's main entry runs, and it finishes.
    c = run_case('normal-start', os_elf, scenario(usb_ready_ms=usb_delay_ms))
    c.clean()
    c.require(c.main is not None and c.main['name'] == 'hello-compute' and c.main['live'] == '1',
              'the application did not reach its main entry with the OS live')
    c.require(int(c.main['t_us']) >= usb_delay_ms * 1000,
              'the application started before the USB transport was ready, so its wait path never ran')
    # hello-compute asks for no placement: its main task runs on any Cortex-A55 core (cores 0 to 5) and its grant lists its one input.
    c.require(int(c.main['core']) < 6 and c.main['regions'] == '1', 'application placement or grant differs')
    c.require(c.finished is not None and c.finished['status'] == '1', 'the application did not finish')
    c.require(bytes.fromhex(c.finished['result']) == expected, 'the result differs from the Adler-32 of the input')
    # The result word beside the stop reason (SVC #0x5c0f): the payload's first word, the Adler-32, and its length.
    crumb = lines(c.output, 'RESULT-CRUMB')
    c.require(len(crumb) == 1 and int(crumb[0]['word'], 16) == adler32(data) and crumb[0]['bytes'] == str(len(expected)),
              'the result word differs from the result record: %s' % crumb)
    c.require(int(c.main['t_us']) <= int(c.finished['t_us']), 'the application finished before it started')
    c.require(c.cleared is not None, 'the OS never cleared the thermal throttle')
    boot_line = lines(c.output, 'BOOT')[0]
    c.require(boot_line['cores'] == '8' and boot_line['workload'] == '2', 'board description differs')
    # The thermal service is created without an affinity, so it runs on the service core alone (include/os_space.h,
    # os_space_default_affinity). On the A55 mask it landed on CPU2, where the stage 7b latency series (2026-11-15)
    # showed slow busy wakes every 25 ms, the service's read period.
    space = lines(c.output, 'TASK-SPACE')
    c.require(len(space) == 1 and space[0].get('thermal_cores') == '1',
              'the thermal service may run outside the service core: %s' % (space,))

    # 2. The zero sealed deadline. The earlier services.c refuses the application's first wait.
    c = run_case('zero-sealed-deadline-reverted', control_elf, scenario(usb_ready_ms=usb_delay_ms))
    c.failed_with('APPLICATION', 0x757)

    # 3. Sensors not yet read when the application starts: the OS holds the throttle, the
    # application starts and finishes, and the throttle clears when the last sensor answers
    # (after the one-second freshness window, so the unread sensors also read as stale).
    c = run_case('sensors-not-yet-read', os_elf, scenario(first_ms=(2, 2, 2, 1500, 1500), usb_ready_ms=usb_delay_ms))
    c.clean()
    c.require(c.main is not None and c.main['throttled'] == '1' and int(c.main['t_us']) < 1_500_000,
              'the application did not start while sensors were unread')
    c.require(c.cleared is not None and int(c.cleared['t_us']) >= 1_500_000,
              'the throttle cleared before the last sensor was read')
    c.require(c.finished is not None and c.finished['status'] == '1', 'the application did not finish')

    # 4. A sensor that never answers: after five seconds without a reading the thermal owner
    # ends the session and names itself.
    c = run_case('sensor-lost', os_elf, scenario(first_ms=(2, 2, None, 2, 2), usb_ready_ms=usb_delay_ms, limit_ms=9000))
    c.failed_with('THERMAL')
    c.require(5_000_000 <= int(c.failure['t_us']) < 6_500_000, 'the lost sensor was reported at %s us' % c.failure['t_us'])

    # 4b. A sensor that reads above the critical limit: the stop record carries the reading that caused it (a stop returns no
    # report; the runner reads this record after the reset). Channel 3 at 62 C against a session limit of 60 C (the board model's sensors top out near 65 C).
    c = run_case('sensor-critical-reading', os_elf, scenario(temperature_c=(52, 60, 48, 62, 50), usb_ready_ms=usb_delay_ms, limit_ms=9000), cpu_critical=60000)
    c.failed_with('THERMAL')
    word = int(c.failure['value'], 16)
    c.require(word >> 31 == 1 and not word >> 30 & 1 and (word >> 24 & 7) == 3 and 61_000 <= (word & 0xffffff) <= 63_000,
              'the stop record holds %#x, not channel 3 near 62000 mC' % word)

    # 5. An OS service that fails to start ends the session with a named record, not a hang.
    for fault, group in ((1, 'THERMAL'), (3, 'PMIC')):
        c = run_case('service-start-fault-%d' % fault, os_elf, scenario(fault=fault, usb_ready_ms=usb_delay_ms))
        c.failed_with(group)
        c.require(int(c.failure['t_us']) < 1_000_000, 'the record came late: %s us' % c.failure['t_us'])
    # A closed sensor clock is a state the thermal owner establishes itself: it reads GPADC24M before its lease, takes
    # the clock exclusively and configures it, so the application finishes.
    c = run_case('thermal-clock-closed', os_elf, scenario(fault=2, usb_ready_ms=usb_delay_ms))
    c.clean()
    c.require(c.finished is not None and bytes.fromhex(c.finished['result']) == expected,
              'the application did not finish after the thermal owner configured the closed sensor clock')

    # 6. The latency CPU control reaches its main entry on the Cortex-A76 pair's first core.
    c = run_case('latency-main-entry', latency_elf, scenario(linger_us=1, usb_ready_ms=usb_delay_ms), None)
    c.clean()
    c.require(c.main is not None and c.main['name'] == 'latency' and c.main['core'] == '6' and c.main['live'] == '1',
              'latency did not reach its main entry on core 6')
    # Left to run, it stops at its first CPU-point check: the OS CPU clock owner is not modeled,
    # so the clock record never shows the top operating points (apps/latency/native.c, 0xb03).
    c = run_case('latency-clock-not-modeled', latency_elf, scenario(usb_ready_ms=usb_delay_ms), None)
    c.failed_with('APPLICATION', 0xb03)
    c.require(c.main is not None and c.main['name'] == 'latency', 'latency did not reach its main entry')

    # The same application with its task creations made direct FreeRTOS calls (the mutation): the real init hook, run by the image's own
    # application start with os_space_app_init_active set, ends in the image's os_space_refuse_create with the detail 0x7a1 and never
    # reaches the main entry; the unmutated image above did.
    c = run_case('latency-init-hook-direct-creation-refused', latency_direct_elf, scenario(usb_ready_ms=usb_delay_ms), None)
    c.require('FAILURE-RECORD group=APPLICATION detail=0x7a1' in c.output and 'PANIC board application startup' in c.output,
              'the direct creation in the latency init hook was not refused with detail 0x7a1: %s' % c.output[-400:])
    c.require(c.main is None, 'the latency application reached its main entry after a direct creation in its init hook')

    # 7. The resident lifetime: a supervisor renews the four-second watchdog while every
    # service reports. A healthy session outlives the first expiry; a transport that stalls
    # after it was ready is named by the supervisor; a transport that never reports is
    # reset by the watchdog at the first expiry. These sessions have no run bound (a production card boot), so the
    # supervisor keeps renewing after the application completes.
    c = run_case('resident-normal-start', no_usb_elf,
                 scenario(fault=4, usb_ready_ms=60000, hold_ms=5000, lifetime=2), run_us=0)
    c.clean()
    c.require('USB0-START' not in c.output, 'an ungranted resident USB0 task started')
    c.require(c.finished is not None and bytes.fromhex(c.finished['result']) == expected
              and int(c.finished['t_us']) >= 5_000_000, 'the resident session did not outlive the first watchdog expiry')
    crumb = lines(c.output, 'RESULT-CRUMB')
    c.require(len(crumb) == 1 and int(crumb[0]['word'], 16) == adler32(data), 'the resident result word differs: %s' % crumb)
    # The card boot's handoff: the board holds boot0's APB1 (SYS24M/1, the virtual board's seed), while the session
    # carries the FEL ROM's (PERI0/6, 100 MHz), as tools/board_state.py records it from a FEL contact. The thermal owner
    # reads APB1 itself, so its startup adopts boot0's value and the application finishes; an owner that takes the
    # session's value refuses at its APB1 check (stage 3 rerun, 1796773759089937026-957dc553).
    c = run_case('resident-boot0-apb1', no_usb_elf, scenario(fault=4, usb_ready_ms=60000, hold_ms=5000, lifetime=2),
                 apb1=(0x03000005, 100000000), run_us=0)
    c.clean()
    c.require(c.finished is not None and bytes.fromhex(c.finished['result']) == expected,
              'the resident session did not finish from boot0\'s APB1 with the FEL value in the session')
    # A session whose run is bounded (a bench card boot, 2 s here) ends at the application's completion through the stop
    # routine's DEADLINE ending (power-plan D2, apps/os/services.c). The virtual board links no stop routine
    # (platform/qemu-os/absent.c), so the request goes nowhere and the supervisor keeps renewing: the application's
    # result is recorded and renewal does not stop at the completion, as it did before D2.
    c = run_case('resident-bench-completion-requests-stop', no_usb_elf,
                 scenario(fault=4, usb_ready_ms=60000, hold_ms=5000, lifetime=2))
    crumb = lines(c.output, 'RESULT-CRUMB')
    c.require(len(crumb) == 1 and int(crumb[0]['word'], 16) == adler32(data),
              'the bench session did not finish its application: %s' % crumb)
    stop = [x for x in lines(c.output, 'STOP status=5 detail=0') if int(x['t_us']) < 4_000_000]
    c.require(not stop, 'the bench session stopped renewal at completion, the completion-by-watchdog D2 removed: %s' % stop)
    c = run_case('resident-service-stall', os_elf, scenario(fault=5, usb_ready_ms=usb_delay_ms, hold_ms=4000, lifetime=2), run_us=0)
    c.failed_with('BOARD')
    c.require('STOP status=5 detail=2' in c.output, 'the supervisor did not name the stalled transport')
    c.require(1_000_000 <= int(c.failure['t_us']) < 2_500_000, 'the stall was reported at %s us' % c.failure['t_us'])
    c = run_case('resident-service-silent', os_elf, scenario(fault=4, usb_ready_ms=usb_delay_ms, limit_ms=9000, lifetime=2), run_us=0)
    # At the loader's first expiry (4 s) the supervisor, which runs every 20 ms, refuses renewal because the
    # transport never reported, and the armed watchdog expires at the same instant. Which happens first
    # depends on the phase between the two, which the deterministic clock fixes for a given image. Both
    # are the designed stop: the board's reset, or the supervisor's named stop of the silent transport.
    reset = lines(c.output, 'WATCHDOG-RESET')
    if reset:
        c.require(c.status == 5 and 4_000_000 <= int(reset[0]['t_us']) < 4_300_000, 'the reset came at the wrong time')
    else:
        c.failed_with('BOARD')
        c.require('STOP status=5 detail=2' in c.output, 'the supervisor did not name the silent transport')
        c.require(4_000_000 <= int(c.failure['t_us']) < 4_300_000, 'the stop came at %s us' % c.failure['t_us'])
    c.require(c.main is None, 'the application started with the transport silent')

    # 8. A data abort at EL0 (the failure return's admission, apps/os/cpu-return-el0.S): the real
    # translation fault reaches the EL1 vector, which abandons the task on a reserved stack. The
    # board's function records the application failure with the exception class, the faulting
    # address and the faulting instruction, and suspends the task. The other cores go on until the
    # monitor ends the run, with no unhandled-exception report.
    c = run_case('el0-data-abort', el0_elf, scenario(usb_ready_ms=usb_delay_ms))
    c.failed_with('APPLICATION', 0xe24)
    c.require('EXCEPTION' not in c.output, 'the vector did not admit the EL0 exception')
    c.require(c.main is not None and c.main['name'] == 'el0-abort' and c.main['core'] == '2', 'the application did not start')
    c.require(int(c.failure['value'], 16) == 0x7a000000, 'the record holds the address %s' % c.failure['value'])
    # Bit 31 marks a return address, bits 30:16 hold ESR bits 14:0 (WnR and a level 2 translation fault: 0x46).
    c.require(int(c.failure['site'], 16) == 0x80464e24, 'the record holds the site %s' % c.failure['site'])
    symbol = [x for x in host.ELFFile(open(el0_elf, 'rb')).get_section_by_name('.symtab').iter_symbols()
              if x.name == 'el0_abort_main'][0]
    c.require(symbol['st_value'] <= int(c.failure['caller'], 16) < symbol['st_value'] + symbol['st_size'],
              'the faulting instruction %s lies outside the application main' % c.failure['caller'])
    c.require(c.failure['core'] == '2', 'the fault was taken on core %s' % c.failure['core'])
    state = lines(c.output, 'APP-TASK-STATE')
    c.require(state and state[0]['state'] == '3', 'the faulting task is not suspended: %s' % state)
    c.require(c.finished is None, 'the application went on past the fault')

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
            image = host.ELFFile(stream)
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

    # An application with no init hook, in a session of the default options: its main task runs on a Cortex-A55 core with the
    # default grant (no device, input or worker core) and returns its 48-byte result after ten deadlines 100 ms apart
    # (apps/no-manifest/main.c).
    c = run_case('default-placement', default_elf, scenario(usb_ready_ms=usb_delay_ms), None)
    c.clean()
    c.require(c.main is not None and int(c.main['core']) < 6 and c.main['regions'] == '0',
              'the default main task ran off the A55 cores or was granted a region')
    c.require(c.finished is not None and c.finished['payload_bytes'] == '48', 'the default application did not finish')
    magic, version, main_core, workers, deadlines, late, elapsed, margin = struct.unpack('<QIIIIQQQ', bytes.fromhex(c.finished['result']))
    c.require((magic, version, main_core, workers, deadlines) == (0x3146494e414d4f4e, 1, 0xffffffff, 0, 10) and
              elapsed >= 1_000_000 and margin > 0, 'the default application result differs')
    # The same image in a session 37 s longer than the 60 s that tools/session.py derives for it: the session carries the
    # lifetime, so the finish time, and with it the margin, moves by the difference (less the variation of the run's own time).
    c = run_case('default-placement-session-lifetime', default_elf, scenario(usb_ready_ms=usb_delay_ms), None, lifetime=97)
    c.clean()
    c.require(c.finished is not None and c.finished['payload_bytes'] == '48', 'the default application did not finish')
    longer = struct.unpack('<QIIIIQQQ', bytes.fromhex(c.finished['result']))[7]
    c.require(abs(longer - margin - 37_000_000) < 5_000_000,
              'the margin moved by %d us, not by the 37 s of the longer session' % (longer - margin))

    # 10. The hardware facts probe (docs/hardware/a733-facts-probe.md): every core records its registers at EL1 before
    # the scheduler, the application returns the table, and the host decoder reads it. QEMU's GICv3 is not the
    # A733's, so the table names the virtual board and can never be merged into the hardware facts.
    c = run_case('hw-facts', facts_elf, scenario(usb_ready_ms=usb_delay_ms), None)
    c.clean()
    c.require(c.finished is not None and c.finished['payload_bytes'] == str(hw_facts.TABLE_BYTES),
              'the application did not return the facts table')
    chunks = sorted((int(l['offset']), l['hex']) for l in lines(c.output, 'APP-RESULT'))
    c.require([o for o, _ in chunks] == list(range(0, hw_facts.TABLE_BYTES, 96)), 'the facts table was printed in pieces that do not join')
    table = bytes.fromhex(''.join(h for _, h in chunks))
    (out / 'hw-facts-table.bin').write_bytes(table)
    header, facts = hw_facts.decode(table)
    c.require(header['platform'] == 'qemu-os-board', 'the table names %s' % header['platform'])
    by = {(f['name'], f['core']): f for f in facts}
    c.require(all(by[('cpu.midr_el1.partnum', k)]['value'] == 0xd0b and by[('cpu.cntfrq_el0', k)]['value'] == 24000000
                  for k in range(8)), 'a core did not report the Cortex-A76 and the declared 24 MHz counter')
    c.require(len({by[('cpu.mpidr_el1', k)]['value'] for k in range(8)}) == 8, 'the cores do not report eight different MPIDR values')
    c.require(by[('gic.dist.gicd_ctlr.ds1_ds', 0)]['value'] == 1 and by[('gic.dist.gicd_ctlr.ds1_are', 0)]['value'] == 1, 'GICD_CTLR does not have DS and ARE_S set as the virtual board')
    c.require(by[('gic.redist.intid27.priority_after_write', 0)]['value'] == by[('gic.redist.intid27.priority_after_write', 0)]['written'],
              'the PPI 27 write test did not read back what it wrote')
    c.require(by[('gic.dist.spi97.route_requested', 0)]['value'] == 0x100d8, 'the probe image routes INTID 97 at 0xd8 on core 0')
    c.require(by[('mmio.0x07064000', 0)]['status'] == 'unmeasured', 'the PPU word was read although its gate is closed')

    # 11. Large regions. The OS takes them from the ledger before the scheduler starts and a loader task fills them from
    # a RAM disk through the FAT32 reader and two buffers. The application waits for the region, reads it at EL0 in its
    # own address space and reports.
    good = ramdisk(out, 'disk-good', {'sunstone-test': {'sunstone-region-test.bin': LARGE_FILE}})
    wrong = bytearray(LARGE_FILE)
    wrong[1 << 20] ^= 1
    corrupt = ramdisk(out, 'disk-corrupt', {'sunstone-test': {'sunstone-region-test.bin': bytes(wrong)}})
    empty = ramdisk(out, 'disk-empty', {'unrelated.txt': b'no test file here\n'})
    mode0 = struct.pack('<QQ', 0, LARGE_FOLD) + bytes(4080)
    mode1 = struct.pack('<QQ', 1, LARGE_FOLD) + bytes(4080)
    c = run_case('large-region-loaded', large_elf, scenario(usb_ready_ms=usb_delay_ms), mode0, '4G',
                 [(RAMDISK_ADDRESS, good)])
    c.clean()
    admitted = lines(c.output, 'LARGE-ADMITTED')
    # The ledger places a 1 GiB region in the first level-1 slot that the application image area leaves free.
    region_base = -(-max(a + n for a, n in host.memory_layout.app_extents(large_elf)) // (1 << 30)) * (1 << 30)
    c.require(len(admitted) == 1 and (int(admitted[0]['base'], 16), int(admitted[0]['bytes'], 16)) == (region_base, 1 << 30)
              and admitted[0]['state'] == '0' and admitted[0]['asid'] == '1',
              'admission differs: %s' % [a['line'] for a in admitted])
    c.require(c.finished is not None and c.finished['status'] == '1', 'the application did not finish')
    tag, fold = struct.unpack('<QQ', bytes.fromhex(c.finished['result']))
    c.require(tag == 0x4c4152474f4b and fold == LARGE_FOLD, 'result %#x %#x: the region did not read back as the file' % (tag, fold))
    # The file is absent: the loader reports it, the application sees a failed region and returns normally.
    c = run_case('large-region-file-absent', large_elf, scenario(usb_ready_ms=usb_delay_ms), mode0, '4G', [(RAMDISK_ADDRESS, empty)])
    c.clean()
    tag, error = struct.unpack('<QQ', bytes.fromhex(c.finished['result']))
    c.require(c.finished['status'] == '1' and tag == 0x4c415247464c and error == 0xfffffffa, 'absent file: result %#x %#x' % (tag, error))
    # The file differs from the declared digest in one bit: the region never becomes ready.
    c = run_case('large-region-digest-mismatch', large_elf, scenario(usb_ready_ms=usb_delay_ms), mode0, '4G', [(RAMDISK_ADDRESS, corrupt)])
    c.clean()
    tag, error = struct.unpack('<QQ', bytes.fromhex(c.finished['result']))
    c.require(tag == 0x4c415247464c and error == 0xfffffff5, 'digest mismatch: result %#x %#x' % (tag, error))
    # A region declared without a digest is not hashed: the corrupted file loads, the loader reports READY, and the
    # application (which compares the fold itself) sees the corruption.
    c = run_case('large-region-no-digest', large_nodigest_elf, scenario(usb_ready_ms=usb_delay_ms), mode0, '4G', [(RAMDISK_ADDRESS, corrupt)])
    c.clean()
    c.require(c.finished is not None and c.finished['status'] == '1', 'the application did not finish')
    tag, fold = struct.unpack('<QQ', bytes.fromhex(c.finished['result']))
    c.require(tag == 0x4c4152474d4d, 'no-digest load: result tag %#x, not a loaded region with a differing fold' % tag)
    # A region with no source is ready at once. The virtual board has room
    # for 256 MiB in slot 1. The application checks the address pattern there.
    c = run_case('large-region-unfilled', large_6g_elf, scenario(usb_ready_ms=usb_delay_ms), None, '4G')
    c.clean()
    c.require(c.finished is not None and c.finished['status'] == '1', 'the application did not finish')
    parts = {int(o): h for o, h in re.findall(r'APP-RESULT offset=(\d+) hex=([0-9a-f]+)', c.output)}
    words = struct.unpack('<64Q', bytes.fromhex(''.join(parts[o] for o in sorted(parts))))
    c.require(words[0] == 0x36474f4e45 and words[1] == 2 and words[2] == 0, 'tag/state/error %#x %d %d' % words[:3])
    admitted = lines(c.output, 'LARGE-ADMITTED')
    c.require(len(admitted) == 1 and (int(admitted[0]['base'], 16), int(admitted[0]['bytes'], 16)) == (words[4], words[3]),
              'the application reported a different region from admission')
    c.require(words[3] == 256 << 20 and 0x50000000 <= words[4] and words[4] + words[3] <= 0x79000000
              and not words[4] & 0x1fffff, 'region %#x at %#x' % (words[3], words[4]))
    c.require(all(t > 0 for t in words[8:8 + 24 + 6]), 'a pass has no time: %s' % (words[8:38],))
    c.require(words[38] == (256 << 20) // 8 and words[39] == 0, 'integrity: %d words, %d mismatches' % (words[38], words[39]))
    # A second EL0 task that runs in no application space reads the region: a permission fault, reported with the region's address.
    c = run_case('large-region-other-space-faults', large_elf, scenario(usb_ready_ms=usb_delay_ms), mode1, '4G', [(RAMDISK_ADDRESS, good)])
    c.failed_with('APPLICATION', 0xe24)
    c.require(int(c.failure['value'], 16) == region_base, 'the fault address is %s' % c.failure['value'])
    # The kernel's upper slots are split for free-chunk policy conversion;
    # an untagged task therefore fails the EL0 permission check at level 2.
    c.require(int(c.failure['site'], 16) == 0x800e4e24, 'the record holds the site %s: not a level 2 permission fault on a read' % c.failure['site'])
    # The provider is present but the device fails: at the metadata, at the start of a request, in the middle of the
    # stream, or there is no device. The loader fails the region with its status; the application is told and returns.
    # The file is larger than five requests (4 MiB = 32 requests of 128 KiB), so the mid-stream failure falls inside it.
    for fault, name, status in ((6, 'mount', 0xfffffffe), (7, 'submit', 0xffffffff), (8, 'midway', 0xffffffff), (9, 'absent', 0xffffffff)):
        c = run_case('large-device-%s' % name, large_elf, scenario(fault=fault, usb_ready_ms=usb_delay_ms), mode0, '4G',
                     [(RAMDISK_ADDRESS, good)])
        c.clean()
        tag, error = struct.unpack('<QQ', bytes.fromhex(c.finished['result']))
        c.require(c.finished['status'] == '1' and tag == 0x4c415247464c and error == status,
                  'device fault %s: result %#x %#x, expected status %#x' % (name, tag, error, status))

    # The task switch: a round trip between two tasks on one core, with and without a TTBR0 write at each switch.
    mode2 = struct.pack('<QQ', 2, LARGE_FOLD) + bytes(4080)
    c = run_case('large-region-switch-cost', large_elf, scenario(usb_ready_ms=usb_delay_ms), mode2, '4G', [(RAMDISK_ADDRESS, good)])
    c.clean()
    tag, same, different, rounds = struct.unpack('<4Q', bytes.fromhex(c.finished['result']))
    c.require(tag == 0x4c4152474245 and rounds == 20000, 'switch benchmark result %#x' % tag)
    switch_cost = {'rounds': rounds, 'same_space_ticks': same, 'different_space_ticks': different,
                   'note': 'QEMU instruction time (-icount shift=0), not hardware cycles'}

    # An application task on the service core runs below every service task there (include/os_space.h), and the session
    # ends cleanly while two of them spin there.
    mode3 = struct.pack('<QQ', 3, LARGE_FOLD) + bytes(4080)
    c = run_case('large-service-core-priority-cap', large_elf, scenario(usb_ready_ms=usb_delay_ms), mode3, '4G',
                 [(RAMDISK_ADDRESS, good)])
    c.clean()
    seen = struct.unpack('<7Q', bytes.fromhex(c.finished['result']))
    c.require(seen == (0x4c4152474350, 1, 5, 1, 5, 1, 2),
              'priorities created on core 0, off it, moved onto it, untagged there, tagged again: %s' % (seen[1:6],))

    # Regions that exceed the board's upper memory stop the start before any task runs.
    c = run_case('large-regions-too-big', large_big_elf, scenario(usb_ready_ms=usb_delay_ms), memory='4G')
    c.require(c.main is None and not lines(c.output, 'LARGE-ADMITTED'), 'the application started although the ledger refused its regions')
    c.require(c.failure is not None, 'the refusal left no failure record')

    # The heap beyond the image's startup reservation grows from the ledger (step 1 of docs/designs/application-memory-layout.md). The
    # memory the ledger hands out may hold a pattern from an earlier owner; the heap must reach the application zeroed.
    stale = bytes([0xa5]) * (8 << 20)
    stale_at = [(0x50000000, stale), (0x50800000, stale), (0x51000000, stale)]
    heap_input = lambda mode: struct.pack('<Q', mode) + bytes(4088)
    c = run_case('heap-from-ledger', heap_elf, scenario(usb_ready_ms=usb_delay_ms), heap_input(0), '4G', stale_at)
    c.clean()
    c.require(c.finished is not None and c.finished['status'] == '1', 'the heap application did not finish')
    tag, base, peak, error, linked = struct.unpack('<5Q', bytes.fromhex(c.finished['result']))
    # The first block is 2 MiB aligned and above the linked heap; the break reached 3 MiB: the first block's 1 MiB, then
    # 2 MiB more that cross into a second block at its end. The request for more memory than the machine has failed with ENOMEM.
    c.require(tag == 0x48454150204f4b and base and not base & 0x1fffff and peak == 3 << 20 and error == 12,
              'heap result tag %#x base %#x peak %#x errno %d' % (tag, base, peak, error))
    heap_base = base
    c = run_case('heap-grows-past-blocked-end', heap_elf, scenario(usb_ready_ms=usb_delay_ms), heap_input(5), '4G', stale_at)
    c.clean()
    c.require(c.finished is not None and c.finished['status'] == '1', 'the heap application did not finish')
    tag, hole, base, blocker, growth = struct.unpack('<5Q', bytes.fromhex(c.finished['result']))
    c.require(tag == 0x48454150204f4b and base == hole + (4 << 20) and blocker == base + (2 << 20)
              and growth >= blocker + (2 << 20),
              'heap result tag %#x hole %#x base %#x blocker %#x growth %#x' % (tag, hole, base, blocker, growth))
    # A task that is in no application space creates a task: the child stays out, and its read of the heap is a
    # permission fault at the first byte.
    c = run_case('heap-other-space-faults', heap_elf, scenario(usb_ready_ms=usb_delay_ms), heap_input(1), '4G', stale_at)
    c.failed_with('APPLICATION', 0xe24)
    c.require(int(c.failure['value'], 16) == heap_base, 'heap fault address %s, the heap starts at %#x' % (c.failure['value'], heap_base))
    # The application's writable space ends at the heap's block: a write to the next byte, memory the OS holds or maps
    # read-only (the thermal reading table), is a permission fault.
    c = run_case('heap-end-faults', heap_elf, scenario(usb_ready_ms=usb_delay_ms), heap_input(2), '4G', stale_at)
    c.failed_with('APPLICATION', 0xe24)
    c.require(int(c.failure['value'], 16) == heap_base + (2 << 20), 'the byte after the heap block faults at %s, expected %#x' % (c.failure['value'], heap_base + (2 << 20)))
    # A worker attached to the application's space writes the heap and the main task reads it.
    c = run_case('heap-worker-shares', heap_elf, scenario(usb_ready_ms=usb_delay_ms), heap_input(3), '4G', stale_at)
    c.clean()
    tag, base, size, peak, fold = struct.unpack('<5Q', bytes.fromhex(c.finished['result']))
    expected_fold = 0
    for i in range(4096):
        expected_fold ^= (0x9e3779b97f4a7c15 * (i + 1)) & (2 ** 64 - 1)
    c.require(tag == 0x48454150204f4b and fold == expected_fold and peak == 1, 'worker result %#x fold %#x, expected %#x; writer shares the main task tag: %d' % (tag, fold, expected_fold, peak))
    # A task of a task of the application creates a task that writes the heap: no call puts any of them in the space.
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
    # Memory that ss_memory_acquire takes above the 48 MiB window lies in level-1 slot 1 and is mapped for its application alone.
    c = run_case('memory-in-slot-1', slot1_elf, scenario(usb_ready_ms=usb_delay_ms), heap_input(0), '4G')
    c.clean()
    admitted = lines(c.output, 'LARGE-ADMITTED')
    tag, address, size, fold = struct.unpack('<4Q', bytes.fromhex(c.finished['result']))
    expected_fold = 0xffffffffffffffff
    for i in range(0, (64 << 20) // 8, 512):
        expected_fold ^= (0x9e3779b97f4a7c15 * (i + 1)) & (2 ** 64 - 1)
    c.require(tag == 0x534c4f5431 and 0x48000000 <= address and address + size <= 0x79000000 and not address & 0x1fffff
              and size == 64 << 20 and fold == expected_fold,
              'slot 1 memory result %#x at %#x, %#x bytes, fold %#x' % (tag, address, size, fold))
    c = run_case('memory-in-slot-1-end-faults', slot1_elf, scenario(usb_ready_ms=usb_delay_ms), heap_input(1), '4G')
    c.failed_with('APPLICATION', 0xe24)
    c.require(int(c.failure['value'], 16) == address + size, 'the byte after the slot 1 memory faults at %s, expected %#x' % (c.failure['value'], address + size))

    # 1 GiB: level-1 slot 2, mapped for its application alone; the byte after it is a kernel block.
    c = run_case('memory-in-upper', upper_elf, scenario(usb_ready_ms=usb_delay_ms, limit_ms=60000), heap_input(0), '4G')
    c.clean()
    tag, address, size, fold = struct.unpack('<4Q', bytes.fromhex(c.finished['result']))
    expected_fold = 0xffffffffffffffff
    for i in range(0, (1 << 30) // 8, 512):
        expected_fold ^= (0x9e3779b97f4a7c15 * (i + 1)) & (2 ** 64 - 1)
    c.require(tag == 0x534c4f5431 and address >= 0x80000000 and not address & 0x3fffffff and size == 1 << 30 and fold == expected_fold,
              'upper memory result %#x at %#x, %#x bytes, fold %#x' % (tag, address, size, fold))
    c = run_case('memory-in-upper-end-faults', upper_elf, scenario(usb_ready_ms=usb_delay_ms, limit_ms=60000), heap_input(1), '4G')
    c.failed_with('APPLICATION', 0xe24)
    c.require(int(c.failure['value'], 16) == address + size,
              'the byte after the upper memory faults at %s, expected %#x' % (c.failure['value'], address + size))

    # The main stack's virtual span starts above installed DRAM and leaves its first page unmapped.
    c = run_case('main-stack-overflow-hits-guard', slot1_elf, scenario(usb_ready_ms=usb_delay_ms), heap_input(2), '4G')
    c.failed_with('APPLICATION', 0xe24)
    guard = int(c.failure['value'], 16)
    guard_base = host.memory_layout.record()['upper_area'][1]
    c.require(guard_base <= guard < guard_base + 4096, 'FAR %#x is outside the stack guard page' % guard)
    c = run_case('main-stack-exceeds-one-block', slot1_elf, scenario(usb_ready_ms=usb_delay_ms), heap_input(4), '4G')
    c.clean()
    c = run_case('main-stack-exceeds-free-memory', slot1_elf, scenario(usb_ready_ms=usb_delay_ms), heap_input(5), '4G')
    c.require(c.status == 2 and c.failure is not None and c.failure['group'] == 'BOARD' and
              int(c.failure['value'], 16) == 0x200c, 'admission did not report stack backing exhaustion')

    # A task that the application creates in its init hook, which the OS calls before the scheduler where no task creates
    # anything, runs in the application's space: it stores to the main task's ledger stack and to a region, and the main
    # task reads both. The child carries the main task's tag.
    c = run_case('init-hook-task-shares-space', slot1_elf, scenario(usb_ready_ms=usb_delay_ms), heap_input(3), '4G')
    c.clean()
    tag, stack_word, region_word, child_tag, service_tag = struct.unpack('<5Q', bytes.fromhex(c.finished['result']))
    c.require(tag == 0x534c4f5433 and stack_word == 0x1111222233334444 and region_word == 0x5555666677778888 and child_tag != 0,
              'init-hook task result %#x stack %#x region %#x tag %#x' % (tag, stack_word, region_word, child_tag))
    # An OS task that the hook starts through os_task_create_static(NULL, ...) stays out of the space.
    c.require(service_tag == 0, 'the OS service task started in the init hook took the application tag %#x' % service_tag)
    # A task that the hook creates by a direct FreeRTOS call has no space to take: the OS fails the session at the creation, with
    # the detail 0x7a1, instead of running the task in the kernel's table.
    c = run_case('init-hook-direct-creation-refused', slot1_direct_elf, scenario(usb_ready_ms=usb_delay_ms), heap_input(3), '4G')
    # The hook runs during application startup, so the session ends in the startup panic, with the record the creation made.
    c.require('FAILURE-RECORD group=APPLICATION detail=0x7a1' in c.output and 'PANIC board application startup' in c.output,
              'the direct creation in the init hook was not refused with detail 0x7a1: %s' % c.output[-400:])

    # Memory while the application runs: zeroed after an earlier owner wrote it, usable from a worker core, 1 GiB at once,
    # and only memory the call returned can be given back.
    c = run_case('memory-acquire-release', memory_elf, scenario(usb_ready_ms=usb_delay_ms, limit_ms=60000), heap_input(0), '4G')
    c.clean()
    tag, first, second, nonzero, worker, gib, refusals, gpu = struct.unpack('<6QqQ', bytes.fromhex(c.finished['result']))
    c.require(tag == 0x4d454d4f5259 and first and second and not (first | second | gib) & 0x1fffff,
              'memory result %#x, bases %#x %#x %#x' % (tag, first, second, gib))
    c.require(nonzero == 0, '%d words of the second acquire were not zero' % nonzero)
    c.require(worker == 0, 'the worker task\'s acquire and release returned %d' % worker)
    # Second release, the input region, an address inside an extent: not owned (3); no bytes, write-only access: invalid (1).
    c.require(refusals == 0x0101030303, 'refusals %#x' % refusals)
    # GPU memory that no queue leases is given back; uncached memory takes CPU and GPU write and reads back what the CPU
    # wrote; write-back memory refuses CPU and GPU write together (invalid, 1).
    c.require(gpu == 0x0100000000, 'GPU memory word %#x' % gpu)
    c = run_case('memory-released-faults', memory_elf, scenario(usb_ready_ms=usb_delay_ms, limit_ms=60000), heap_input(1), '4G')
    c.failed_with('APPLICATION', 0xe24)
    c.require(not int(c.failure['value'], 16) & 0x1fffff, 'the released memory faulted at %s' % c.failure['value'])
    c = run_case('memory-read-only-write-faults', memory_elf, scenario(usb_ready_ms=usb_delay_ms, limit_ms=60000), heap_input(2), '4G')
    c.failed_with('APPLICATION', 0xe24)
    c.require(not int(c.failure['value'], 16) & 0x1fffff, 'the read-only memory faulted at %s' % c.failure['value'])

    # The transport becomes ready between the main task's liveness test and its wait: the wake-up finds no waiter, and the
    # task must still start, not sleep to the session deadline.
    c = run_case('usb-ready-between-test-and-wait', usb_race_elf, scenario(usb_ready_ms=60000, limit_ms=4000))
    c.clean()
    c.require(c.main is not None and c.main['live'] == '1' and int(c.main['t_us']) < 2_000_000,
              'the application did not start after the transport became ready between its test and its wait')
    c.require(c.finished is not None and c.finished['status'] == '1', 'the application did not finish')

    # The invalidation task of the scheduler soak (apps/os/tlbi-issuer.c): one wake per period on core 5, at the EL1 the TLBI needs,
    # an invalidation at each wake in the forms 1 to 3 and none in the control (form 0).
    for (form, period), elf in tlbi_elfs.items():
        c = run_case('tlbi-issuer-form-%d-period-%d' % (form, period), elf, scenario(usb_ready_ms=usb_delay_ms), bytes(4096))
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
                     struct.pack('<Q', mode) + bytes(4088))
        c.clean()
        tag, result, e = struct.unpack('<3Q', bytes.fromhex(c.finished['result']))
        c.require(tag == 0x57414b45 and result == 1 and e < 500000,
                  '%s between the test and the wait ended the call after %d us with result %d' % (what, e, result))

    # The OS gives the main task its usb-ready and live-state notifications while the main task sleeps in the deadline
    # wait and in ss_host_recv: each ends at its own condition (the deadline; the timeout), not at the OS's notification.
    c = run_case('os-notifications-do-not-end-waits', notify_elf, scenario(usb_ready_ms=usb_delay_ms), bytes(4096))
    c.clean()
    tag, wait, e1, recv, e2 = struct.unpack('<5q', bytes.fromhex(c.finished['result']))
    c.require(wait == 1 and e1 >= 30000, 'the deadline wait ended with status %d after %d us, expected expiry after 30000 us' % (wait, e1))
    c.require(recv == 0 and e2 >= 30000, 'ss_host_recv returned %d after %d us, expected the timeout (0) after 30000 us' % (recv, e2))
    # Index 0 belongs to the application: its own give during an OS wait, and during a deadline wait, is still there afterwards.
    c = run_case('application-give-survives-os-wait', notify_elf, scenario(usb_ready_ms=usb_delay_ms), struct.pack('<Q', 1) + bytes(4088))
    c.clean()
    tag, recv, e, take = struct.unpack('<4q', bytes.fromhex(c.finished['result']))
    c.require(recv == 0 and e >= 30000 and take == 1,
              'ss_host_recv returned %d after %d us and the application find %d notifications at index 0; expected the timeout and its own give' % (recv, e, take))
    c = run_case('application-give-does-not-end-deadline-wait', notify_elf, scenario(usb_ready_ms=usb_delay_ms), struct.pack('<Q', 2) + bytes(4088))
    c.clean()
    tag, wait, e, take = struct.unpack('<4q', bytes.fromhex(c.finished['result']))
    c.require(wait == 1 and e >= 30000 and take == 1,
              'the deadline wait ended with status %d after %d us, take %d; expected expiry after 30000 us and the give still pending' % (wait, e, take))
    # A device hint ends the deadline wait early; nothing of it may end the application's next wait on index 0.
    c = run_case('deadline-hint-leaves-index-0-alone', notify_elf, scenario(usb_ready_ms=usb_delay_ms), struct.pack('<Q', 3) + bytes(4088))
    c.clean()
    tag, wait, e, take, e3 = struct.unpack('<5q', bytes.fromhex(c.finished['result']))
    c.require(wait == 0 and e < 20000, 'the hint did not end the deadline wait early: status %d after %d us' % (wait, e))
    c.require(take == 0 and e3 >= 38000, 'the next wait on index 0 ended after %d us with %d notifications; expected the 40 ms timeout' % (e3, take))

    # 12. The storage-write application through ss_storage_enable on the write-capable owner (apps/os/sd_owner.c), over a RAM-disk
    # card that holds the real card's 395 backup sectors at their sector numbers and the runner's bounds blob. The software path
    # (owner start, mailbox, blob copy, parse, verify against the backup hash) must succeed; the native register binding is the one
    # step this board cannot model (platform/qemu-os/sd_hw.c), so the case stops at it and says so. A corrupted backup sector must
    # be refused at the verify stage, which also shows that the diagnostic names it.
    backup_dir = CACHE / 'sd-backup'
    backup = (backup_dir / 'backup-395-sectors.bin').read_bytes()
    # The recorded blob is version 2 (no card identity). Re-encode its ranges and backup hash with the current encoder
    # (tools/storage_bounds.py encode_input, version 3). The QEMU card cannot report a CID, so a fixed one is written; the CID
    # comparison happens at the native register binding, which this board does not model.
    sb = load('storage_bounds_encoder', ROOT / 'tools/storage_bounds.py')
    old = (backup_dir / 'bounds-input.bin').read_bytes()
    assert old[:8] == b'SSBW0002', 'the recorded bounds blob changed format'
    n_write, n_backup = struct.unpack_from('<II', old, 8)
    pairs = [struct.unpack_from('<QQ', old, 48 + 16 * k) for k in range(n_write + n_backup)]
    blob = sb.encode_input(pairs[:n_write], pairs[n_write:], old[16:48].hex(), '00112233445566778899aabbccddeeff')
    storage_host = load('storage_write_host', ROOT / 'apps/storage-write-test/host.py')

    def card_image(corrupt=None):
        disk = bytearray(65536 * 512)
        for at in range(0, len(backup), 520):
            sector = struct.unpack_from('<Q', backup, at)[0]
            disk[sector * 512:(sector + 1) * 512] = backup[at + 8:at + 520]
        if corrupt is not None:
            disk[corrupt * 512 + 100] ^= 1
        return bytes(disk)

    def decode_result(c):
        chunks = sorted((int(l['offset']), l['hex']) for l in lines(c.output, 'APP-RESULT'))
        c.require(chunks and [o for o, _ in chunks] == list(range(0, 512, 96)), 'the 512-byte result was not printed whole')
        return storage_host.decode(bytes.fromhex(''.join(h for _, h in chunks)))
    mode4 = storage_host.mode_input(4)
    c = run_case('storage-write-enable', storage_write_elf, scenario(usb_ready_ms=usb_delay_ms), [blob, mode4], MEMORY,
                 [(RAMDISK_ADDRESS, card_image())])
    c.clean()
    c.require(c.finished is not None, 'the application did not finish')
    d = decode_result(c)
    c.require(d['status'] == 0 and d['au_sectors'] == 8192, 'enable did not succeed: status %d, diagnostic %s' % (d['status'], [d['diag%d' % i] for i in range(4)]))
    # The SD owner is created by the OS start list and opens the card for the application's first storage call, made from a
    # task that has an address space: the owner is an OS task and must carry no application tag, so that it runs in the
    # kernel's space (include/os_space.h). The main task, by contrast, is tagged.
    c = run_case('storage-write-owner-in-kernel-space', storage_write_space_elf, scenario(usb_ready_ms=usb_delay_ms), [blob, mode4], '4G',
                 [(RAMDISK_ADDRESS, card_image())])
    c.clean()
    d = decode_result(c)
    c.require(d['status'] == 0 and d['au_sectors'] == 8192, 'enable did not succeed with an address space: status %d' % d['status'])
    space = lines(c.output, 'TASK-SPACE')
    c.require(len(space) == 1 and space[0].get('main') == '1' and space[0].get('sdowner') == '0' and space[0].get('sdentry') == '0',
              'the application main task must be tagged and the SD owner untagged, and in the kernel\'s table at its first instruction: %s' % (space,))
    c.require(space[0].get('sdowner_cores') == '1' and space[0].get('thermal_cores') == '1',
              'the SD owner or the thermal service runs outside the service core: %s' % (space,))
    # The same image built with the service mask spread over cores 0 to 4 (docs/designs/service-placement.md, stage 2), which
    # leaves core 5 to the application: both services take that mask, and enable succeeds.
    c = run_case('storage-write-services-spread', storage_write_spread_elf, scenario(usb_ready_ms=usb_delay_ms), [blob, mode4], '4G',
                 [(RAMDISK_ADDRESS, card_image())])
    c.clean()
    d = decode_result(c)
    c.require(d['status'] == 0 and d['au_sectors'] == 8192, 'enable did not succeed with the services spread: status %d' % d['status'])
    space = lines(c.output, 'TASK-SPACE')
    c.require(len(space) == 1 and space[0].get('sdowner_cores') == '31' and space[0].get('thermal_cores') == '31',
              'the SD owner or the thermal service does not take the spread service mask: %s' % (space,))
    # The QEMU board's placement leaves the SD owner on core 0, so a second run moves it and the thermal service to cores 1 to
    # 4 at the board's start: both then work away from core 0, where the OS image routes their interrupts.
    c = run_case('storage-write-services-off-core-0', storage_write_spread_elf, scenario(usb_ready_ms=usb_delay_ms, fault=14),
                 [blob, mode4], '4G', [(RAMDISK_ADDRESS, card_image())])
    c.clean()
    d = decode_result(c)
    c.require(d['status'] == 0 and d['au_sectors'] == 8192, 'enable did not succeed with the services off core 0: status %d' % d['status'])
    space = lines(c.output, 'TASK-SPACE')
    served = int(space[0].get('sdowner_served', '0')) if len(space) == 1 else 0
    c.require(space[0].get('thermal_cores') == '30' and served and not served & 1,
              'the SD owner or the thermal service did not run off core 0: %s' % (space,))
    # A hint on the application's default notification index during the owner's open (a USB-change event, as application.c sends
    # them) must not end the wait: enable succeeds. The host check's mutant of the wait (checks/event-sd.py) is the control.
    stray = scenario(usb_ready_ms=usb_delay_ms, fault=10)
    c = run_case('storage-write-enable-stray-notification', storage_write_elf, stray, [blob, mode4], MEMORY, [(RAMDISK_ADDRESS, card_image())])
    c.clean()
    d = decode_result(c)
    c.require(d['status'] == 0 and d['au_sectors'] == 8192, 'a stray notification ended the owner wait: status %d, diagnostic %s' % (d['status'], [d['diag%d' % i] for i in range(4)]))
    # A retained platform register lock (what a failed controller transaction leaves): the thermal service cannot read its sensors
    # and, after the five seconds without a reading, ends the session as CRITICAL for lack of a reading, with the stale marker and
    # the channel in the record (nothing in the SD path is at fault in this record).
    c = run_case('storage-write-lock-retained', storage_write_elf, scenario(usb_ready_ms=usb_delay_ms, fault=11, limit_ms=14000),
                 [blob, mode4], MEMORY, [(RAMDISK_ADDRESS, card_image())])
    c.failed_with('THERMAL')
    word = int(c.failure['value'], 16)
    c.require(word >> 31 == 1 and word >> 30 & 1, 'the stop record %#x does not mark a channel lost for lack of a reading' % word)
    # A failed clock provider ends the thermal owner's liveness: the record names the term (bit 2) and not a reading.
    c = run_case('storage-write-clocks-failed', storage_write_elf, scenario(usb_ready_ms=usb_delay_ms, fault=12, limit_ms=8000),
                 [blob, mode4], MEMORY, [(RAMDISK_ADDRESS, card_image())])
    c.failed_with('THERMAL')
    word = int(c.failure['value'], 16)
    c.require(word >> 29 == 1 and word >> 2 & 1, 'the stop record %#x does not name the failed clock provider' % word)
    # A failed open leaves its stage as the first failure record, so a later thermal or watchdog stop cannot hide it.
    c = run_case('storage-write-open-fails', storage_write_elf, scenario(usb_ready_ms=usb_delay_ms, fault=13), [blob, mode4], MEMORY,
                 [(RAMDISK_ADDRESS, card_image())])
    c.require(c.failure is not None and c.failure['group'] == 'APPLICATION', 'a failed SD open left no application failure record')
    word = int(c.failure['value'], 16)
    # A failed identification (stage 7) has its own layout (apps/os/sd_owner.c diag_word): bit 31, the platform stage in 11:8 and the
    # result in 14:12 (detail 0x0903: stage 9, result 3), no ENTER_1V8 observation and no PF bank fields (the QEMU card has none).
    c.require(word == 1 << 31 | 9 << 8 | 3 << 12, 'the record %#x does not carry stage 7 with platform stage 9 and result 3' % word)
    # The read-back modes open the card for reading and verify no bounds: a card whose backup sectors have changed (every session changes them) opens.
    c = run_case('storage-write-open-read-backup-changed', storage_write_elf, scenario(usb_ready_ms=usb_delay_ms), [blob, storage_host.mode_input(6)], MEMORY,
                 [(RAMDISK_ADDRESS, card_image(corrupt=32770))])
    c.clean()
    d = decode_result(c)
    c.require(d['status'] == 0 and d['au_sectors'] == 8192, 'the read-only open did not succeed on a card with changed backup sectors: status %d' % d['status'])
    c = run_case('storage-write-enable-backup-changed', storage_write_elf, scenario(usb_ready_ms=usb_delay_ms), [blob, mode4], MEMORY,
                 [(RAMDISK_ADDRESS, card_image(corrupt=32770))])
    c.clean()
    d = decode_result(c)
    c.require(d['status'] == 1 and d['diag0'] == 23 and d['diag3'] == 395,
              'a changed backup sector was not refused at the verify stage: status %d, diagnostic %s' % (d['status'], [d['diag%d' % i] for i in range(4)]))

    # Declared real-time cores: placement masks, spread service-mask exclusion, EL0 registry reading and refusal of core 0.
    def decode_rt_result(c):
        chunks = sorted((int(l['offset']), l['hex']) for l in lines(c.output, 'APP-RESULT'))
        c.require(chunks, 'rt-cores result was not printed')
        raw = bytes.fromhex(''.join(h for _, h in chunks))
        c.require(len(raw) == 18 * 8, 'unexpected rt-cores result length %d' % len(raw))
        return struct.unpack('<18Q', raw)

    c = run_case('rt-cores-declared', rt_declared_elf, scenario(usb_ready_ms=usb_delay_ms), [], '4G')
    c.clean()
    words = decode_rt_result(c)
    c.require(words == (0x5254434f52455331, 0xc2, 0x3c, 0x3c, 0x3c, 1, 0xc2, 0xc3, 0x3c, 4, 12, 0x1e,
                        4900, 7200, 3800, 6400, 19400, 20600),
              'rt-cores-declared reported unexpected state: %s' % (words,))
    space = lines(c.output, 'TASK-SPACE')
    c.require(len(space) == 1 and space[0].get('thermal_cores') == '1',
              'rt-cores-declared thermal_cores unexpected: %s' % (space,))

    c = run_case('rt-cores-declared-spread', rt_spread_elf, scenario(usb_ready_ms=usb_delay_ms), [], '4G')
    c.clean()
    words = decode_rt_result(c)
    c.require(words == (0x5254434f52455331, 0xc2, 0x20, 0x20, 0x20, 1, 0xc2, 0xdf, 0x20, 4, 12, 0x1e,
                        4900, 7200, 3800, 6400, 19400, 20600),
              'rt-cores-declared-spread reported unexpected state: %s' % (words,))
    space = lines(c.output, 'TASK-SPACE')
    c.require(len(space) == 1 and space[0].get('thermal_cores') == '29',
              'rt-cores-declared-spread did not exclude declared RT core 1 from service mask (0x1f & ~0x02 = 29): %s' % (space,))

    c = run_case('rt-cores-undeclared', rt_undeclared_elf, scenario(usb_ready_ms=usb_delay_ms), [], '4G')
    c.clean()
    words = decode_rt_result(c)
    c.require(words == (0x5254434f52455331, 0x00, 0xfe, 0x3e, 0x3e, 0, 0, 0, 0xfe, 0, 16, 0,
                        0, 0, 0, 0, 30000, 244800),
              'rt-cores-undeclared reported unexpected state: %s' % (words,))

    c = run_case('rt-cores-invalid', rt_invalid_elf, scenario(usb_ready_ms=usb_delay_ms), [], '4G')
    c.require(c.main is None and c.finished is None and c.status != 0,
              'invalid ss_rt_cores containing core 0 was not refused before application entry: status %d' % c.status)

    elapsed = time.monotonic() - started
    summary = {'large_region_switch_cost': switch_cost, 'passed': True, 'physical_access': False, 'seconds': round(elapsed, 2), 'build_seconds': round(built, 2),
               'qemu_sha256': hashlib.sha256(QEMU.read_bytes()).hexdigest(),
               'images': {p.parent.name: hashlib.sha256(p.read_bytes()).hexdigest()
                          for p in (os_elf, no_usb_elf, control_elf, latency_elf, el0_elf, tls_elf,
                                    prestart_elf, facts_elf)},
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
