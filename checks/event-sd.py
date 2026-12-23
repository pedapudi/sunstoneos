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
CHECK_INPUTS = ['apps/os/sd_owner.c', 'apps/os/large_sd.c',
                'drivers/storage/a733_mmc_platform.c', 'runtime/deadline.c',
                'include/sunstone_notify.h', 'apps/os/image-tables.c',
                'checks/event-sd.c', 'checks/event-sd.py', 'checks/os-quiesce-storage.py', 'apps/os/sd_hw.h',
                'apps/os/services.c', 'apps/os/application.c', 'apps/os/application.h', 'apps/os/os-services.h']


def function(source, name):
    spec = importlib.util.spec_from_file_location('sd_owner_extract', ROOT/'checks/os-quiesce-storage.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.function(source, name)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--case', action='append', choices=('production', 'idle-mutant', 'ready-mutant', 'route', 'platform', 'idle', 'concurrent', 'progress', 'bounds'))
    args = parser.parse_args()
    selected=set(args.case or ('production','idle-mutant','ready-mutant','route','platform','concurrent','progress','bounds'))
    args.output.mkdir(parents=True, exist_ok=True)
    owner = (ROOT/'apps/os/sd_owner.c').read_text()
    entry = function(owner, 'owner_main')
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
                          line(owner, 'static _Atomic(struct request *) main_request;')])
    # The request kinds and the request, as sd_owner.c defines them (the harness's owner serves these).
    a = owner.index('enum kind {')
    request = owner[a:owner.index('\n};', owner.index('struct request {', a)) + 3] + '\n'
    (args.output/'event-sd-request.h').write_text(request)
    kinds = {name.strip(): i for i, name in enumerate(owner[owner.index('{', a) + 1:owner.index('}', a)].split(','))}
    # The main task's OS wait, from apps/os/application.c; the harness supplies its state.
    application = (ROOT/'apps/os/application.c').read_text()
    os_wait = application[application.index('struct os_waiter {'):application.index('static atomic_uint main_wake_pending;')] + '\n'.join(function(application, n) for n in ('os_application_main_task', 'os_notify_waiter', 'os_application_wake_task_locked', 'os_wake', 'os_application_wake_task',
                         'os_wait_begin', 'os_wait_end', 'application_wait_event',
                         'call_unless', 'application_wait_until_unless', 'os_application_wait_unless'))
    production = (states+'\n'+group+'\n'+declared+'\n'+os_wait+'\n'+function(platform_source,'controller')+'\n'+
                  function(owner,'owner_open_allowed')+'\n'+function(owner,'publish_ready')+'\n'+
                  # The fault-number bookkeeping (apps/os/quiesce.c os_quiesce_order_noted) is not this check's subject.
                  'static void platform_fault_noted(void){}\n'+
                  function(owner,'open_card')+'\n'+entry+'\n'+
                  '\n'.join(function(owner,n) for n in ('is_write','bound_from_now','os_sd_write_progress','main_wait','open_published','main_request_done'))+'\n'+
                  function(owner,'wait_ready')+'\n'+function(owner,'start')+'\n'+
                  function(owner,'finish')+'\n'+
                  function(owner,'request_bound_us')+'\n'+function(owner,'wait_request')+'\n'+function(owner,'post')+'\n'+
                  # The storage service's calls (apps/os/storage.c): the card's open and its flush region.
                  '\n'.join(function(owner,n) for n in ('card_open','write_region'))+'\n')
    (args.output/'event-sd-production.h').write_text(production)
    sources = ['checks/event-sd.c', 'runtime/deadline.c']
    exe = host_rtos.build(args.output/'current', sources, 'event-sd', includes=[args.output], flags=['-Wno-unused-function'],defines=['SUNXI_MMC_READ_ONLY=1'])
    logs = []
    for case in (0, 1, 2) if 'production' in selected else ():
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
    if 'idle' in selected:
        run=subprocess.run([str(exe),'0'],capture_output=True,text=True,env=environment(),timeout=30)
        (args.output/'case-0.log').write_text(run.stdout+run.stderr)
        assert not run.returncode,run.stdout+run.stderr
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
        # One request struct shared by the storage calls, as before the requests moved to each caller's stack: the refused
        # caller's assignment overwrites the request in the mailbox, and the owner then serves the wrong request.
        shared = 'static struct request shared_request;\n' + production
        for local, post_call in (('struct request fence = {.kind = K_FENCE};', 'post(&writer_slot, &fence, 1)'),
                                 ('struct request unit = {.kind = K_UNIT};', 'post(&writer_slot, &unit, 1)'),
                                 ('struct request r = {.kind = K_REGION, .buffer = base, .bytes = bytes};', 'post(&writer_slot, &r, 1)')):
            assert shared.count(local) == 1, local
            name = local.split()[2]
            shared = shared.replace(local, 'shared_request = (struct request)' + local[local.index('{'):-1] + ';\n    struct request *const ' + name + '_ = &shared_request;')
            shared = shared.replace(post_call, post_call.replace('&' + name, name + '_'), 1)
        shared = shared.replace('unit_sectors = unit.value;', 'unit_sectors = unit_->value;')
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
    # A request-bound case: (mode, kind name); see checks/event-sd.c modes 16 and 17.
    def bound_case(mode, kind):
        return [mode, str(kinds[kind])]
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
        # Every kind the main task waits for, held 1 us inside its bound and past it.
        cases = [bound_case(m, k) for m in ('16', '17') for k in kinds]
        for case in cases:
            run=subprocess.run([str(exe),*case],capture_output=True,text=True,env=environment(),timeout=60)
            (args.output/f'case-{"-".join(case)}.log').write_text(run.stdout+run.stderr)
            assert not run.returncode,(case,run.stdout+run.stderr)
            logs.append(run.stdout.strip())
        table = function(owner, 'request_bound_us')
        lookup = 'return bound[r->kind];'
        fence = '[K_FENCE] = OS_SD_BOUND_STEP_US + OS_SD_BOUND_READ_US,'
        assert table.count(lookup) == 1 and table.count(fence) == 1, 'request_bound_us changed its form'
        # (name, replacement of the lookup or a table row, the case it must fail, the sampler that must catch it)
        for name, old, new, case, sampler in (
                # One bound for every kind, the 2.5 s of one write piece: a read's recovery ladder is not covered.
                ('one-fixed-bound', lookup, '(void)bound; return UINT64_C(2500000);', long_inside, 'healthy_now'),
                # One bound for every kind, the longest: a short request held past its own bound is not caught.
                ('one-longest-bound', lookup, '(void)bound; return OS_SD_BOUND_READ_US;', bound_case('17', 'K_UNIT'), 'stale_now'),
                # The fence without the read of the partition table it is built from.
                ('fence-without-read', fence, '[K_FENCE] = OS_SD_BOUND_STEP_US,', bound_case('16', 'K_FENCE'), 'healthy_now'),
                # A run with no progress path for its pieces.
                ('range-without-progress', 'if (write_until_us)\n', 'if (write_until_us && !limit)\n', ['20'], 'healthy_now'),
                ('shortened-bound-without-wake', 'if (limit < previous && r->waiter == os_application_main_task())',
                 'if ((void)previous, 0)', ['21'], 'stale_now')):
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
    # Every image links the SD0 owner, so every image routes INTID 193 to it, unconditionally.
    if 'route' in selected:
        tables=(ROOT/'apps/os/image-tables.c').read_text()
        for line in ('extern void os_sd_irq(void);', '    {193,0,0xd8,os_sd_irq},'):
            a=tables.index(line)
            before=tables[:a].rstrip('\n').rsplit('\n',1)[-1]
            assert tables.count(line)==1 and not before.lstrip().startswith('#if'), line
        print('PASS card route in every image')
    print('\n'.join(logs))
    (args.output/'result.json').write_text(json.dumps({'passed': True, 'physical_access': False,
        'cases': len(logs), 'mutations_refused': [*mutants,'core-batch-poll'],
        'idle_owner_wakes_per_second': 0}, indent=2)+'\n')
    print('PASS SD owner event and deadline cases; hardware completion is modeled')


if __name__ == '__main__':
    main()
