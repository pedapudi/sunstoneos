#!/usr/bin/env python3
"""Exercise the linked GPU queue client with modeled scheduler and service queues.

Checks finite waits, late record collection, fault ownership, stale handles and
wrong callers. The actual public queue API executes; the worker, firmware,
cache effects and GPU results are model boundaries.

The queue client receives and collects without blocking and then waits for a
service publication or its absolute deadline. The modeled service publishes at
a scheduled virtual time. A wait returns at once when the publication sequence
changed before it armed, wakes at the first publication before its deadline,
and otherwise returns EXPIRED at exactly its deadline. A blocking receive or
collect fails the check.
"""
import argparse
import hashlib
import json
from pathlib import Path
from elf_image import Image
from harness import machine as harness_machine, hook_addresses, map_segments, skip_crumbs
from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM
from unicorn.arm64_const import UC_ARM64_REG_X0, UC_ARM64_REG_SP, UC_ARM64_REG_LR, UC_ARM64_REG_PC
GATE_RUNS = [['--image', '{elf:ret-gpu}', '--output', '{output}']]

p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--image',type=Path,required=True)
p.add_argument('--output',type=Path,required=True)
a=p.parse_args()
image=Image(a.image,['pvr_gpu_service_reply','pvr_compute_queue','pvr_compute_queue_client','pvr_gpu_service','pvr_gpu_service_client','pvr_gpu_service_config','gpu_queue_job',
                     'gpu_queue_binding','gpu_queue_lease_info','gpu_queue_record','gpu_queue_program','gpu_queue_context_config'])
enums=dict(image.enums)

