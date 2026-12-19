#!/usr/bin/env python3
"""Exercise the SDIO interrupt owner with real FreeRTOS and precise waits."""
import argparse
import hashlib
import importlib.util
import json
import re
from pathlib import Path
import subprocess
import host_rtos
from harness import environment
ROOT=Path(__file__).resolve().parents[1]
CACHE=Path.home()/'.cache/sunstoneos'
GATE_RUNS=[['--output','{output}'],['--retirement-only','--output','{output}'],
           ['--transport-only','--output','{output}'],['--client-only','--output','{output}'],
           ['--native-only','--output','{output}'],['--plan-only','--output','{output}'],['--composition-only','--output','{output}'],
           ['--rsn-timer-only','--output','{output}']]

def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--output',required=True,type=Path)
    p.add_argument('--retirement-only',action='store_true');p.add_argument('--transport-only',action='store_true')
    p.add_argument('--native-only',action='store_true');p.add_argument('--client-only',action='store_true')
    p.add_argument('--plan-only',action='store_true');p.add_argument('--composition-only',action='store_true')
    p.add_argument('--rsn-timer-only',action='store_true');a=p.parse_args()
    a.output.mkdir(parents=True,exist_ok=False)
    if a.rsn_timer_only:
        spec=importlib.util.spec_from_file_location('events',ROOT/'checks/event-misc-application.py')
        module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
        source=(ROOT/'drivers/net/aic8800_sdio_transport.c').read_text()
        enum=source[source.index('enum { BLOCK_LO_READ'):];enum=enum[:enum.index('};')+2]
        (a.output/'transport-phase.inc').write_text(enum+'\n')
        os=(ROOT/'drivers/net/aic8800_supplicant_os.c').read_text();supplicant=(ROOT/'drivers/net/aic8800_supplicant.c').read_text()
        production=''.join(module.function(os,n) for n in ('aic8800_supplicant_os_enter','aic8800_supplicant_os_leave','aic8800_supplicant_os_timer'))
        production+=''.join(module.function(supplicant,n) for n in ('aic8800_supplicant_stop_at','aic8800_supplicant_fail','aic8800_supplicant_observe'))
        (a.output/'rsn-timer-events.inc').write_text(production)
        units=['drivers/net/aic8800_firmware.c','drivers/net/aic8800_runtime.c','drivers/net/aic8800_wifi.c',
               'drivers/net/aic8800_security.c','drivers/net/aic8800_data.c','checks/event-misc-rsn-timer.c',
               'drivers/net/aic8800_sdio_transport.c','drivers/storage/sunxi_sdio.c','drivers/storage/sdio_card.c',
               'drivers/net/aic8800_sdio_codec.c','drivers/storage/storage_digest.c']
        exe=host_rtos.build(a.output/'build',units,'rsn-timer',shim=False,includes=[ROOT/'checks',a.output],
            defines=['SUNSTONE_AIC8800_RSN=1'],flags=['-ffunction-sections','-fdata-sections'],link=['-Wl,--gc-sections'])
        r=subprocess.run([str(exe)],text=True,capture_output=True,env=environment(),timeout=30)
        (a.output/'rsn-timer.log').write_text(r.stdout+r.stderr);assert not r.returncode,r.stderr
        old='if(t->card->host->events)timer_fired=(unsigned)event_timers(t,now);'
        assert source.count(old)==1
        mutant=a.output/'transport-without-timer.c';mutant.write_text(source.replace(old,'if(0&&t->card->host->events)timer_fired=(unsigned)event_timers(t,now);'))
        altered=[mutant if n=='drivers/net/aic8800_sdio_transport.c' else n for n in units]
        exe=host_rtos.build(a.output/'mutant',altered,'rsn-timer-mutant',shim=False,includes=[ROOT/'checks',a.output],
            defines=['SUNSTONE_AIC8800_RSN=1'],flags=['-ffunction-sections','-fdata-sections'],link=['-Wl,--gc-sections'])
        r=subprocess.run([str(exe)],text=True,capture_output=True,env=environment(),timeout=30)
        (a.output/'mutant.log').write_text(r.stdout+r.stderr);assert r.returncode
        (a.output/'result.json').write_text(json.dumps({'passed':True,'physical_access':False,'actual_transport_and_timer_dispatch':True,
            'missing_timer_mutation_rejected':True,'limits':'Supplicant action step is modeled; actual observation, timer dispatch and transport execute.'},indent=2)+'\n')
        print('PASS idle transport dispatches due RSN timer');return
    if a.composition_only:
        exe=host_rtos.build(a.output/'build',['checks/event-misc-radio-composition.c','drivers/storage/storage_digest.c',
            # board-radio.c's scan events come from the real codec, Wi-Fi scan parser and dispatcher, and its sockets
            # are the real rings.
            'drivers/net/aic8800_sdio_codec.c','drivers/net/aic8800_wifi.c','drivers/net/aic8800_dispatch.c',
            'network/sockring.c'],'composition',shim=False,
            includes=[ROOT/'checks',ROOT/'network/include'],
            defines=['SUNSTONE_A733_RADIO_IRQ=1','SUNSTONE_AIC8800_RSN=1','INCLUDE_xSemaphoreGetMutexHolder=1'],
            flags=['-ffunction-sections','-fdata-sections'],link=['-Wl,--gc-sections'])
        r=subprocess.run([str(exe)],text=True,capture_output=True,env=environment(),timeout=30)
        (a.output/'composition.log').write_text(r.stdout+r.stderr);assert not r.returncode,r.stderr
        (a.output/'result.json').write_text(json.dumps({'passed':True,'physical_access':False,'actual_board_poll_to_wait':True},indent=2)+'\n')
        print('PASS actual board poll-to-wait transitions and shutdown timers');return
    if a.plan_only:
        spec=importlib.util.spec_from_file_location('events',ROOT/'checks/event-misc-application.py')
        module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
        board=(ROOT/'apps/os/board-radio.c').read_text()
        definitions=board[board.index('static uint64_t event_min'):]
        # event_work wakes the owner for the serve stage's end, one fence bound before the startup deadline.
        (a.output/'radio-plan-events.inc').write_text(re.search(r'#define ADDRESS_FENCE_BOUND_US .*\n',(ROOT/'apps/os/radio-bench.h').read_text())[0]+module.function(definitions,'event_min')+module.function(definitions,'certify')+module.function(definitions,'event_work'))
        transport=(ROOT/'drivers/net/aic8800_sdio_transport.c').read_text()
        (a.output/'radio-protocol-deadline.inc').write_text(re.search(r'#define POWER_IDLE_MS .*\n',transport)[0]+''.join(module.function(transport,n) for n in
            ('power_quiet','power_sleep_at','active_state','earlier_future','earlier_timer','aic8800_transport_event_deadline')))
        exe=host_rtos.build(a.output/'build',['checks/event-misc-radio-plan.c','runtime/deadline.c'],'plan',
            includes=[a.output,ROOT/'apps/os/config',ROOT/'apps/os',ROOT/'network/include'],
            defines=['SUNSTONE_A733_RADIO_IRQ=1','SUNSTONE_AIC8800_RSN=1'])
        r=subprocess.run([str(exe)],text=True,capture_output=True,env=environment(),timeout=30)
        (a.output/'plan.log').write_text(r.stdout+r.stderr);assert not r.returncode,r.stderr
        (a.output/'result.json').write_text(json.dumps({'passed':True,'physical_access':False,'actual_board_plan':True,
            'limits':'Device/transport ownership is modeled; full controller and protocol cases have separate fixtures.'},indent=2)+'\n')
        print('PASS board ready work and shared/protocol/settling deadlines');return
    if a.client_only:
        spec=importlib.util.spec_from_file_location('events',ROOT/'checks/event-misc-application.py')
        module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
        board=(ROOT/'apps/os/board-radio.c').read_text()
        # task_ready is declared before its definition; the definition is the one with a body.
        ready=board[board.index('static int task_ready(struct board_radio *r)\n{'):]
        production=module.function(board,'event_min')+module.function(board,'certify')+module.function(ready,'task_ready')+\
            module.function(board,'board_radio_client_wait')
        (a.output/'radio-client-events.inc').write_text(production)
        includes=[a.output,ROOT/'apps/os/config',ROOT/'apps/os',ROOT/'network/include']
        sources=['checks/event-misc-radio-client.c','runtime/deadline.c','network/sockring.c']
        exe=host_rtos.build(a.output/'build',sources,'client-events',includes=includes,
            defines=['SUNSTONE_A733_RADIO_IRQ=1'],link=['-Wl,--wrap=sunstone_deadline_wait_until'])
        r=subprocess.run([str(exe)],text=True,capture_output=True,env=environment(),timeout=30)
        (a.output/'os.log').write_text(r.stdout+r.stderr);assert not r.returncode,r.stderr
        mutant=production.replace('if(sunstone_deadline_wait_until(until)==SUNSTONE_DEADLINE_ERROR)return -1;','vTaskDelay(1);')
        assert mutant!=production;(a.output/'radio-client-events.inc').write_text(mutant)
        exe=host_rtos.build(a.output/'mutant',sources,'client-tick-mutant',includes=includes,
            defines=['SUNSTONE_A733_RADIO_IRQ=1'],link=['-Wl,--wrap=sunstone_deadline_wait_until'])
        r=subprocess.run([str(exe)],text=True,capture_output=True,env=environment(),timeout=30)
        (a.output/'mutant.log').write_text(r.stdout+r.stderr);assert r.returncode
        (a.output/'radio-client-events.inc').write_text(production)
        (a.output/'result.json').write_text(json.dumps({'passed':True,'physical_access':False,'idle_poll_wakes_per_second_before':1000,
            'idle_poll_wakes_per_second_after':0,'tick_mutation_rejected':True},indent=2)+'\n')
        print('PASS radio client sleeps until an answer, a ring publication, a slot or its bound');return
    if a.native_only:
        units=['apps/os/board-radio.c','apps/os/radio-bench.c','drivers/net/a733_radio_events.c','drivers/net/a733_radio_platform.c',
               'drivers/net/a733_radio_platform_native.c','drivers/net/aic8800_sdio_transport.c','drivers/storage/sunxi_sdio.c']
        kernel=CACHE/'sources/FreeRTOS-Kernel-97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2'
        headers=CACHE/'host/arm-gnu-toolchain-14.3.rel1-x86_64-aarch64-none-elf/aarch64-none-elf/include'
        flags=[str(host_rtos.CLANG),'--target=aarch64-none-elf','-mcpu=cortex-a55','-std=c11','-O2',
               '-Wall','-Wextra','-Werror','-ffreestanding','-fno-builtin','-mgeneral-regs-only','-include','stdint.h',
               '-DSUNSTONE_A733_RADIO_IRQ=1','-DSUNSTONE_AIC8800_RSN=1','-DconfigUSE_APPLICATION_TASK_TAG=1','-DINCLUDE_xSemaphoreGetMutexHolder=1',
               '-DINCLUDE_xTaskGetSchedulerState=1','-DINCLUDE_xTaskGetCurrentTaskHandle=1',
               '-I'+str(ROOT/'network/include'),'-I'+str(ROOT/'include'),'-I'+str(kernel/'include'),
               '-I'+str(kernel/'portable/GCC/ARM_AARCH64_SRE'),
               '-isystem',str(headers)]
        commands=[]
        for index,unit in enumerate(units):
            cmd=[*flags,'-MMD','-MF',str(a.output/(str(index)+'.d')),'-c',str(ROOT/unit),'-o',str(a.output/(str(index)+'.o'))]
            r=subprocess.run(cmd,text=True,capture_output=True,env=environment());commands.append(cmd)
            (a.output/(str(index)+'.log')).write_text(r.stdout+r.stderr);assert not r.returncode,r.stderr
        (a.output/'result.json').write_text(json.dumps({'passed':True,'physical_access':False,'commands':commands,
            'native_selected_sources':units,'limits':'Selected event branch compiles; image routing and OS task waits are root integration inputs.'},indent=2)+'\n')
        print('PASS seven native SDIO event branch compilation units');return
    if a.retirement_only:
        units=['drivers/net/a733_radio_platform.c','drivers/net/a733_radio_result.c','drivers/storage/sunxi_sdio.c',
               'drivers/storage/sdio_card.c','drivers/clock/a733_clock_leases.c','drivers/power/a733_rail_leases.c',
               'drivers/power/a733_pmic.c','drivers/gpu/a733_gpu_resources.c','drivers/pinctrl/a733_pins.c',
               'drivers/pinctrl/a733_pin_tables.c','checks/event-misc-sdio-retire.c']
        exe=host_rtos.build(a.output/'build',units,'retirement',shim=False,includes=[ROOT/'checks'])
        r=subprocess.run([str(exe)],text=True,capture_output=True,env=environment(),timeout=30)
        (a.output/'retirement.log').write_text(r.stdout+r.stderr);assert not r.returncode,r.stderr
        (a.output/'result.json').write_text(json.dumps({'passed':True,'physical_access':False,'full_platform_retirement':True},indent=2)+'\n')
        print('PASS full radio normal and abort retirement gates');return
    if a.transport_only:
        units=['drivers/net/aic8800_firmware.c','drivers/net/aic8800_runtime.c','drivers/net/aic8800_wifi.c',
               'drivers/net/aic8800_security.c','drivers/net/aic8800_data.c','checks/event-misc-sdio-transport.c',
               'drivers/net/aic8800_sdio_transport.c','drivers/storage/sunxi_sdio.c','drivers/storage/sdio_card.c',
               'drivers/net/aic8800_sdio_codec.c','drivers/storage/storage_digest.c']
        exe=host_rtos.build(a.output/'build',units,'transport',shim=False,includes=[ROOT/'checks'])
        r=subprocess.run([str(exe)],text=True,capture_output=True,env=environment(),timeout=30)
        (a.output/'transport.log').write_text(r.stdout+r.stderr);assert not r.returncode,r.stderr
        # The defect: acknowledging the SDIO latch after an empty status read instead of before it.
        source=(ROOT/'drivers/net/aic8800_sdio_transport.c').read_text()
        early='        if(t->card->host->events&&!sunxi_sdio_ack_irq(t->card->host))return 0;\n'
        wait='if(t->card->host->events)t->irq_wait=!t->card->host->sdio_pending;'
        assert source.count(early)==1 and source.count(wait)==1
        mutant=a.output/'transport-late-ack.c'
        mutant.write_text(source.replace(early,'').replace(wait,'if(t->card->host->events){'
            'if(!sunxi_sdio_ack_irq(t->card->host)){fail(t,AIC8800_TRANSPORT_HOST_ERROR);return;}'
            't->irq_wait=!t->card->host->sdio_pending;}'))
        altered=[str(mutant) if n=='drivers/net/aic8800_sdio_transport.c' else n for n in units]
        exe=host_rtos.build(a.output/'mutant',altered,'transport-late-ack',shim=False,includes=[ROOT/'checks'])
        r=subprocess.run([str(exe)],text=True,capture_output=True,env=environment(),timeout=30)
        (a.output/'mutant.log').write_text(r.stdout+r.stderr)
        assert r.returncode and 'sunxi_sdio_event_prepare' in r.stderr,'late acknowledgement accepted'
        soft_fix='        if (!(t->raw_rx_status & D80_RX_STATUS_MASK) && !t->soft_reread) {'
        assert source.count(soft_fix)==1
        soft_mutant=a.output/'transport-stale-soft.c'
        soft_mutant.write_text(source.replace(soft_fix,'        if (0 && !(t->raw_rx_status & D80_RX_STATUS_MASK) && !t->soft_reread) {'))
        altered_soft=[str(soft_mutant) if n=='drivers/net/aic8800_sdio_transport.c' else n for n in units]
        exe=host_rtos.build(a.output/'mutant-soft',altered_soft,'transport-stale-soft',shim=False,includes=[ROOT/'checks'])
        r=subprocess.run([str(exe)],text=True,capture_output=True,env=environment(),timeout=30)
        (a.output/'mutant-soft.log').write_text(r.stdout+r.stderr)
        assert r.returncode and 'soft_queued' in r.stderr,'stale soft-interrupt sleep accepted'
        (a.output/'result.json').write_text(json.dumps({'passed':True,'physical_access':False,'protocol_event_planning':True,
            'late_ack_mutation_rejected':True,'stale_soft_mutation_rejected':True},indent=2)+'\n')
        print('PASS AIC function interrupt, latch kept across empty/soft reads, and precise credit planning');return
    spec=importlib.util.spec_from_file_location('events',ROOT/'checks/event-misc-application.py')
    module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
    platform=(ROOT/'drivers/net/a733_radio_platform.c').read_text()
    names=('host_timeout_capture','observe_owned','host_time_checked','host_time','owned_call','host_access','host_read','host_write','host_barrier','a733_radio_platform_event_prepare')
    (a.output/'radio-host-access.inc').write_text('\n'.join(module.function(platform,n) for n in names))
    production=(ROOT/'drivers/net/a733_radio_events.c').read_text()
    (a.output/'radio-events.inc').write_text(production)
    sources=['checks/event-misc-sdio.c','drivers/storage/sunxi_sdio.c','runtime/deadline.c']
    results=[]
    def run(name,arguments=(),defines=()):
        exe=host_rtos.build(a.output/name,sources,name,defines=defines,includes=[a.output])
        r=subprocess.run([str(exe),*arguments],text=True,capture_output=True,env=environment(),timeout=30)
        (a.output/(name+'.log')).write_text(r.stdout+r.stderr)
        results.append({'case':name,'returncode':r.returncode})
        return r
    for name,args in [('normal',()),('refusal',('refusal',)),('missing',('missing',)),('late-error',('late-error',))]:
        r=run(name,args);assert r.returncode==0,r.stderr
    # The route cases: the owner starts only on a core in the mask the image declares for it, and only when INTID 194 is
    # routed to the core the image declares for the interrupt. They run in each placement: one core, a dedicated owner
    # core with its interrupt, a split core-0 IRQ with core-5 owner, and the elastic A55 pool with a core-0 IRQ.
    placements={'':(),'-dedicated':('TEST_IRQ_CORE=5u','TEST_OWNER_MASK=0x20u'),
                '-split':('TEST_IRQ_CORE=0u','TEST_OWNER_MASK=0x20u'),
                '-elastic':('TEST_IRQ_CORE=0u','TEST_OWNER_MASK=0x3eu')}
    for suffix,defines in placements.items():
        for name,args in [('route-core',('route-core',)),('route-other-core',('route-other-core',)),
                          ('route-not-targeted',('route-not-targeted',)),('owner-other-core',('owner-other-core',)),('route-owner-core',('route-owner-core',))]:
            r=run(name+suffix,args,defines);assert r.returncode==0,r.stderr
    mutant=production.replace('int result=sunstone_deadline_wait_until(until);','vTaskDelay(1);int result=SUNSTONE_DEADLINE_NOTIFIED;')
    assert mutant!=production;(a.output/'radio-events.inc').write_text(mutant)
    r=run('tick-mutant');assert r.returncode!=0,'idle tick wake accepted'
    (a.output/'radio-events.inc').write_text(production)
    inputs=['checks/event-misc-sdio.c','checks/event-misc-sdio.py','drivers/storage/sunxi_sdio.c',
            'drivers/net/a733_radio_events.c','drivers/net/a733_radio_platform.c','include/a733_radio_events.h','include/sunxi_sdio.h']
    record={'passed':True,'physical_access':False,'runs':results,'idle_poll_wakes_per_second_before':1000,
            'idle_poll_wakes_per_second_after':0,'source_sha256':{n:hashlib.sha256((ROOT/n).read_bytes()).hexdigest() for n in inputs},
            'references':{'manual_section':'A733 user manual1.00,11.3.8.13–17',
                'manual_sha256':hashlib.sha256((CACHE/'sources/camera-research/A733_User_Manual_V1.00.txt').read_bytes()).hexdigest(),
                'vendor_source_sha256':'52c7f92db77290437b7818f3c3a92a2956c1ab637214794e56220d0dde99ce16'},
            'limits':'Modeled SMHC/GIC; real platform host_access admission, owner and controller code. No physical qualification.'}
    (a.output/'result.json').write_text(json.dumps(record,indent=2)+'\n');print('PASS SDIO owner event cases and idle wake mutation')
if __name__=='__main__':main()
