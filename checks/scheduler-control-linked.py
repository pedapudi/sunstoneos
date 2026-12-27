#!/usr/bin/env python3
"""Check scheduler behavior in linked FreeRTOS fixtures.

The gate reuses a successful witness for each perturbation point and each
negative case when the guest ELF, QEMU runtime, arguments and check match.
A negative case still compiles and links its current mutation before lookup.
The unperturbed models and wake measurements run fresh because QEMU can
vary its vCPU interleaving even with a fixed instruction-count clock.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
from functools import cache
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import signal
import subprocess
import sys
import threading
import time
from elftools.elf.elffile import ELFFile
import guest_run
import result_cache

if not __debug__:
    raise SystemExit('checks require assertions')

CACHE = Path(os.environ.get('SUNSTONE_CACHE', Path.home() / '.cache/sunstoneos'))
ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [
    ['--build-dir', '{build:scheduler-control-models}', '--output', '{output}', '--positive', '--perturb',
     '--result-cache', '{cache}/gate-results/scheduler-control-linked'],
    ['--build-dir', '{build:scheduler-admission-model}', '--output', '{output}', '--admission'],
]
# Perturbation sweep: kernel/scheduler/perturb.h names the sites. Each point delays one site on every core by a
# number of loop turns; on QEMU's deterministic clock every delay is a different interleaving of the same run.
# A QEMU run is killed after this many host seconds: the multiple of the slowest measured point that tools/gate-slots.json records. The
# runs count instructions (-icount), so the guest result does not depend on the limit; it only ends a run that hangs.
_PERTURB = json.loads((ROOT / 'tools/gate-slots.json').read_text())['perturb']
QEMU_KILL_SECONDS = _PERTURB['kill_multiplier'] * _PERTURB['slowest_point_seconds']
# The wake latency of the yield models is bounded by the critical path of each wake, in instructions (docs/validation.md, "Scheduler QEMU
# models"). The model's wake period is 400 us (checks/scheduler-yield-qemu.c) and the bound is half of it, 200 us; the runs use
# -icount shift=0, one nanosecond per instruction (1000 per microsecond, 16 per tick of the 62.5 MHz counter), so the bound is 200,000
# instructions, the value the old 12,500-tick bound had. The owner of every object in these models is core 0.
INSTRUCTIONS_PER_US = 1000
WAKE_BOUND_US = 200
CRITICAL_PATH_BOUND = WAKE_BOUND_US * INSTRUCTIONS_PER_US
OWNER_CORE = 0
CORES = 8                   # the yield models' marker functions: a wake and a served mark per core, then a drop mark per core
YIELD_MODELS = ('scheduler-yield-qemu', 'scheduler-yield-storm-qemu')
# Extra work on the wake path for the regression case: the word after the sites of kernel/scheduler/perturb.h in the table, which the
# yield models read (checks/scheduler-yield-qemu.c), as this many loop turns before the served mark of every wake on
# WAKE_PATH_REGRESSION_CORE. A turn is 7.4 instructions (6,000 turns added 44,451 to the woken core's count), so 34,000 turns add
# about 252,000, and the woken core's own count crosses the bound without help from the owner's. All eight cores spin, so virtual
# time runs at about eight instructions per core instruction and such a wake spans several wake interrupts; a critical path
# therefore starts at the earliest interrupt mark not yet served (critical_paths). One core is slowed so the run, which ends when
# core 1 has served its wakes, keeps its length. The model's own end-of-run accounting fails at this size.
WAKE_PATH_REGRESSION_TURNS = 34000      # in the table word after the last site (WAKE_PATH_WORD, below)
WAKE_PATH_REGRESSION_CORE = 2
PLUGIN_HEADER = CACHE / 'host/qemu-plugin-10.2.1/qemu-plugin.h'
PLUGIN_HEADER_SHA256 = 'aebc639d01685893a9d71b9ef3afa7ea67e0be6a8959781c4057bd4974d05d4d'
PERTURB_SITES = {'api-entry': 0, 'owner-publish': 1, 'owner-drain': 2, 'control-open': 3, 'object-walk': 4}
# Each model's pass marker and the sites it is swept at. The partitioned models link no event group, so the walk site
# runs only in the objects model.
SCHEDULER_SITES = ('api-entry', 'owner-publish', 'owner-drain', 'control-open')
PERTURB_MODELS = {'scheduler-partitioned-qemu': ('PASS partitioned concurrent:', SCHEDULER_SITES),
                  'scheduler-partitioned-storm-qemu': ('PASS partitioned concurrent:', SCHEDULER_SITES),
                  'scheduler-objects-qemu': ('PASS objects:', ('object-walk',))}
PERTURB_TURNS = (300, 1000, 3000)
WAKE_PATH_WORD = len(PERTURB_SITES)             # derived from the site count, so a new site cannot collide with it
CHECK_INPUTS = ['checks/result_cache.py', 'tools/qemu-critical-path.c', 'tools/qemu-plugin-glib', 'kernel/scheduler', 'patches/freertos-smp-c.patch',
                'patches/freertos-partitioned-api.patch', 'patches/freertos-partitioned-objects.patch',
                'checks/scheduler-partitioned-qemu.c',
                'checks/scheduler-partitioned-qemu-config/FreeRTOSConfig.h',
                'checks/scheduler-precise-qemu.c', 'checks/scheduler-admission-qemu.c',
                'checks/scheduler-idle-timer-qemu.c', 'checks/scheduler-slice-qemu.c', 'checks/scheduler-lend-qemu.c',
                'checks/npu-idle-queue-qemu.c', 'drivers/npu/npu_runtime_queue.c', 'drivers/npu/npu_queue.c',
                'drivers/npu/npu_idle.c', 'runtime/npu_app_queue.c', 'include/npu_runtime_queue.h', 'include/sunstone_deadline.h',
                'include/os_priority_order.h', 'platform/qemu-smp/platform.c', 'patches/freertos-smp-privileged.patch',
                'runtime/deadline.c', 'platform/qemu-smp/deadline.c',
                'checks/scheduler-objects-qemu.c', 'checks/scheduler-yield-qemu.c']


def emulator_key(qemu, env):
    """Identify the executable and its host libraries for the built-in QEMU machine."""
    if not os.access(qemu, os.X_OK):
        return None
    try:
        dependencies = subprocess.run(['ldd', str(qemu)], env=env, text=True, capture_output=True, check=True).stdout
        if 'not found' in dependencies:
            return None
        libraries = sorted(set(re.findall(r'^\s*(?:\S+ => )?(/.*?) \(', dependencies, re.M)))
        return result_cache.checker(qemu, *libraries, __file__, guest_run.__file__, result_cache.__file__,
                                    extra=(sys.version, str(QEMU_KILL_SECONDS)))
    except (OSError, subprocess.CalledProcessError):
        return None


def main():
    # The sites of the table are the enumerators of perturb.h; the yield models' wake-path word follows the last (SS_PERTURB_SITES).
    enumerators = re.search(r'enum ss_kernel_perturb_site \{(.*?)\};', (ROOT / 'kernel/scheduler/perturb.h').read_text(), re.S).group(1)
    assert len(re.findall(r'^\s*SS_PERTURB_(?!SITES)\w+', enumerators, re.M)) == len(PERTURB_SITES), 'PERTURB_SITES differs from perturb.h'
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True,
                        help='configured build with scheduler-partitioned-qemu built')
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--qemu', type=Path, default=Path.home() / '.cache/sunstoneos/host/usr/bin/qemu-system-aarch64')
    parser.add_argument('--case', action='append')
    parser.add_argument('--result-cache', type=Path, help='reuse passing perturbation and negative QEMU results')
    parser.add_argument('--positive', action='store_true', help='run the unmodified linked models first')
    parser.add_argument('--admission', action='store_true', help='run the image-sized task admission model')
    parser.add_argument('--perturb', action='store_true',
                        help='run the linked models at every perturbation site and delay; each must pass')
    parser.add_argument('--jobs', type=int, default=8, help='maximum concurrent model runs in each phase')
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error('--jobs must be positive')
    if args.case and len(set(args.case)) != len(args.case):
        parser.error('each --case needs a distinct output directory, specify each name once')
    build, output = args.build_dir.resolve(), args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, TMPDIR=str(output))
    qemu = args.qemu.resolve()
    runtime_key = emulator_key(qemu, env) if args.result_cache else None
    elf_digest = cache(result_cache.file_digest)

    def model_commands(model):
        """A linked model's C and assembler flags and its link command, from its build directory."""
        target = build / f'CMakeFiles/{model}.dir'
        made = (target / 'flags.make').read_text()
        flags = dict(re.findall(r'^((?:C|ASM)_(?:DEFINES|INCLUDES|FLAGS)) = (.*)$', made, re.M))
        return (shlex.split(' '.join(flags[k] for k in ('C_DEFINES', 'C_INCLUDES', 'C_FLAGS'))),
                shlex.split(' '.join(flags[k] for k in ('ASM_DEFINES', 'ASM_INCLUDES', 'ASM_FLAGS'))),
                shlex.split((target / 'link.txt').read_text()))
    adapter = (ROOT / 'kernel/scheduler/freertos.c').read_text()
    tasks = (build / 'freertos-smp/tasks.c').read_text()
    port = (build / 'freertos-smp/port.c').read_text()
    port_asm = (build / 'freertos-smp/portASM.S').read_text()
    fixture = (ROOT / 'checks/scheduler-partitioned-qemu.c').read_text()
    precise = (ROOT / 'checks/scheduler-precise-qemu.c').read_text()
    runtime = (ROOT / 'runtime/deadline.c').read_text()

    times, times_lock = {}, threading.Lock()      # host seconds of each QEMU run, written to qemu-times.json

    def save_times():
        (output / 'qemu-times.json').write_text(json.dumps(
            {'jobs': args.jobs, 'seconds': times, 'slowest': max(times.values(), default=0)}, indent=1))

    def execute(image, directory, cores=8, perturb=None, plugin=None, passing=None):
        image_digest = elf_digest(image)
        (directory / 'image.sha256').write_text(image_digest + '\n')
        # The fixtures use the ELF loader, GIC, timers and an explicit serial console.
        # Default devices would load external firmware and host configuration.
        command = [str(qemu), '-nodefaults', '-no-user-config', '-serial', 'stdio',
                   '-machine', 'virt,gic-version=3,secure=off,virtualization=off',
                   '-accel', 'tcg,thread=single', '-icount', 'shift=0,sleep=off', '-cpu', 'cortex-a76',
                   '-smp', str(cores), '-m', '128M', '-nographic', '-monitor', 'none',
                   '-semihosting-config', 'enable=on,target=native', '-device', 'loader,file=<image>,cpu-num=0',
                   '-device', 'loader,addr=0x47ff0000,data=0,data-len=4']
        # Word 0 at 0x47ff0040 selects the delaying cores (zero: all); word 1 + site holds that site's turns.
        table = [0] * (2 + len(PERTURB_SITES))          # cores, one word per site, then the yield models' wake-path word
        if perturb:
            table[1 + perturb[0]] = perturb[1]
            if len(perturb) > 2:
                table[0] = perturb[2]               # the cores that delay, one bit each
        for index, word in enumerate(table):
            command += ['-device', f'loader,addr=0x{0x47ff0040 + 4 * index:x},data={word},data-len=4']
        identity = None
        log_path = directory / 'qemu.log'
        if runtime_key and passing is not None:
            assert plugin is None, 'plugin inputs must be identified to cache a plugin run'
            identity = result_cache.key(runtime_key, image_digest, json.dumps(command))
            prior = result_cache.read(args.result_cache, identity)
            if prior and type(prior.get('status')) is int and isinstance(prior.get('log'), str):
                status, log = prior['status'], prior['log']
                if passing(status, log):
                    log_path.write_text(log)
                    (directory / 'result-cache.json').write_text(json.dumps({'key': identity}, indent=2) + '\n')
                    return status, log
        command[command.index('loader,file=<image>,cpu-num=0')] = f'loader,file={image},cpu-num=0'
        if plugin:
            command += ['-plugin', plugin]

        def launch():
            process = subprocess.Popen(command, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                       text=True, start_new_session=True)
            started = time.monotonic()
            try:
                stdout, stderr = process.communicate(timeout=QEMU_KILL_SECONDS)
                with times_lock:
                    times[directory.name] = round(time.monotonic() - started, 2)
            except subprocess.TimeoutExpired:
                os.killpg(process.pid, signal.SIGKILL)
                stdout, stderr = process.communicate()
                (directory / 'qemu.log').write_text(stdout + stderr + '\nQEMU timed out\n')
                if image.parent != directory:
                    shutil.copy2(image, directory / 'failed.elf')
                raise subprocess.TimeoutExpired(command, QEMU_KILL_SECONDS)
            return process, stdout, stderr

        # A guest that fails in its boot stage is run again (checks/guest_run.py, until_booted).
        process, stdout, stderr = guest_run.until_booted(launch, lambda result: result[1] + result[2])
        log = stdout + stderr
        status = process.returncode
        log_path.write_text(log)
        if status and image.parent != directory:
            shutil.copy2(image, directory / 'failed.elf')
        if identity and passing(status, log):
            result_cache.write(args.result_cache, identity, {'status': status, 'log': log})
        return status, log

    def build_plugin():
        """tools/qemu-critical-path.c against the unmodified QEMU 10.2.1 plugin header."""
        if hashlib.sha256(PLUGIN_HEADER.read_bytes()).hexdigest() != PLUGIN_HEADER_SHA256:
            raise SystemExit(f'{PLUGIN_HEADER}: not the QEMU 10.2.1 plugin header')
        library = output / 'qemu-critical-path.so'
        subprocess.run(['clang-21', '-shared', '-fPIC', '-O2', '-fvisibility=hidden', '-Wall', '-Werror',
                        '-I', str(PLUGIN_HEADER.parent), '-I', str(ROOT / 'tools/qemu-plugin-glib'),
                        str(ROOT / 'tools/qemu-critical-path.c'), '-o', str(library)], check=True)
        return library

    def critical_paths(trace):
        """The critical path of every ordinary wake in a plugin trace: the owner's instructions plus the victim's own instructions
        outside the spin function, between the wake interrupt and the served task. Both are counted outside the spin function.
        A wake interrupt that arrives before the previous one is served does not restart the path: the earlier wake still waits
        for the served mark, so its path, the longer, is the one recorded. A drop mark (ymark_drop_N, after the sixteen wake and served
        marks) ends a wake whose served task the model does not measure, one that carried an injected interrupt exit, without a path.
        Returns (path, core, victim's own instructions)."""
        paths, wake = [], {}
        for text in trace.read_text().splitlines():
            fields = text.split()
            if fields[0] != 'M':
                continue
            offset, executing = int(fields[1], 16), int(fields[2])
            total, spin = [int(v) for v in fields[3:11]], [int(v) for v in fields[11:19]]
            drop = offset >= 16 * CORES
            core = (offset - 16 * CORES) // 8 if drop else offset // 16
            # Each marker is called on the core it names. The plugin reads the executing core from the guest (TPIDR_EL1), because the
            # vcpu argument of QEMU 10.2.1's block callback names the vCPU that translated the block; a marker credited to another core
            # means the attribution is wrong and every count after it is too.
            assert executing == core, ('marker of core', core, 'ran on core', executing)
            if drop:
                wake.pop(core, None)
            elif offset % 16 == 0:
                wake.setdefault(core, (total, spin))
            elif core in wake:
                (t0, s0), (t1, s1) = wake.pop(core), (total, spin)
                work = lambda c: (t1[c] - s1[c]) - (t0[c] - s0[c])
                paths.append((work(OWNER_CORE) + work(core), core, work(core)))
        return paths

    def yield_critical_path(name, directory, plugin, perturb=None, must_pass=True):
        """Run one yield model under the plugin; returns (worst critical path, its core, wakes, the woken core's own part)."""
        directory.mkdir(exist_ok=True)
        image = build / (name + '.elf')
        with ELFFile(image.open('rb')) as elf:
            symbols = {sym.name: (sym['st_value'], sym['st_size']) for sym in elf.get_section_by_name('.symtab').iter_symbols()}
        low, high = symbols['ymark_isr_0'][0], symbols['ymark_drop_7'][0] + 8
        spin_low, spin_size = symbols['busy_task']
        trace = directory / 'critical-path.txt'
        status, log = execute(image, directory, 8, perturb,
                              f'{plugin},lo={low:x},hi={high:x},spin={spin_low:x}-{spin_low + spin_size:x},out={trace}')
        assert not must_pass or (status == 0 and 'PASS yield:' in log and 'FAIL' not in log), (name, directory / 'qemu.log')
        paths = critical_paths(trace)
        assert len(paths) > 300, (name, 'too few paired wakes', len(paths))
        worst = max(paths)
        (directory / 'critical-path.json').write_text(json.dumps(
            {'bound_instructions': CRITICAL_PATH_BOUND, 'wakes': len(paths), 'worst': worst[0], 'worst_core': worst[1],
             'worst_victim': worst[2]}, indent=1))
        return worst[0], worst[1], len(paths), worst[2]

    if args.admission:
        status, log = execute(build / 'scheduler-admission-qemu.elf', output, 8)
        assert status == 0 and 'PASS task admission:' in log and 'FAIL' not in log, output / 'qemu.log'
        print('PASS linked model: scheduler-admission-qemu', flush=True)
        return

    if args.positive:
        plugin = build_plugin()

        # The models run side by side in the sweep's pool. Running alone never fixed their interleaving: a model's vCPU order
        # can differ from run to run either way, which is why each runs fresh, and every assertion must hold for any order.
        # Side by side on 2026-12-13 the eight took 33 s against 86 s one after another, with the same verdicts and
        # critical paths (only scheduler-partitioned-qemu's counters differed; the docstring says interleaving varies between runs).
        def positive(model):
            name, marker, cores = model
            directory = output / name
            directory.mkdir(exist_ok=True)
            if name in YIELD_MODELS:
                worst, core, wakes, _ = yield_critical_path(name, directory, plugin)
                assert worst <= CRITICAL_PATH_BOUND, (name, 'critical path', worst, 'instructions on core', core, 'exceeds', CRITICAL_PATH_BOUND)
                return f'PASS linked model: {name} (critical path {worst} instructions of {CRITICAL_PATH_BOUND}, core {core}, {wakes} wakes)'
            status, log = execute(build / (name + '.elf'), directory, cores)
            assert status == 0 and marker in log and 'FAIL' not in log, (name, directory / 'qemu.log')
            return 'PASS linked model: ' + name

        def wake_regression():
            # The bound must still catch a regression: extra work on the wake path, with every other input equal, crosses it. The model may
            # also fail its own accounting at this size; the critical path of the wakes it did serve is what is asserted.
            directory = output / 'yield-wake-path-regression'
            worst, core, wakes, victim = yield_critical_path(
                'scheduler-yield-qemu', directory, plugin,
                (WAKE_PATH_WORD, WAKE_PATH_REGRESSION_TURNS, 1 << WAKE_PATH_REGRESSION_CORE), must_pass=False)
            # The crossing must come from the slowed wake itself: on the slowed core, with that core's own instructions above the bound.
            assert core == WAKE_PATH_REGRESSION_CORE and victim > CRITICAL_PATH_BOUND, (
                'the wake-path regression did not cross the bound on its own core', worst, core, victim, CRITICAL_PATH_BOUND)
            print(f'PASS wake-path regression: {WAKE_PATH_REGRESSION_TURNS} extra turns on core {core} give a critical path of {worst} '
                  f'instructions, {victim} of them on that core, above {CRITICAL_PATH_BOUND}', flush=True)

        with ThreadPoolExecutor(max_workers=args.jobs) as pool:
            verdicts = pool.map(positive, (
                    ('scheduler-partitioned-qemu', 'PASS partitioned concurrent:', 8),
                    ('scheduler-partitioned-storm-qemu', 'PASS partitioned concurrent:', 8),
                    ('scheduler-objects-qemu', 'PASS objects:', 8),
                    ('scheduler-yield-qemu', 'PASS yield:', 8),
                    ('scheduler-yield-storm-qemu', 'PASS yield:', 8),
                    ('scheduler-partitioned-heap-qemu', 'PASS partitioned heap lifecycle:', 2),
                    ('scheduler-precise-qemu', 'PASS precise deadlines:', 8),
                    ('scheduler-idle-timer-qemu', 'PASS idle timer:', 2),
                    ('scheduler-slice-qemu', 'PASS slice:', 2),
                    ('scheduler-lend-qemu', 'PASS lend:', 2)))
            wake = pool.submit(wake_regression)
            for verdict in verdicts:
                print(verdict, flush=True)
            wake.result()

    if args.perturb:
        points = [(model, site, turns) for model, (_, sites) in PERTURB_MODELS.items()
                  for site in sites for turns in PERTURB_TURNS]

        def perturbed(point):
            model, site, turns = point
            directory = output / f'perturb-{model}-{site}-{turns}'
            directory.mkdir(exist_ok=True)

            def passing(status, log):
                return status == 0 and PERTURB_MODELS[model][0] in log and 'FAIL' not in log

            try:
                status, log = execute(build / (model + '.elf'), directory, 8, (PERTURB_SITES[site], turns),
                                      passing=passing)
            except guest_run.Inconclusive:
                raise                                   # a kill twice, or a boot-stage failure: the host, not the model
            except AssertionError:
                return point, 'QEMU timed out'
            if passing(status, log):
                return point, None
            failed = re.search(r'FAIL [^\s]+', log)
            return point, failed.group(0) if failed else f'status {status}'

        with ThreadPoolExecutor(max_workers=args.jobs) as pool:
            results = list(pool.map(perturbed, points))
        for (model, site, turns), failure in results:
            print(f'{"PASS" if failure is None else "FAIL"} perturbed linked model: {model} {site} {turns} turns'
                  + ('' if failure is None else f' ({failure})'), flush=True)
        save_times()
        assert all(failure is None for _, failure in results), 'perturbed linked models failed'

    def line(text, needle):
        matches = list(re.finditer(r'^' + re.escape(needle), text, re.M))
        assert len(matches) == 1, needle
        begin = matches[0].start()
        end = text.index(';', begin) if needle.lstrip().startswith('configASSERT(') else begin
        return text[:end].count('\n') + 1

    def failure(file, number):
        return f'{file}:0x{number:016x}'

    cases = {
        'boot-info-owner-values': ('adapter',
            [('    bool boot = !xSchedulerRunning;', '    bool boot = false;')],
            failure('checks/scheduler-partitioned-qemu.c', line(fixture,
                '        configASSERT(info.uxCurrentPriority == uxTaskPriorityGet(boot_tasks[id]));'))),
        'boot-info-owner-state': ('adapter',
            [('    if (!xSchedulerRunning) {\n        struct ss_control_state desired;\n        ss_control_snapshot(&ssKernelControl, s->ready.slot, &desired);\n        return desired.dead ? SS_K_DEAD : desired.suspended ? SS_K_SUSPENDED : SS_K_READY;\n    }\n', '')],
            failure('checks/scheduler-partitioned-qemu.c', line(fixture,
                '        configASSERT(info.eCurrentState == (id == 3 ? eDeleted : id == 1 ? eSuspended : eReady));'))),
        # Reschedule bands (kernel/scheduler/bands.h): each old design fails the fixture's bands_verify.
        # A band-1 task that an idle core may run waits for the busy core's band unless the held publication reaches that core
        # through SGI 0, where idle pull moves it.
        'held-publication-relay': ('adapter',
            [('        ssKernelSGI(NULL, owner);\n}\n#endif\n/* Object publications retain',
              '        (void)owner;\n}\n#endif\n/* Object publications retain')],
            failure('checks/scheduler-partitioned-qemu.c', line(fixture,
                '    configASSERT(band_pull_stranded == 0 && band_pull_on_home == 0 && band_pinned_early == 0);'))),
        'band-publication-sgi0': ('adapter',
            [('vInterruptCore(ss_band(priority), (uint8_t)cpu);', 'vInterruptCore(0, (uint8_t)cpu);')],
            failure('checks/scheduler-partitioned-qemu.c', line(fixture,
                '    configASSERT(__atomic_load_n(&qemu_smp_sgis[BAND_CORE][3], __ATOMIC_RELAXED) > sgi3);'))),
        'band-strict-mask': ('adapter',
            [('portSET_OPEN_MASK(c, ss_band_mask(priority));',
              'portSET_OPEN_MASK(c, ss_band(priority) <= 1u ? 0xffu : SS_BAND_SGI_PRIORITY(ss_band(priority)));')],
            # A held same-band publication stalls the earlier withholding phase (its receiver and home blocker are
            # both band 2) or, past it, the band-3 preemption.
            (failure('checks/scheduler-partitioned-qemu.c', line(fixture,
                '        configASSERT(withholding_completed == i + 1);')),
             failure('checks/scheduler-partitioned-qemu.c', line(fixture,
                '    configASSERT(__atomic_load_n(&band_top_ran, __ATOMIC_ACQUIRE));')))),
        'band-stale-restore': ('asm',
            [('B.LS 61f\nportLOAD_OPEN_MASK X0, X1\n61:', 'B.LS 61f\n61:')],
            failure('checks/scheduler-partitioned-qemu.c', line(fixture,
                '    configASSERT(__atomic_load_n(&band_top_stale, __ATOMIC_RELAXED) == BAND_OPEN_READBACK);'))),
        'band-restore-opens-all': ('asm',
            [('LDR X1, [ X0, # portOPEN_MASK_OFFSET ] /* The band mask; X0 = &xPortCoreStates[core] */\n   EOR X1, X1, # 0xff', 'MOV X1, #255')],
            failure('checks/scheduler-partitioned-qemu.c', line(fixture,
                '    configASSERT(__atomic_load_n(&band_high_samples, __ATOMIC_RELAXED) && !__atomic_load_n(&band_high_other, __ATOMIC_RELAXED));'))),
        'gate-admission-acquiring': ('adapter',
            [('if (gate != SS_GATE_ACQUIRING && gate != SS_GATE_HELD) return irq;',
              'if (true && gate != SS_GATE_HELD) return irq;')],
            failure('checks/scheduler-partitioned-qemu.c', line(fixture,
                '    configASSERT(admission_waiting == kind);'))),
        'gate-admission-held': ('adapter',
            [('if (gate != SS_GATE_ACQUIRING && gate != SS_GATE_HELD) return irq;',
              'if (gate != SS_GATE_ACQUIRING && true) return irq;')],
            failure('freertos.c', line(adapter, '    configASSERT(gate != SS_GATE_HELD &&'))),
        'gate-admission-delay': ('tasks',
            [('traceENTER_vTaskDelay( xTicksToDelay );\nUBaseType_t irq = ssKernelTaskMask();',
              'traceENTER_vTaskDelay( xTicksToDelay );\nUBaseType_t irq = portSET_INTERRUPT_MASK();')],
            failure('checks/scheduler-partitioned-qemu.c', line(fixture,
                '    configASSERT(admission_waiting == kind);'))),
        'gate-admission-notification': ('adapter',
            [('    configASSERT(index < configTASK_NOTIFICATION_ARRAY_ENTRIES);\n    UBaseType_t irq = ssKernelTaskMask();',
              '    configASSERT(index < configTASK_NOTIFICATION_ARRAY_ENTRIES);\n    UBaseType_t irq = portSET_INTERRUPT_MASK();')],
            failure('freertos.c', line(adapter, '    configASSERT(gate != SS_GATE_HELD &&'))),
        'gate-admission-object-suspend': ('adapter',
            [('__attribute__((noinline)) void ssKernelObjectSuspendOn(const void *object)\n{\n    UBaseType_t irq = ssKernelTaskMask();',
              '__attribute__((noinline)) void ssKernelObjectSuspendOn(const void *object)\n{\n    UBaseType_t irq = portSET_INTERRUPT_MASK();')],
            failure('checks/scheduler-partitioned-qemu.c', line(fixture,
                '            configASSERT(admission_waiting == kind && admission_completed < kind);'))),
        'gate-inherited-mask': ('adapter',
            [('if (cpu->preempt || ssKernelHolds(cpu) || irq <= portMAX_API_PRIORITY_MASK) return irq;',
              'if (cpu->preempt || ssKernelHolds(cpu)) return irq;')],
            failure('checks/scheduler-partitioned-qemu.c', line(fixture,
                '    configASSERT(irq > portMAX_API_PRIORITY_MASK);'))),
        'local-holder-block': ('fixture',
            [('        xTaskNotifyGive(controller);\n        configASSERT(ulTaskNotifyTake(pdTRUE, portMAX_DELAY) == 1);',
              '        xTaskNotifyGive(controller);\n        configASSERT(ulTaskNotifyTake(pdTRUE, portMAX_DELAY) == 1); vTaskDelay(1);')],
            failure('freertos.c', line(adapter, '    configASSERT(gate != SS_GATE_HELD &&'))),
        'delay-abort-isolation': ('adapter',
            [('if (trace_ready && s->wait_kind == SS_K_EVENT) t->ucDelayAborted = pdTRUE;',
              'if (true) t->ucDelayAborted = pdTRUE;')],
            failure('checks/scheduler-partitioned-qemu.c', line(fixture,
                '    configASSERT(!ss_kernel_test_delay_aborted());'))),
        'yield-held-object': ('adapter',
            [('bool defer = cpu->preempt || ssKernelHolds(cpu);', 'bool defer = false;')],
            failure('freertos.c', line(adapter,
                '    configASSERT(irq <= portMAX_API_PRIORITY_MASK && cpu->o_critical == 1 && cpu->preempt == 1);'))),
        'deferred-voluntary-yield': ('adapter',
            [('return ssKernelCPUs[ssKernelCPUId()].explicit_yield;', 'return false;')],
            failure('checks/scheduler-partitioned-qemu.c', line(fixture,
                '    configASSERT(deferred_peer_ran == 1);'))),
        'automatic-tail-preemption-disable': ('adapter',
            [('bool voluntary = cpu->explicit_yield;', 'bool voluntary = cpu->yield_tail;')],
            failure('checks/scheduler-partitioned-qemu.c', line(fixture,
                '    configASSERT(deferred_peer_ran == 0);'))),
        # The SGI handler requests a switch, as the global FreeRTOS scheduler's port did.
        'empty-sgi': ('port', [('         * interrupt requests no switch. */\n',
                                '         * interrupt requests no switch. */\n'
                                '        xPortCoreStates[ portGET_CORE_ID_FROM_ISR() ].ullPortYieldRequired = pdTRUE;\n')],
            failure('checks/scheduler-partitioned-qemu.c', line(fixture,
                '        configASSERT(__atomic_load_n(&switches[0], __ATOMIC_ACQUIRE) == before);'))),
        'freeze-after-mark': ('adapter',
            [('if (cpu->preempt || (!mandatory && ssKernelCheckpoint(&ssKernelControl, c))) {',
              'if (cpu->preempt || ssKernelCheckpoint(&ssKernelControl, c)) {')],
            # Two detections of one defect: the selection hook sees the early acknowledgement, or the yield
            # returns without a selection and the suspending task finds itself not running. Which comes first
            # depends on the image layout's interleaving.
            (failure('checks/scheduler-partitioned-qemu.c', line(fixture,
                '        configASSERT(mandatory && ss_kernel_test_freeze_unacked(cpu));')),
             failure('freertos.c', line(adapter,
                '        configASSERT(atomic_load_explicit(&s->execution, memory_order_acquire) == SS_K_RUNNING);')))),
        'freeze-after-remote': ('adapter',
            [('if (cpu->preempt || (!mandatory && ssKernelCheckpoint(&ssKernelControl, c))) {',
              'if (!direct && (cpu->preempt || ssKernelCheckpoint(&ssKernelControl, c))) {')],
            failure('checks/scheduler-partitioned-qemu.c', line(fixture,
                '        configASSERT(mandatory && ss_kernel_test_freeze_unacked(cpu));'))),
        'drain-during-freeze': ('adapter',
            [('unsigned gate = atomic_load_explicit(&ssKernelControl.gate_phase, memory_order_acquire);\n    if (xSchedulerRunning && (gate == SS_GATE_ACQUIRING || gate == SS_GATE_HELD)) {',
              'unsigned gate = atomic_load_explicit(&ssKernelControl.gate_phase, memory_order_acquire);\n    if (false && (gate == SS_GATE_ACQUIRING || gate == SS_GATE_HELD)) {')],
            failure('freertos.c', line(adapter,
                '    configASSERT(ssKernelTasks[slot].ready.priority == priority);'))),
        'freeze-after-block': ('adapter',
            [('if (!cpu->direct_suspend && !ssKernelNeedsFrame(cpu) && !cpu->preempt &&',
              'if (!cpu->direct_suspend && !false && !cpu->preempt &&')],
            failure('checks/scheduler-partitioned-qemu.c', line(fixture,
                '        configASSERT(mandatory && ss_kernel_test_freeze_unacked(cpu));'))),
        'stale-abort': ('adapter',
            [('if (s->generation == state->abort_wait_generation &&\n            atomic_load_explicit(&s->execution, memory_order_acquire) == SS_K_BLOCKED)',
              'if (/* old: accept a later wait */ true &&\n            atomic_load_explicit(&s->execution, memory_order_acquire) == SS_K_BLOCKED)')],
            failure('checks/scheduler-partitioned-qemu.c', line(fixture,
                '    __atomic_store_n(&abort_phase, 2, __ATOMIC_RELEASE);') + 1)),
        'shielded-repair': ('adapter',
            [('if (ssKernelCPUs[c].object_repair[slot / 64] & bit) return false;',
              'if (ssKernelCPUs[c].object_repair[slot / 64] & bit) return true;')],
            failure('freertos.c', line(adapter, '        configASSERT(!orphan);'))),
        'incoming-during-detach': ('adapter',
            [('!s->ready.queued && !s->detach_pending &&', '!s->ready.queued && true &&')],
            failure('checks/scheduler-partitioned-qemu.c', line(fixture,
                '        configASSERT(!queued);'))),
        'ineligible-adoption': ('adapter',
            [('(!ssKernelControlPending(c) ? ((s->ready.affinity & cpu->run.cpu_mask) != 0) :\n         ((atomic_load_explicit(&ssKernelControl.slot[s->ready.slot].affinity, memory_order_acquire) & (UINT64_C(1) << c)) != 0))', 'true'),
             ('s->detach_pending = !eligible;', 's->detach_pending = false;'),
             ('if (!eligible && s->ready.queued) configASSERT(ss_owner_remove(&cpu->run, &s->ready));',
              'if (false && s->ready.queued) configASSERT(ss_owner_remove(&cpu->run, &s->ready));')],
            failure('checks/scheduler-partitioned-qemu.c', line(fixture,
                '        configASSERT(!queued && cpu == 3);'))),
        'automatic-queue-preemption-disable': ('adapter',
            [('if (yield && ((TCB_t *)ssKernelCPUs[owner].run.current->context)->xPreemptionDisable)',
              'if (false)')],
            failure('checks/scheduler-partitioned-qemu.c', line(fixture,
                '            configASSERT(local_wake_ran == 0);'))),
        'enable-preemption-ready-work': ('adapter',
            [('if (enabling_preemption && cpu->run.current == &s->ready && cpu->run.ready_bitmap &&',
              'if (false && cpu->run.current == &s->ready && cpu->run.ready_bitmap &&')],
            failure('checks/scheduler-partitioned-qemu.c', line(fixture,
                '            vTaskPreemptionEnable(NULL);') + 1)),
        'frozen-local-publication': ('adapter',
            [('gate != SS_GATE_ACQUIRING && gate != SS_GATE_HELD)\n            ssKernelInspect',
              'true)\n            ssKernelInspect')],
            failure('checks/scheduler-partitioned-qemu.c', line(fixture,
                '            configASSERT((ss_kernel_test_task_state(local_wake_target) & 257) == 1);'))),
        'held-self-mandatory-frame': ('adapter',
            [('            ssKernelSuspendLocal(cpu, s, flags);',
              '            cpu->reschedule = true;')],
            failure('checks/scheduler-partitioned-qemu.c', line(fixture,
                '    configASSERT(!held_self_returned && xTaskGetCurrentTaskHandleForCore(1) != held_self_target);'))),
        'remote-frame-final-resume': ('adapter',
            [('bool pending_remote = deferred && (suspension & SS_CONTROL_REMOTE_FRAME) &&',
              'bool pending_remote = deferred && live.suspended &&')],
            failure('checks/scheduler-partitioned-qemu.c', line(fixture,
                '    configASSERT((ss_kernel_test_suspension(self) &'))),
        'self-frame-fulfilled-before-mask': ('adapter',
            [('if (!(suspension & (SS_CONTROL_SELF | SS_CONTROL_SELF_FRAME))) {',
              'if (!(suspension & (SS_CONTROL_SELF | SS_CONTROL_SELF_FRAME)) && !(suspension & SS_CONTROL_REMOTE_FRAME)) {')],
            failure('checks/scheduler-partitioned-qemu.c', line(fixture,
                '        configASSERT(shield_self_phase != 6);'))),
        'task-resume-shielded-self': ('adapter',
            [('if (command == SS_K_RESUME && (from_isr || resume_cleanup_self)) {',
              'if (command == SS_K_RESUME && from_isr) {')],
            failure('checks/scheduler-partitioned-qemu.c', line(fixture,
                '    configASSERT(shield_self_phase == 9 || !(ss_kernel_test_suspension(shield_self_target) & SS_CONTROL_SELF));'))),
        'shielded-self-preservation': ('adapter',
            [('guarded.suspended = (suspension & SS_CONTROL_SELF) && state->suspended;',
              'guarded.suspended = false;')],
            failure('checks/scheduler-partitioned-qemu.c', line(fixture,
                '    configASSERT(shield_self_phase == 8);'))),
        'self-delete-gate-admission': ('adapter',
            [('UBaseType_t irq = from_isr ? portSET_INTERRUPT_MASK_FROM_ISR() : ssKernelTaskMask();',
              'UBaseType_t irq = from_isr ? portSET_INTERRUPT_MASK_FROM_ISR() : (command == SS_K_DELETE && handle == current ? portSET_INTERRUPT_MASK() : ssKernelTaskMask());')],
            failure('freertos.c', line(adapter,
                '        configASSERT(gate != SS_GATE_HELD &&'))),
        'self-delete-before-frame-freeze': ('adapter',
            [('atomic_store_explicit(&s->execution, SS_K_DEAD, memory_order_release);',
              '/* old: logical publication alone leaves the current frame valid */')],
            failure('freertos.c', line(adapter,
                '    configASSERT(ssKernelNeedsFrame(&ssKernelCPUs[c]) && !ssKernelCPUs[c].preempt &&'))),
        'recursive-self-delete-shield': ('fixture',
            [('    vTaskDelete(NULL);\n    platform_panic("self deletion returned", 0);',
              '    ss_kernel_test_cleanup_shield(xTaskGetCurrentTaskHandle(), true);\n    vTaskDelete(NULL);\n    platform_panic("self deletion returned", 0);')],
            failure('freertos.c', line(adapter,
                '        configASSERT(!atomic_load_explicit(&s->cleanup_shield, memory_order_acquire));'))),
    }
    # A case of another linked model names it last; the rest run in scheduler-partitioned-qemu.
    cases.update({
        # A timed notification wait's timeout is finished by its expiry (ssKernelExpired), so the woken task takes no
        # second masked section.
        'expiry-skips-finish': ('adapter',
            [('    if (!won) {\n        /* The timeout is finished here', '    if (!won && false) {\n        /* The timeout is finished here')],
            ('FAIL precise own-cpu ', 'FAIL precise own-cpu-resume ', 'FAIL precise expiry-finish ', 'FAIL precise timeout-finish '),
            'scheduler-precise-qemu'),
        # The expiry decides timeout against a notification under the gate: a won wait is the notification's, not a timeout.
        'expiry-overrides-notify': ('adapter',
            [('    if (!won) {\n        /* The timeout is finished here', '    if (true) {\n        /* The timeout is finished here')],
            (failure('freertos.c', line(adapter, '        configASSERT(f.matched && !f.condition);')), 'FAIL precise expiry-won ',
             'FAIL precise timeout-won '), 'scheduler-precise-qemu'),
        # A tick-timeout wait that its expiry finished returns the expiry's result without masking again.
        'timeout-return-masks': ('adapter',
            [('        if (s->notify_finished) {', '        if (false) {')],
            'FAIL precise timeout-finish ', 'scheduler-precise-qemu'),
        # Each blocking wait clears the expiry's flag, so a wait that a notification ends does not return an earlier
        # wait's expiry result.
        'expiry-flag-stale': ('adapter',
            [('        s->notify_finished = false;\n        ssKernelBlock(ticks, true, SS_K_NOTIFICATION);',
              '        ssKernelBlock(ticks, true, SS_K_NOTIFICATION);')],
            'FAIL precise command ', 'scheduler-precise-qemu'),
        # A precise wait on CPUs 1-7 is ended by its own CPU's timer: CPU0 is not asked to serve it.
        'own-wait-published': ('runtime',
            [('    if(!own)publish(s);', '    publish(s);')],
            ('FAIL precise own-cpu ', 'FAIL precise own-cpu-cpu0-sgi ', 'FAIL precise own-cpu-cntv '), 'scheduler-precise-qemu'),
        # The end of an own-CPU wait takes no lock or mask: the slot is the waiting task's alone.
        'own-end-locks': ('runtime',
            [('        __atomic_store_n(&s->woken_us,until,__ATOMIC_RELAXED);\n',
              '        taskENTER_CRITICAL();taskEXIT_CRITICAL();__atomic_store_n(&s->woken_us,until,__ATOMIC_RELAXED);\n')],
            'FAIL precise own-cpu-resume ', 'scheduler-precise-qemu'),
        # CPU0 used to enter WFI without checking the actual timer against a published deadline.
        'idle-unarmed-deadline': ('adapter',
            [('    const uint64_t compare = pending ? UINT64_MAX : ssKernelTimerSync(0, cpu);',
              '    const uint64_t compare = UINT64_MAX;')],
            ('FAIL idle timer: WFI reached with the published deadline unarmed',
             'FAIL idle timer: WFI reached with an overdue wait'), 'scheduler-idle-timer-qemu'),
        # Selection used to skip deadline expiry, forcing a mandatory-frame path onto idle + SGI 0.
        'mandatory-frame-due-deadline': ('adapter',
            [('    if (cpu->deadline_count) {\n        SS_SERVICE_TRACE_BEGIN;\n        ss_deadline_expire',
              '    if (!cpu->selecting && cpu->deadline_count) {\n        SS_SERVICE_TRACE_BEGIN;\n        ss_deadline_expire')],
            'FAIL idle timer: mandatory-frame due deadline took extra exception', 'scheduler-idle-timer-qemu'),
        # Trusting cpu->timer_armed without checking CNTP_CTL_EL0/CNTP_CVAL_EL0 leaves desynced hardware unarmed.
        'desync-cache-before-wfi': ('adapter',
            [('    const uint64_t compare = ssKernelLocalCompareWithEpoch(cpu, epoch);\n    uint64_t control;',
              '    const uint64_t compare = ssKernelLocalCompareWithEpoch(cpu, epoch);\n    if (compare == cpu->timer_armed) return compare;\n    uint64_t control;')],
            'FAIL idle timer: WFI reached with the published deadline unarmed', 'scheduler-idle-timer-qemu'),
        # Secondary CPUs enter EL0 passive idle WFI and need hardware-verified timer repair on selection too.
        'desync-cache-secondary-wfi': ('adapter',
            [('    const uint64_t compare = ssKernelLocalCompareWithEpoch(cpu, epoch);\n    uint64_t control;',
              '    const uint64_t compare = ssKernelLocalCompareWithEpoch(cpu, epoch);\n    if (c && compare == cpu->timer_armed) return compare;\n    uint64_t control;')],
            'FAIL idle timer: CPU1 desynchronized timer not repaired before WFI', 'scheduler-idle-timer-qemu'),
        # Switching to idle must select the hardware-verified path, not the non-idle cached path.
        'idle-switch-skips-verify': ('adapter',
            [('    /* Verify hardware before entering idle; non-idle switches use the cached path. */\n    ssKernelTimerFinish(c, cpu, idle);',
              '    /* Verify hardware before entering idle; non-idle switches use the cached path. */\n    ssKernelTimerFinish(c, cpu, false);')],
            'FAIL idle timer: CPU1 desynchronized timer not repaired before WFI', 'scheduler-idle-timer-qemu'),
        # A deadline migrated onto a CPU selecting idle is adopted in a non-switching SGI exit that must sync CNTP.
        'remote-deadline-during-idle-select': ('adapter',
            [('            ssKernelTimerFinish(c, cpu, idle);',
              '            /* old: non-switching IRQ exit did not sync CNTP */')],
            'FAIL idle timer: remote deadline published during idle selection did not wake', 'scheduler-idle-timer-qemu'),
        # Active idle must yield on any ready priority or reschedule before entering WFI.
        'active-idle-service-wake': ('adapter',
            [('    bool yield = cpu->run.ready_bitmap != 0 || cpu->reschedule;\n    bool pending = yield;',
              '    bool yield = false;\n    bool pending = ss_owner_ready(&cpu->run, tskIDLE_PRIORITY)->head != NULL;'),
             ('    struct ssKernelCPU *cpu = &ssKernelCPUs[ssKernelCPUId()];\n    bool ready = cpu->run.ready_bitmap != 0 || cpu->reschedule;',
              '    bool ready = ss_owner_ready(&ssKernelCPUs[ssKernelCPUId()].run, tskIDLE_PRIORITY)->head != NULL;')],
            'FAIL idle timer: WFI reached with a runnable task after idle control drain', 'scheduler-idle-timer-qemu'),
        # A slice that the tick found due ends in the service pass even when the tick has already asked for a reschedule, as
        # CPU0 with its periodic tick does: an equal-priority task made ready by that tick's interrupt otherwise waits for
        # the running task to block.
        'slice-expiry-after-tick': ('adapter',
            [('    if (__builtin_expect(cpu->slice_active, 0))\n        ssKernelServiceSliceExpired(cpu);\n    uint64_t next;',
              '    uint64_t next;'),
             ('        SS_SERVICE_TRACE_END(c, 4);\n    }\n',
              '        SS_SERVICE_TRACE_END(c, 4);\n        if (__builtin_expect(cpu->slice_active, 0))\n            ssKernelServiceSliceExpired(cpu);\n    }\n')],
            'FAIL slice: the waiter did not run after a release from the tick', 'scheduler-slice-qemu'),
    })

    def negative(name):
        kind, changes, expected, *named = cases[name]
        model = named[0] if named else 'scheduler-partitioned-qemu'
        compile_flags, asm_flags, link = model_commands(model)
        directory = output / name
        directory.mkdir(exist_ok=True)
        code = {'adapter': adapter, 'port': port, 'asm': port_asm, 'tasks': tasks, 'runtime': runtime,
                'fixture': precise if model == 'scheduler-precise-qemu' else fixture}[kind]
        for before, after in changes:
            assert code.count(before) == 1, (name, before)
            code = code.replace(before, after)
        source = directory / {'adapter': 'freertos.c', 'port': 'port.c', 'asm': 'portASM.S',
                              'tasks': 'tasks.c', 'fixture': 'fixture.c', 'runtime': 'deadline.c'}[kind]
        source.write_text(code)
        if kind == 'adapter':
            unit = directory / 'tasks.c'
            # The quoted include resolves to the mutated freertos.c beside this copy.
            assert tasks.count('#include "freertos.c"') == 1
            unit.write_text(tasks)
            original_object = f'CMakeFiles/{model}.dir/freertos-smp/tasks.c.obj'
        elif kind == 'tasks':
            unit = source
            original_object = f'CMakeFiles/{model}.dir/freertos-smp/tasks.c.obj'
        elif kind == 'fixture':
            unit = source
            original_object = f'CMakeFiles/{model}.dir/checks/{model}.c.obj'
        elif kind == 'runtime':
            unit = source
            original_object = f'CMakeFiles/{model}.dir/runtime/deadline.c.obj'
        elif kind == 'asm':
            unit = source
            original_object = f'CMakeFiles/{model}.dir/freertos-smp/portASM.S.obj'
        else:
            unit = source
            original_object = f'CMakeFiles/{model}.dir/freertos-smp/port.c.obj'
        obj, elf = directory / 'changed.o', directory / 'negative.elf'
        command = [link[0], '--target=aarch64-none-elf', *(asm_flags if kind == 'asm' else compile_flags),
                   *(['-mgeneral-regs-only'] if kind in ('adapter', 'tasks') else []),
                   f'-ffile-prefix-map={directory}=mutation', '-c', str(unit), '-o', str(obj)]
        compiled = subprocess.run(command, cwd=build, env=env, text=True, capture_output=True)
        (directory / 'compile.log').write_text(compiled.stdout + compiled.stderr)
        assert compiled.returncode == 0, (name, 'compile.log')
        command = [str(obj) if arg == original_object else
                   '-Wl,-Map,' + str(directory / 'negative.map') if arg.startswith('-Wl,-Map,') else arg
                   for arg in link]
        command[command.index('-o') + 1] = str(elf)
        linked = subprocess.run(command, cwd=build, env=env, text=True, capture_output=True)
        (directory / 'link.log').write_text(linked.stdout + linked.stderr)
        assert linked.returncode == 0, (name, 'link.log')
        expected = (expected,) if isinstance(expected, str) else expected

        def passing(status, log):
            return status > 0 and any(site in log for site in expected)

        status, log = execute(elf, directory, 2 if model in ('scheduler-idle-timer-qemu', 'scheduler-slice-qemu') else 8, passing=passing)
        seen = [site for site in expected if site in log]
        assert passing(status, log), (name, expected, directory / 'qemu.log')
        return f'PASS linked old-behavior negative: {name} ({seen[0]})'

    # Each case compiles, links and runs in its own directory. Report in
    # declaration order so the logs remain comparable across worker counts.
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        for verdict in pool.map(negative, args.case or cases):
            print(verdict, flush=True)
    save_times()


if __name__ == '__main__':
    main()
