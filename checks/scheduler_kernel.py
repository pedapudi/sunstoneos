"""The patched kernel of an SMP image, for a check that compiles an image without CMake."""
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
GATE_WAIVED = 'library | no entry point; cpu-pmu-smp.py and memory-architecture-smp.py call it'


def scheduler_kernel(freertos, work, port_asm, tasks=None):
    """Prepare the kernel of an SMP image as cmake/scheduler-partitioned.cmake does (sunstone_scheduler_partitioned_prepare
    and _bind), for a check that compiles an image without CMake. The SMP port has no other kernel: its tick and interrupt
    exit call the owner scheduler. port_asm is the patched portASM.S, which gains the owner exit in place; tasks is the
    kernel's task source after freertos-smp-tasks.patch (prepared here when None). Returns the kernel sources, the include
    directories that must precede the kernel's own, the image's compiler flags (LSE atomics; CPUs 1-7 arm their own
    timers, as _bind selects for an image without its own PPI 30 use; the 64-byte per-core current-task entries that
    cmake/current-tcb.cmake defines for every unit of an image) and the kernel sources' own flags."""
    freertos, work = Path(freertos), Path(work)
    include = work / 'include'
    include.mkdir(parents=True, exist_ok=True)

    def patch(output, source, name, directory=None):
        command = ['patch', '--fuzz=0', '--no-backup-if-mismatch', '--reject-file=-']
        command += ['-d', str(directory), '-p0', '-i', str(ROOT / 'patches' / name)] if directory else \
            ['-o', str(output), str(source), str(ROOT / 'patches' / name)]
        done = subprocess.run(command, capture_output=True, text=True)
        assert done.returncode == 0, 'patch failed: %s\n%s%s' % (name, done.stdout, done.stderr)

    for header in (freertos / 'include').glob('*.h'):
        (include / header.name).write_bytes(header.read_bytes())
    patch(include / 'FreeRTOS.h', freertos / 'include/FreeRTOS.h', 'freertos-partitioned-layout.patch')
    if tasks is None:
        tasks = work / 'tasks-smp.c'
        patch(tasks, freertos / 'tasks.c', 'freertos-smp-tasks.patch')
    patch(work / 'tasks-layout.c', tasks, 'freertos-partitioned-tasks.patch')
    patch(work / 'tasks.c', work / 'tasks-layout.c', 'freertos-partitioned-api.patch')
    owner = work / 'portASM-owner.S'
    patch(owner, port_asm, 'freertos-partitioned-port-asm.patch')
    Path(port_asm).write_bytes(owner.read_bytes())
    for name in ('queue', 'event_groups', 'stream_buffer', 'timers'):
        (work / (name + '.c')).write_bytes((freertos / (name + '.c')).read_bytes())
    patch(None, None, 'freertos-partitioned-objects.patch', directory=work)
    sources = [work / (name + '.c') for name in ('tasks', 'queue', 'event_groups', 'stream_buffer', 'timers')]
    sources += [ROOT / 'kernel/scheduler' / (name + '.c') for name in
                ('owner', 'notification', 'deadline', 'freertos_registry', 'freertos_control')]
    return (sources, [include, ROOT / 'kernel/scheduler'], ['-march=armv8.1-a+lse', '-DSUNSTONE_LOCAL_TIMERS=1', '-DportCURRENT_TCB_SHIFT=6'],
            ['-mgeneral-regs-only', '-Wno-unused-function', '-Wno-unused-variable', '-Wno-unused-const-variable'])