def ev(name):return enums[name]
SCRATCH=0x50000000
results=[]
for case in ('timely-record','timeout-then-late-record','owed-fault-record','wrong-caller','stale-handle',
             'parked-submit','revoked-submit','invalid-bindings','create-ticket-timeout','create-ready-timeout',
             'supervisor-quiesce','priority-inversion-reports','application-above-worker'):
    u=harness_machine()
    map_segments(u,image.segments,extra=((SCRATCH,0x100000),))
    skip_crumbs(u,image)
    def put(address,value,size=4):u.mem_write(address,int(value).to_bytes(size,'little'))
    def get(address,size=4):return int.from_bytes(u.mem_read(address,size),'little')
    def field(base,typ,name):return base+image.layouts[typ][name]
    def sf(base,typ,name,value,size=4):put(field(base,typ,name),value,size)
    def ret(value=0):
        u.reg_write(UC_ARM64_REG_X0,value);u.reg_write(UC_ARM64_REG_PC,u.reg_read(UC_ARM64_REG_LR))
    def call(name,*args):
        u.reg_write(UC_ARM64_REG_SP,SCRATCH+0xff000);u.reg_write(UC_ARM64_REG_LR,SCRATCH)
        for i,value in enumerate(args):u.reg_write(UC_ARM64_REG_X0+i,value)
        u.emu_start(image.address(name),SCRATCH,count=1000000)
        assert u.reg_read(UC_ARM64_REG_PC)==SCRATCH,(case,name,'instruction budget')
        return u.reg_read(UC_ARM64_REG_X0)&0xffffffff
    q=SCRATCH+0x10000;service=SCRATCH+0x30000;job=SCRATCH+0x50000;output=SCRATCH+0x51000;worker=0x7777
    state={'scheduler':1,'task':0x1234,'ticks':0,'receive':0,'sends':0,'collect':0,'available':True,'live':1,
           'time':0,'sequence':0,'publish_at':None,'waits':0,'wakes':0,'expiries':0,'publications':0,
           'worker_wakes':0,'caller_prio':1,'tag':0,'board_fails':[],'panics':0}
    names=('xTaskGetSchedulerState','xTaskGetCurrentTaskHandle','uxTaskBasePriorityGet','xTaskGetApplicationTaskTag','xTaskGetTickCount',
           'xQueueGenericCreateStatic','xQueueGenericSend','xQueueReceive','pvr_compute_queue_runtime_sync',
           'pvr_gpu_service_send_epoch','pvr_gpu_service_collect','pvr_compute_queue_runtime_opened',
           'sunstone_deadline_now_us','xTaskGenericNotify',
           'pvr_gpu_service_event_sequence','pvr_gpu_service_wait_event','pvr_gpu_service_notify_clients',
           'platform_panic','board_fail_at')
    hooks={image.address(n):n for n in names if n in image.symbols}
    def hook(machine,address,size,unused):
        name=hooks[address];args=[machine.reg_read(UC_ARM64_REG_X0+i) for i in range(5)]
        if name=='xTaskGetSchedulerState':ret(state['scheduler'])
        elif name=='xTaskGetCurrentTaskHandle':ret(state['task'])
        elif name=='uxTaskBasePriorityGet':ret(4 if args[0]==worker else state['caller_prio'])
        elif name=='xTaskGetApplicationTaskTag':ret(state['tag'])
        elif name=='platform_panic':state['panics']+=1;raise AssertionError((case,'platform_panic',args[1]))
        elif name=='board_fail_at':state['board_fails'].append((args[0],args[1],args[2]));ret()
        elif name=='xTaskGetTickCount':ret(state['ticks'])
        elif name=='pvr_compute_queue_runtime_sync':ret(state['live']&0xffffffff)
        elif name=='pvr_compute_queue_runtime_opened':ret()
        elif name=='xQueueGenericCreateStatic':ret(0x5678)
        elif name=='xQueueGenericSend':state['sends']+=1;ret(1)
        elif name=='pvr_gpu_service_send_epoch':
            state['sends']+=1;put(args[4],77,8);ret(1)
        elif name=='sunstone_deadline_now_us':ret(state['time'])
        elif name=='xTaskGenericNotify':
            # A submission notifies the service worker after queueing its wake.
            assert args[0]==worker and args[1]==0 and args[3]==ev('eIncrement'),args
            state['worker_wakes']+=1;ret(1)
        elif name=='pvr_gpu_service_event_sequence':assert args[0]==service;ret(state['sequence'])
        elif name=='pvr_gpu_service_notify_clients':
            assert args[0]==service;state['publications']+=1;state['sequence']+=1;ret()
        elif name=='pvr_gpu_service_wait_event':
            assert args[0]==service and state['time']<args[2],(args,state)
            state['waits']+=1
            if args[1]!=state['sequence']:ret(0)
            elif state['publish_at'] is not None and state['publish_at']<args[2]:
                state['time']=state['publish_at'];state['publish_at']=None
                state['available']=True;state['sequence']+=1;state['wakes']+=1;ret(0)
            else:state['time']=args[2];state['expiries']+=1;ret(1)
        elif name=='pvr_gpu_service_collect':
            assert args[3]==0,'blocking collect'
            state['collect']+=1
            if not state['available']:ret(0)
            else:
                # Public creation checks result; epoch comes from published state.
                # Layout is from this exact linked image.
                typ='pvr_gpu_service_reply'
                sf(args[2],typ,'result',ev('PVR_GPU_SERVICE_OK'))
                ret(1)
        elif name=='xQueueReceive':
            assert args[2]==0,'blocking receive'
            state['receive']+=1
            if not state['available']:ret(0);return
            sequence=0 if case.startswith('create-') else 1
            result=ev('GPU_QUEUE_FAULT') if case=='owed-fault-record' else ev('GPU_QUEUE_OK')
            sf(args[1],'gpu_queue_record','sequence',sequence)
            sf(args[1],'gpu_queue_record','result',result,2)
            sf(args[1],'gpu_queue_record','detail',ev('GPU_QUEUE_RESET') if result==ev('GPU_QUEUE_FAULT') else 0,2)
            ret(1)
        else:raise AssertionError(name)
    hook_addresses(u,hooks,hook)
    sf(q,'pvr_compute_queue','service',service,8)
    lease=SCRATCH+0x54000
    sf(q,'pvr_compute_queue','lease',lease,8)
    sf(q,'pvr_compute_queue','lease_count',1)
    sf(q,'pvr_compute_queue','max_bindings',1)
    sf(lease,'gpu_queue_lease_info','bytes',2097152,8)
    clients=SCRATCH+0x62000
    sf(service,'pvr_gpu_service','clients',clients,8);sf(service,'pvr_gpu_service','client_count',1)
    sf(clients,'pvr_gpu_service_client','task',0x1234,8)
    submitter=SCRATCH+0x63000
    sf(service,'pvr_gpu_service','requests',0x6789,8)
    sf(service,'pvr_gpu_service','published_epoch',1,8)
    sf(service,'pvr_gpu_service','worker',worker,8)
    if 'worker_priority' in image.layouts['pvr_gpu_service']:
        sf(service,'pvr_gpu_service','worker_priority',4,8)
    assert call('pvr_compute_queue_client_bind',q,submitter,1)==1
    sf(field(submitter,'pvr_compute_queue_client','slot'),'gpu_queue_job','binding_data',SCRATCH+0x55000,8)
    state['scheduler']=2
    if case=='supervisor-quiesce':
        # board-watchdog (priority 6) posts a non-blocking quiesce wake to gpu-service (priority 4) during reboot usb.
        sf(service,'pvr_gpu_service','initialized',1)
        sf(field(service,'pvr_gpu_service','config'),'pvr_gpu_service_config','compute_queue',q,8)
        sf(field(service,'pvr_gpu_service','config'),'pvr_gpu_service_config','park',0x1000,8)
        state['caller_prio']=6
        assert call('pvr_gpu_service_quiesce',service,1000000)==1
        assert state['sends']==1 and state['worker_wakes']==1 and not state['panics'] and not state['board_fails'],state
    elif case in ('priority-inversion-reports','application-above-worker'):
        # A client submit from an OS task at priority 6 (> gpu-service priority 4) records board_fail_at(0x604) without
        # panicking: the call-dependency table forbids it. An application's task may take priority 6
        # (include/os_priority_order.h); its submit is not a defect and records nothing.
        sf(q,'pvr_compute_queue','generation',1)
        sf(q,'pvr_compute_queue','create_done',1)
        sf(submitter,'pvr_compute_queue_client','slot_state',ev('PVR_COMPUTE_QUEUE_IDLE'))
        sf(job,'gpu_queue_job','sequence',1)
        sf(job,'gpu_queue_job','bindings',1,2)
        for i in range(3):put(field(job,'gpu_queue_job','groups')+4*i,1)
        state['caller_prio']=6
        state['tag']=0x9000 if case=='application-above-worker' else 0
        assert call('gpu_queue_submit',1,job)==ev('GPU_QUEUE_OK')
        if case=='application-above-worker':
            assert not state['panics'] and not state['board_fails'],state
        else:
            assert not state['panics'] and len(state['board_fails'])==1,state
            site,value,caller=state['board_fails'][0]
            assert (site>>12)==1 and value==((6<<8)|4) and caller!=0,(hex(site),hex(value),hex(caller))
    elif case.startswith('create-'):
        config=SCRATCH+0x60000;program=SCRATCH+0x61000
        sf(config,'gpu_queue_context_config','program',program,8)
        sf(config,'gpu_queue_context_config','lease_count',1)
        state['available']=False
        if case=='create-ready-timeout':
            # First collect succeeds, but the ready record remains absent.
            sf(q,'pvr_compute_queue','create_pending',2)
        assert call('gpu_queue_context_create',config,10,output,output+64)==ev('GPU_QUEUE_TIMEOUT')
        ticket=get(field(q,'pvr_compute_queue','create_ticket'),8)
        assert bool(ticket)==(case=='create-ticket-timeout')
        # With nothing published, one wait ends at the 10-tick budget's exact end.
        assert state['time']==10000 and (state['waits'],state['wakes'],state['expiries'])==(1,0,1),state
        sent=state['sends'];state['available']=True
        sf(q,'pvr_compute_queue','generation',1)
        assert call('gpu_queue_context_create',config,10,output,output+64)==ev('GPU_QUEUE_OK')
        assert state['sends']==sent and get(output)==1 and state['waits']==1
    else:
        sf(q,'pvr_compute_queue','generation',1)
        sf(q,'pvr_compute_queue','create_done',1)
        sf(submitter,'pvr_compute_queue_client','slot_state',ev('PVR_COMPUTE_QUEUE_IDLE'))
        sf(job,'gpu_queue_job','sequence',1)
        sf(job,'gpu_queue_job','bindings',1,2)
        for i in range(3):put(field(job,'gpu_queue_job','groups')+4*i,1)
        if case=='wrong-caller':state['task']=0xabcd
        if case=='parked-submit':state['live']=0
        if case=='revoked-submit':state['live']=-1
        if case=='invalid-bindings':sf(job,'gpu_queue_job','bindings',5,2)
        result=call('gpu_queue_submit',2 if case=='stale-handle' else 1,job)
        expected={'wrong-caller':'GPU_QUEUE_REFUSED','stale-handle':'GPU_QUEUE_REFUSED',
                  'parked-submit':'GPU_QUEUE_PARKED','revoked-submit':'GPU_QUEUE_FAULT',
                  'invalid-bindings':'GPU_QUEUE_REFUSED'}.get(case,'GPU_QUEUE_OK')
        assert result==ev(expected),(case,result,expected)
        if expected!='GPU_QUEUE_OK':assert not state['sends'] and not state['receive'] and not state['worker_wakes']
        else:
            assert get(field(submitter,'pvr_compute_queue_client','client_owed'))==1 and state['worker_wakes']==1
            assert call('gpu_queue_submit',1,job)==ev('GPU_QUEUE_BUSY') and state['worker_wakes']==1
            put(output,0xabcdef)
            if case=='timeout-then-late-record':
                state['available']=False
                assert call('gpu_queue_wait',1,output,10)==ev('GPU_QUEUE_TIMEOUT')
                assert get(output)==0xabcdef and get(field(submitter,'pvr_compute_queue_client','client_owed'))==1
                assert state['time']==10000 and (state['waits'],state['wakes'],state['expiries'])==(1,0,1),state
                state['available']=True
            # The timely record is published 400 us after the client arms its wait.
            if case=='timely-record':state['available']=False;state['publish_at']=400
            if case=='owed-fault-record':sf(q,'pvr_compute_queue','lost',1)
            assert call('gpu_queue_wait',1,output,10)==ev('GPU_QUEUE_FAULT' if case=='owed-fault-record' else 'GPU_QUEUE_OK')
            assert get(output)==1 and get(field(submitter,'pvr_compute_queue_client','client_owed'))==0
            # Collecting the record publishes once, so lifecycle waiters recheck ownership.
            assert state['publications']==1,state
            if case=='timely-record':
                assert state['time']==400 and (state['waits'],state['wakes'],state['expiries'])==(1,1,0),state
            elif case=='owed-fault-record':assert not state['waits'],state
    results.append(dict(case=case,passed=True,model=state))
a.output.parent.mkdir(parents=True,exist_ok=True)
a.output.write_text(json.dumps(dict(passed=True,physical_access=False,
    image_sha256=hashlib.sha256(a.image.read_bytes()).hexdigest(),cases=results,scope=__doc__),indent=2)+'\n')
print('PASS linked GPU queue client:',len(results),'cases')
