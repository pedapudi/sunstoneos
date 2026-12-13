#!/usr/bin/env python3
"""Run actual SD owner waits with FreeRTOS notifications and precise deadlines."""
import argparse
import importlib.util
import json
import re
from pathlib import Path
import subprocess
import sys
import host_rtos
from harness import environment

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['apps/os/sd_owner.c', 'apps/os/large_sd.c', 'apps/os/large_load.c',
                'drivers/storage/a733_mmc_platform.c', 'runtime/deadline.c',
                'include/sunstone_notify.h', 'apps/os/main.patch', 'apps/board/main.c', 'cmake/patch.cmake', 'apps/os/image-tables.c',
                'checks/event-sd.c', 'checks/event-sd.py', 'checks/os-quiesce-storage.py', 'apps/os/sd_hw.h',
                'apps/os/services.c', 'apps/os/application.c', 'apps/os/os-services.h', 'drivers/storage/a733_storage_bounds.c',
                'include/a733_storage_bounds.h']


def function(source, name):
    spec = importlib.util.spec_from_file_location('sd_owner_extract', ROOT/'checks/os-quiesce-storage.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.function(source, name)


def short_readiness_context(patch):
    """Drop two trailing context lines from the hunk that publishes PMIC readiness.

    The mutant is derived from the current hunk, so later edits to the patch
    cannot turn it into a copy of the production patch."""
    lines = patch.split('\n')
    anchor = lines.index('         else if(ready<0){')
    header = max(i for i in range(anchor) if lines[i].startswith('@@ '))
    end = next((i for i in range(anchor + 1, len(lines)) if not lines[i].startswith(' ')), len(lines))
    assert end - anchor - 1 >= 2, 'readiness hunk lacks two trailing context lines'
    match = re.fullmatch(r'@@ -(\d+),(\d+) \+(\d+),(\d+) @@(.*)', lines[header])
    lines[header] = '@@ -%s,%d +%s,%d @@%s' % (match[1], int(match[2]) - 2, match[3], int(match[4]) - 2, match[5])
    del lines[end - 2:end]
    mutant = '\n'.join(lines)
    assert mutant != patch
    return mutant


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--case', action='append', choices=('production', 'idle-mutant', 'ready-mutant', 'route', 'platform', 'register', 'async', 'idle', 'patch', 'stats', 'concurrent', 'progress', 'bounds'))
    args = parser.parse_args()
    selected=set(args.case or ('production','idle-mutant','ready-mutant','route','platform','register','patch','stats','concurrent','progress','bounds'))
    args.output.mkdir(parents=True, exist_ok=True)
    owner = (ROOT/'apps/os/sd_owner.c').read_text()
    native = (ROOT/'apps/os/large_sd.c').read_text()
    waits = '\n'.join(function(native, name) for name in ('read_sleep_until','os_sd_pmic_ready', 'read_pmic_ready', 'read_wait_until', 'read_drive','ss_storage_owner_stats'))
    # The interrupt-to-loader wake timing that read_sleep_until and ss_storage_owner_stats use, as large_sd.c declares it;
    # the host has no generic timer, so the counter reads the deadline clock at 24 ticks per microsecond.
    a = native.index('static _Atomic uint64_t irq_notified_ticks;')
    timing = native[a:native.index('static int read_sleep_until', a)]
    counter = '__asm__ volatile("isb\\n mrs %0, cntvct_el0" : "=r"(value) :: "memory");'
    assert timing.count(counter) == 1, 'the loader no longer reads the generic counter'
    waits = timing.replace(counter, 'value = sunstone_deadline_now_us() * 24u;') + waits
    entry = function(owner, 'owner_main')
    entry = entry.replace('__asm__ volatile("mrs %0, ttbr0_el1" : "=r"(ttbr));', 'ttbr=0;')
    tag = 'entry_tagged = xTaskGetApplicationTaskTag(NULL) != NULL;'
    assert entry.count(tag) == 1, 'owner_main no longer records its task tag'
    entry = entry.replace(tag, 'entry_tagged = 0;')    # the host kernel has no application task tags
    platform_source=(ROOT/'drivers/storage/a733_mmc_platform.c').read_text()
    # The storage states and the event-group bit that tasks waiting for the open wait for, as sd_owner.c declares them.
    a = owner.index('enum { SD_UNOPENED')
    states = owner[a:owner.index(';', a) + 1]
    a = owner.index('#define READY_BIT')
    group = owner[a:owner.index('static EventGroupHandle_t ready_group;', a)] + 'static EventGroupHandle_t ready_group;'
    def line(source, start):
        a = source.index(start)
        return source[a:source.index('\n', a)]
    hw_header = (ROOT/'apps/os/sd_hw.h').read_text()
    # The bounds and the terms of their derivation, as sd_hw.h defines them.
    terms = hw_header[hw_header.index('#define OS_SD_PAUSE_US'):hw_header.index('struct os_sd_hw {')]
    declared = '\n'.join([terms, line(owner, 'static _Atomic(TaskHandle_t) main_waiting;'),
                          line(owner, 'static _Atomic(struct request *) main_request;'),
                          line(owner, 'static atomic_int loader_done;')])
    # The request kinds and the request, as sd_owner.c defines them (the harness's owner serves these).
    a = owner.index('enum kind {')
    request = owner[a:owner.index('\n};', owner.index('struct request {', a)) + 3] + '\n'
    (args.output/'event-sd-request.h').write_text(request)
    kinds = {name.strip(): i for i, name in enumerate(owner[owner.index('{', a) + 1:owner.index('}', a)].split(','))}
    # The enable's count: the backup sectors of the blob (drivers/storage/a733_storage_bounds.c).
    bounds_source = (ROOT/'drivers/storage/a733_storage_bounds.c').read_text()
    backups = '\n'.join([line((ROOT/'include/a733_storage_bounds.h').read_text(), '#define A733_BOUNDS_MAGIC '),
                         line(bounds_source, '#define HEADER')] +
                        [function(bounds_source, n) for n in ('le64', 'le32', 'a733_storage_bounds_backup_sectors')])
    # The main task's OS wait, from apps/os/application.c; the harness supplies its state.
    application = (ROOT/'apps/os/application.c').read_text()
    os_wait = application[application.index('struct os_waiter {'):application.index('static atomic_uint main_wake_pending;')] + '\n'.join(function(application, n) for n in ('os_application_main_task', 'os_notify_waiter', 'os_wake', 'os_application_wake_task',
                         'os_wait_begin', 'os_wait_end', 'application_wait_event',
                         'call_unless', 'application_wait_until_unless', 'os_application_wait_unless'))
    production = (states+'\n'+group+'\n'+declared+'\n'+os_wait+'\n'+function(platform_source,'controller')+'\n'+waits+'\n'+
                  function(owner,'owner_open_allowed')+'\n'+function(owner,'publish_ready')+'\n'+
                  function(owner,'open_card')+'\n'+entry+'\n'+
                  '\n'.join(function(owner,n) for n in ('is_write','bound_from_now','os_sd_write_progress','main_wait','open_published','main_request_done'))+'\n'+
                  function(owner,'wait_ready')+'\n'+function(owner,'start')+'\n'+
                  function(owner,'proxy_poll')+'\n'+function(owner,'finish')+'\n'+backups+'\n'+
                  function(owner,'request_bound_us')+'\n'+function(owner,'wait_request')+'\n'+function(owner,'post')+'\n'+function(owner,'os_large_device_close')+'\n'+
                  # The application's calls, refused in an image that links the storage service (its weak start entry).
                  line(owner,'extern int os_storage_start(void)')+'\n'+
                  '\n'.join(function(owner,n) for n in ('writes_enable','reads_open','ss_storage_enable','ss_storage_open_read'))+'\n')
    (args.output/'event-sd-production.h').write_text(production)
    sources = ['checks/event-sd.c', 'runtime/deadline.c']
    exe = host_rtos.build(args.output/'current', sources, 'event-sd', includes=[args.output], flags=['-Wno-unused-function'],defines=['SUNXI_MMC_READ_ONLY=1'])
    logs = []
    for case in (*range(9), 19) if 'production' in selected else ():
        run = subprocess.run([str(exe), str(case)], capture_output=True, text=True, env=environment(), timeout=30)
        (args.output/f'case-{case}.log').write_text(run.stdout+run.stderr)
        assert not run.returncode, (case, run.stdout, run.stderr)
        logs.append(run.stdout.strip())
    waited = 'xEventGroupWaitBits(ready_group, READY_BIT, pdFALSE, pdTRUE, ticks)'
    assert production.count(waited) == 1, 'wait_ready no longer waits for the ready bit'
    sleep = 'ulTaskNotifyTake(pdTRUE, portMAX_DELAY);'
    assert production.count(sleep) == 1, 'owner_main no longer has its one request wait'
    # (name, text, case): each mutant must fail its case.
    idle = [
        # A finite wait in both phases: the owner wakes 20 times a second after the open.
        ('idle-tick-poll', production.replace(sleep, 'ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(50));'), '0'),
        # A finite wait before the open only: the owner wakes 20 times a second in an image whose storage is never used.
        ('pre-open-poll', production.replace(sleep, 'ulTaskNotifyTake(pdTRUE, open ? portMAX_DELAY : pdMS_TO_TICKS(50));'), '0'),
    ]
    # The wait ends at the first notification on the caller's index, as the fourth board submission's wait did.
    ready = [('ready-ends-at-any-hint', production.replace(waited, 'ulTaskNotifyTakeIndexed(WAIT_INDEX, pdTRUE, ticks)'), '2')]
    mutants = {}
    for group_name, entries in (('idle-mutant', idle), ('ready-mutant', ready)):
      for name, text, case in entries:
        if group_name not in selected:
            continue
        assert text != production, name
        directory = args.output/name
        directory.mkdir(exist_ok=True)
        (directory/'event-sd-production.h').write_text(text)
        mutated = host_rtos.build(directory, sources, 'event-sd', includes=[directory, args.output], flags=['-Wno-unused-function'],defines=['SUNXI_MMC_READ_ONLY=1'])
        mutants[name] = text
        run = subprocess.run([str(mutated), case], capture_output=True, text=True, env=environment(), timeout=30)
        (directory/'result.log').write_text(run.stdout+run.stderr)
        assert run.returncode, name
    if 'platform' in selected:
        run=subprocess.run([str(exe),'9'],capture_output=True,text=True,env=environment(),timeout=30)
        (args.output/'case-9.log').write_text(run.stdout+run.stderr)
        assert not run.returncode,run.stdout+run.stderr
        logs.append(run.stdout.strip())
        directory=args.output/'core-batch-poll';directory.mkdir(exist_ok=True)
        text=production.replace('if(sunxi_mmc_wait_hint(&p->core,NULL)!=SUNXI_MMC_WAIT_NONE)break;','')
        (directory/'event-sd-production.h').write_text(text)
        mutant=host_rtos.build(directory,sources,'event-sd',includes=[directory, args.output],flags=['-Wno-unused-function'],defines=['SUNXI_MMC_READ_ONLY=1'])
        run=subprocess.run([str(mutant),'9'],capture_output=True,text=True,env=environment(),timeout=30)
        (directory/'result.log').write_text(run.stdout+run.stderr)
        assert run.returncode,'platform ignores IRQ wait hint'
    if 'register' in selected:
        run=subprocess.run([str(exe),'10'],capture_output=True,text=True,env=environment(),timeout=30)
        (args.output/'case-10.log').write_text(run.stdout+run.stderr)
        assert not run.returncode,run.stdout+run.stderr
        logs.append(run.stdout.strip())
    if 'async' in selected:
        run=subprocess.run([str(exe),'8'],capture_output=True,text=True,env=environment(),timeout=30)
        (args.output/'case-8.log').write_text(run.stdout+run.stderr)
        assert not run.returncode,run.stdout+run.stderr
    if 'idle' in selected:
        run=subprocess.run([str(exe),'0'],capture_output=True,text=True,env=environment(),timeout=30)
        (args.output/'case-0.log').write_text(run.stdout+run.stderr)
        assert not run.returncode,run.stdout+run.stderr
    if 'patch' in selected:
        command=['patch','--dry-run','--fuzz=0','--reject-file=-','--output',str(args.output/'main.c.tmp'),str(ROOT/'apps/board/main.c'),str(ROOT/'apps/os/main.patch')]
        run=subprocess.run(command,capture_output=True,text=True)
        (args.output/'patch.log').write_text(run.stdout+run.stderr)
        assert not run.returncode,run.stdout+run.stderr
        text=short_readiness_context((ROOT/'apps/os/main.patch').read_text())
        mutant=args.output/'short-context.patch';mutant.write_text(text)
        command[-1]=str(mutant)
        run=subprocess.run(command,capture_output=True,text=True)
        (args.output/'patch-mutant.log').write_text(run.stdout+run.stderr)
        assert run.returncode,'short readiness context must fail strict patch application'
    if 'concurrent' in selected:
        # Only the test task and the owner hold deadline slots, so a storage call that still registered its caller would take
        # the owner's slot and the open would fail.
        concurrent = host_rtos.build(args.output/'concurrent', sources, 'event-sd', includes=[args.output], flags=['-Wno-unused-function'],
                                     defines=['SUNXI_MMC_READ_ONLY=1', 'SUNSTONE_DEADLINE_SLOTS=2u'])
        for case in ('12', '13', '14'):          # both start; the open fails; a CPU return refuses the open
            run=subprocess.run([str(concurrent),case],capture_output=True,text=True,env=environment(),timeout=30)
            (args.output/f'case-{case}.log').write_text(run.stdout+run.stderr)
            assert not run.returncode,run.stdout+run.stderr
            logs.append(run.stdout.strip())
        start = function(owner, 'start')
        refused = 'if (!owner_open_allowed()) { publish_ready(-1); return 0; }'
        failed = 'SUNSTONE_CRUMB_HERE());\n        publish_ready(-1);'
        assert production.count(refused) == 1 and production.count(failed) == 1, 'open_card no longer publishes each result'
        # One request struct shared by the kit's calls, as before the requests moved to each caller's stack: the refused
        # caller's assignment overwrites the request in the mailbox, and the owner then answers the refused caller.
        shared = 'static struct request shared_request;\n' + production
        for local, used in (('struct request enable = {.kind = K_ENABLE, .count = backups > UINT32_MAX ? UINT32_MAX : (uint32_t)backups, .source = blob, .bytes = bytes};', 'enable'),
                            ('struct request unit = {.kind = K_UNIT};', 'unit')):
            assert shared.count(local) >= 1, local
            shared = shared.replace(local, 'shared_request = (struct request)' + local[local.index('{'):-1] + ';\n    struct request *const ' + used + '_ = &shared_request;')
        shared = shared.replace('post(&writer_slot, &enable, 1)', 'post(&writer_slot, enable_, 1)').replace(
            'post(&writer_slot, &unit, 1)', 'post(&writer_slot, unit_, 1)').replace('unit_sectors = unit.value;', 'unit_sectors = unit_->value;')
        for name, text, case in (('caller-registers', production.replace(start, start.replace('{', '{\n    if(!sunstone_deadline_register())return 0;', 1)), '12'),
                                 ('shared-static-request', shared, '12'),
                                 # The bit cleared when the open's waiters wake: every later caller waits forever.
                                 ('ready-bit-cleared', production.replace(waited, waited.replace('pdFALSE, pdTRUE', 'pdTRUE, pdTRUE')), '12'),
                                 # The open's failure, or its refusal, leaves its waiting tasks asleep.
                                 ('failure-unpublished', production.replace(failed, 'SUNSTONE_CRUMB_HERE());'), '13'),
                                 ('refusal-unpublished', production.replace(refused, 'if (!owner_open_allowed()) return 0;'), '14')):
            assert text != production, name
            directory = args.output/name
            directory.mkdir(exist_ok=True)
            (directory/'event-sd-production.h').write_text(text)
            mutated = host_rtos.build(directory, sources, 'event-sd', includes=[directory, args.output], flags=['-Wno-unused-function'],
                                      defines=['SUNXI_MMC_READ_ONLY=1', 'SUNSTONE_DEADLINE_SLOTS=2u'])
            run = subprocess.run([str(mutated), case], capture_output=True, text=True, env=environment(), timeout=30)
            (directory/'result.log').write_text(run.stdout+run.stderr)
            assert run.returncode, name
            mutants[name] = text
    # A request-bound case: (mode, kind name, count, loader state); see checks/event-sd.c modes 16 to 18.
    def bound_case(mode, kind, units=0, loader=0):
        return [mode, str(kinds[kind]), str(units), str(loader)]
    long_inside = bound_case('16', 'K_READ')
    if 'progress' in selected:
        # A slow open, a slow request: the main task waits longer than its window.
        for case in (['15'], long_inside, ['20'], ['21']):
            run=subprocess.run([str(exe),*case],capture_output=True,text=True,env=environment(),timeout=60)
            (args.output/f'case-{"-".join(case)}.log').write_text(run.stdout+run.stderr)
            assert not run.returncode,run.stdout+run.stderr
            logs.append(run.stdout.strip())
        # The main task waits as any other caller does, with no OS wait and so no blocked declaration: the supervisor's
        # sample past the progress window finds the application stale.
        main_open = 'if (self == os_application_main_task()) {'
        main_piece = 'if (xTaskGetCurrentTaskHandle() == os_application_main_task()) {\n        atomic_store(&main_request, r);'
        # One OS wait only: the wake at 1.6 s ends it, and the main task then waits for the bit undeclared.
        loop = 'while (!done()) {'
        for name, text, case in (('open-wait-undeclared', production.replace(main_open, 'if (0) {'), ['15']),
                                 ('one-os-wait', production.replace(loop, loop.replace('while', 'if', 1)), ['15']),
                                 ('request-wait-undeclared', production.replace(main_piece, main_piece.replace(
                                     'xTaskGetCurrentTaskHandle() == os_application_main_task()', '0')), long_inside)):
            assert text != production, name
            directory = args.output/name
            directory.mkdir(exist_ok=True)
            (directory/'event-sd-production.h').write_text(text)
            mutated = host_rtos.build(directory, sources, 'event-sd', includes=[directory, args.output], flags=['-Wno-unused-function'],
                                      defines=['SUNXI_MMC_READ_ONLY=1'])
            run = subprocess.run([str(mutated), *case], capture_output=True, text=True, env=environment(), timeout=60)
            (directory/'result.log').write_text(run.stdout+run.stderr)
            assert run.returncode and 'healthy_now' in run.stderr, (name, run.stdout+run.stderr)
            mutants[name] = text
    if 'bounds' in selected:
        # Every kind the main task waits for (the asynchronous read is posted without a wait), and the enable with no
        # backup sector and with two: held 1 us inside its bound, and past it.
        waited = [(k, 0) for k in kinds if k != 'K_ASYNC_READ'] + [('K_ENABLE', 1), ('K_ENABLE', 2), ('K_WRITE', 1), ('K_WRITE', 257), ('K_WRITE_RANGE', 256)]
        cases = [bound_case(m, k, u) for m in ('16', '17') for k, u in waited]
        cases += [bound_case('17', 'K_UNIT', loader=2),            # the loader has released the card: no loader term
                  bound_case('18', 'K_UNIT'), bound_case('18', 'K_WRITE')]   # behind a loader read
        for case in cases:
            run=subprocess.run([str(exe),*case],capture_output=True,text=True,env=environment(),timeout=60)
            (args.output/f'case-{"-".join(case)}.log').write_text(run.stdout+run.stderr)
            assert not run.returncode,(case,run.stdout+run.stderr)
            logs.append(run.stdout.strip())
        table = function(owner, 'request_bound_us')
        lookup = ('uint64_t us = bound[r->kind].fixed_us + (uint64_t)r->count * bound[r->kind].per_unit_us + '
                  '(r->count ? bound[r->kind].first_unit_us : 0);')
        loader_term = 'if (os_large_reads_card() && !atomic_load(&loader_done)) us += OS_SD_BOUND_LOADER_US;'
        assert table.count(lookup) == 1 and table.count(loader_term) == 1, 'request_bound_us changed its form'
        # (name, replacement of the lookup or the loader term, the case it must fail, the sampler that must catch it)
        for name, old, new, case, sampler in (
                # One bound for every kind, the 2.5 s of one write piece after one loader read without recovery.
                ('one-fixed-bound', lookup, '(void)bound; uint64_t us = UINT64_C(2500000);', long_inside, 'healthy_now'),
                # One bound for every kind, the longest: a short request held past its own bound is not caught.
                ('one-longest-bound', lookup, '(void)bound; uint64_t us = OS_SD_BOUND_READ_US;', bound_case('17', 'K_UNIT'), 'stale_now'),
                # The enable bounded without its backup sector re-reads.
                ('enable-without-reads', lookup, 'uint64_t us = bound[r->kind].fixed_us;', bound_case('16', 'K_ENABLE', 2), 'healthy_now'),
                # The enable without the first sector's ladder walk: its progress paths alone are shorter than a failing read.
                ('enable-without-ladder', lookup, 'uint64_t us = bound[r->kind].fixed_us + (uint64_t)r->count * bound[r->kind].per_unit_us;',
                 bound_case('16', 'K_ENABLE', 2), 'healthy_now'),
                # Every unit walks the ladder: the sum of worst paths that the state machine does not allow.
                ('ladder-per-unit', lookup, 'uint64_t us = bound[r->kind].fixed_us + (uint64_t)r->count * (bound[r->kind].per_unit_us + bound[r->kind].first_unit_us + OS_SD_READ_WORST_US);',
                 bound_case('17', 'K_ENABLE', 2), 'stale_now'),
                # A run with no progress path for its pieces.
                ('range-without-progress', 'if (write_until_us)\n', 'if (write_until_us && !limit)\n', ['20'], 'healthy_now'),
                ('shortened-bound-without-wake', 'if (limit < previous && r->waiter == os_application_main_task())',
                 'if ((void)previous, 0)', ['21'], 'stale_now'),
                # No term for a loader read served ahead.
                ('no-loader-term', loader_term, '', bound_case('18', 'K_UNIT'), 'healthy_now'),
                # The loader term kept after the loader has released the card.
                ('loader-term-after-release', loader_term, loader_term.replace(' && !atomic_load(&loader_done)', ''),
                 bound_case('17', 'K_UNIT', loader=2), 'stale_now')):
            text = production.replace(old, new)
            assert text != production, name
            directory = args.output/name
            directory.mkdir(exist_ok=True)
            (directory/'event-sd-production.h').write_text(text)
            mutated = host_rtos.build(directory, sources, 'event-sd', includes=[directory, args.output], flags=['-Wno-unused-function'],
                                      defines=['SUNXI_MMC_READ_ONLY=1'])
            run = subprocess.run([str(mutated), *case], capture_output=True, text=True, env=environment(), timeout=60)
            (directory/'result.log').write_text(run.stdout+run.stderr)
            assert run.returncode and sampler in run.stderr, (name, run.stdout+run.stderr)
            mutants[name] = text
    if 'stats' in selected:
        run=subprocess.run([str(exe),'11'],capture_output=True,text=True,env=environment(),timeout=30)
        (args.output/'case-11.log').write_text(run.stdout+run.stderr)
        assert not run.returncode,run.stdout+run.stderr
        logs.append(run.stdout.strip())
    # The image routes INTID 193 only when it links the card binding (the SD write owner or the large-region loader).
    if 'route' in selected:
        publisher=(ROOT/'apps/os/main.patch').read_text()
        assert publisher.index('atomic_store_explicit(&providers.shared.pmic_ready,1,memory_order_release);')<publisher.index('if(os_sd_pmic_ready)os_sd_pmic_ready();')
        tables=(ROOT/'apps/os/image-tables.c').read_text()
        condition='#if defined(SUNSTONE_A733_OS_SD_WRITE) || defined(SUNSTONE_A733_OS_LARGE_SD)\n'
        assert condition+'extern void os_sd_irq' in tables
        assert condition+'    {193,0,0xd8,os_sd_irq},' in tables
        print('PASS card route only in images that link the card binding')
    print('\n'.join(logs))
    (args.output/'result.json').write_text(json.dumps({'passed': True, 'physical_access': False,
        'cases': len(logs), 'mutations_refused': [*mutants,'core-batch-poll','readiness-patch-short-context'],
        'idle_owner_wakes_per_second': 0}, indent=2)+'\n')
    print('PASS SD owner event and deadline cases; hardware completion is modeled')


if __name__ == '__main__':
    main()
