#!/usr/bin/env python3
"""Run the native GPU finalizer over modeled service replies and stop proof.

The actual OS request bounds, queue ownership checks, worker suspension,
return receipt and CPU-completion gate execute. Firmware stop and queue APIs
are model boundaries, covered separately by gpu-queue cases 31 through 33.
"""
import argparse
import json
import hashlib
import struct
from pathlib import Path
from elftools.elf.elffile import ELFFile
from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM, UC_HOOK_CODE
from unicorn.arm64_const import UC_ARM64_REG_X0, UC_ARM64_REG_PC, UC_ARM64_REG_LR, UC_ARM64_REG_SP
from harness import machine as harness_machine, Image, save, skip_crumbs, map_segments
SCRATCH = 0x50000000

GATE_RUNS = [['--image', '{elf:ret-gpu}', '--output', '{output}']]

p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--image',type=Path,required=True)
p.add_argument('--output',type=Path,required=True)
p.add_argument('--session',type=Path)
p.add_argument('--case',action='append')
a=p.parse_args();a.output.mkdir(parents=True,exist_ok=False)
types={'board_application','a733_board_session','pvr_gpu_service','pvr_compute_queue','pvr_compute_queue_client','a733_gpu_queue',
       'a733_gpu_platform','a733_pmic_consumer','a733_pmic_request','pvr_gpu_service_reply',
       'pvr_gpu_service_request','ss_result','a733_gpu_render'}
image=Image(a.image,types)
identity=hashlib.sha256(a.image.read_bytes()).hexdigest()
report_version,report_value=1,960000
if 'os_gpu_bisect_configuration' in image.symbols:
    marker=image.address('os_gpu_bisect_configuration')
    raw=next(data[marker-start:marker-start+12] for start,data in image.parts
             if start<=marker and marker+12<=start+len(data))
    version,stage,limit=struct.unpack('<3I',raw)
    assert version==1 and 2<=stage<=4, 'Opened diagnostic fixtures require stage 2, 3 or 4'
    report_version,report_value=3,(stage<<32)|limit
enums=dict(image.enums);client_bytes=image.sizes['pvr_compute_queue_client']
# The private GPU state is the type of the static gpu in apps/os/gpu.c: only that unit's DIEs are read.
with a.image.open('rb') as f:
    for cu in ELFFile(f).get_dwarf_info().iter_CUs():
        if cu.get_top_DIE().attributes['DW_AT_name'].value.decode().endswith('/apps/os/gpu.c'):
            for die in cu.iter_DIEs():
                if die.tag=='DW_TAG_variable' and die.attributes.get('DW_AT_name') and die.attributes['DW_AT_name'].value==b'gpu':
                    image.layouts['gpu_private']={d.attributes['DW_AT_name'].value.decode():d.attributes['DW_AT_data_member_location'].value
                        for d in die.get_DIE_from_attribute('DW_AT_type').iter_children() if d.tag=='DW_TAG_member'}
epoch,generation=struct.unpack_from('<2Q',a.session.read_bytes(),24) if a.session else (123,456)
rows=[]
cases=('opened','thermal-parked','borrowed-job','no-completed-job','thermal-parked-no-jobs','sequence-mismatch','unconsumed-record',
             'stop-proof-missing','close-refused','park-failed','park-timeout','reply-epoch','queue-not-empty',
             'late-finalizer','recognition-cutoff','finalizing-window','finalizing-expired','begin-expired',
             'peer-owed','peer-reserved','peer-submitted','peer-completion','recovering','irq-deferred')
if 'render' in image.layouts['gpu_private']:
    cases += ('render-only', 'compute-and-render')
if a.case:
    assert set(a.case)<=set(cases)
    cases=a.case
for case in cases:
    u=harness_machine()
    map_segments(u, image.segments, extra=((SCRATCH, 0x10000),))
    skip_crumbs(u,image)
    u.mem_map(0x02050000,0x1000)  # WDT0: the live supervisor restarts the host-armed watchdog.
    def put(address,value,n=4):u.mem_write(address,int(value).to_bytes(n,'little'))
    def get(address,n=4):return int.from_bytes(u.mem_read(address,n),'little')
    def field(base,typ,name):return base+image.layouts[typ][name]
    def sf(base,typ,name,value,n=4):put(field(base,typ,name),value,n)
    gpu=image.address('gpu','/apps/os/gpu.c');service=field(gpu,'gpu_private','service')
    component=field(field(gpu,'gpu_private','session'),'a733_gpu_queue','component')
    power=field(gpu,'gpu_private','power');board=image.address('board')
    session=field(board,'board_application','session')
    zero_jobs=case in ('no-completed-job','thermal-parked-no-jobs','render-only')
    render_jobs = 60 if case in ('render-only', 'compute-and-render') else 0
    if render_jobs:
        sf(field(gpu,'gpu_private','render'),'a733_gpu_render','completed',render_jobs,8)
        sf(service,'pvr_gpu_service','render_only',case=='render-only')
    parked=case in ('thermal-parked','thermal-parked-no-jobs')
    sf(gpu,'gpu_private','started',1);sf(gpu,'gpu_private','opened',not parked)
    sf(gpu,'gpu_private','parked',parked);sf(gpu,'gpu_private','epoch',3,8)
    sf(gpu,'gpu_private','component',component,8)
    sf(component,'pvr_compute_queue','owed',case=='borrowed-job')
    submitter=SCRATCH + 0x5000
    sf(component,'pvr_compute_queue','clients',submitter,8)
    sf(component,'pvr_compute_queue','client_count',1+case.startswith('peer-'))
    sf(submitter,'pvr_compute_queue_client','client_owed',case=='unconsumed-record')
    sf(submitter,'pvr_compute_queue_client','completions',0x8800,8)
    sf(service,'pvr_gpu_service','worker',0x4567,8)
    sf(service,'pvr_gpu_service','clients',SCRATCH + 0x6000,8)
    sf(service,'pvr_gpu_service','client_count',1)
    sf(component,'pvr_compute_queue','sequence',0 if zero_jobs else 7)
    sf(component,'pvr_compute_queue','completed_jobs',0 if zero_jobs else 7)
    sf(submitter,'pvr_compute_queue_client','slot_state',enums['PVR_COMPUTE_QUEUE_CLOSED'])
    put(image.address('os_gpu_client_task','/apps/os/gpu.c'),0x1234,8)
    sf(board,'board_application','live_until',60000000,8)
    sf(session,'a733_board_session','deadline_us',60000000,8)
    # The sealed session is the returning lifetime's (os_sealed, apps/os/sealed.c: ready, then the lifetime word 3): its
    # finish requests the halt, which only a lifetime that stops accepts (os_stop_request, apps/os/cpu-return.c).
    sealed=image.address('os_sealed');put(sealed+8,1);put(sealed+12,3)
    sf(session,'a733_board_session','epoch',epoch,8);sf(session,'a733_board_session','generation',generation,8)
    peer=submitter+client_bytes
    if case.startswith('peer-'):
        sf(peer,'pvr_compute_queue_client','completions',0x8900,8)
        sf(peer,'pvr_compute_queue_client','slot_state',enums['PVR_COMPUTE_QUEUE_CLOSED'])
        if case=='peer-owed':sf(peer,'pvr_compute_queue_client','client_owed',1)
        if case in ('peer-reserved','peer-submitted'):
            sf(peer,'pvr_compute_queue_client','slot_state',enums[
                'PVR_COMPUTE_QUEUE_RESERVED' if case=='peer-reserved' else 'PVR_COMPUTE_QUEUE_SUBMITTED'])
    if case=='recovering':sf(component,'pvr_compute_queue','recovering',1)
    if case=='irq-deferred':sf(service,'pvr_gpu_service','irq_deferred',1)
    state={'time':100,'operation':None,'ticket':0,'suspended':0,'requests':[],'exit':None}
    names=('board_live','a733_smp_counter','xTaskGetTickCount','xTaskGetCurrentTaskHandle',
           'a733_gpu_backend_stopped','pvr_gpu_service_send_epoch','pvr_gpu_service_collect',
           'uxQueueMessagesWaiting','vTaskDelay','vTaskSuspend','board_fail','board_fail_note','platform_exit',
           'os_session_devices')

    hooks={image.address(name):name for name in names if name in image.symbols}
    def ret(value=0):u.reg_write(UC_ARM64_REG_X0,value);u.reg_write(UC_ARM64_REG_PC,u.reg_read(UC_ARM64_REG_LR))
    def hook(uc,address,size,unused):
        name=hooks.get(address)
        if name is None:return
        args=[uc.reg_read(UC_ARM64_REG_X0+i) for i in range(5)]
        if name=='platform_exit':state['exit']=args[0];uc.emu_stop()
        elif name in ('board_fail','board_fail_note'):ret()
        elif name=='board_live':ret(1)
        # The modeled session grants the GPU (SS_DEVICE_GPU): every image links the queue, the grant starts it.
        elif name=='os_session_devices':ret(1<<4)
        elif name=='a733_smp_counter':ret(state['time']*24)
        elif name=='xTaskGetTickCount':ret(state['time']//1000)
        elif name=='xTaskGetCurrentTaskHandle':ret(0x1234)
        elif name=='a733_gpu_backend_stopped':ret(case!='stop-proof-missing')
        elif name=='pvr_gpu_service_send_epoch':
            operation=get(field(args[2],'pvr_gpu_service_request','operation'))
            state['operation']=operation;state['ticket']+=1;state['requests'].append(operation)
            put(args[4],state['ticket'],8);ret(1)
        elif name=='pvr_gpu_service_collect':
            state['time']+=1000
            op=state['operation']
            if case=='park-timeout' and op==enums['PVR_GPU_SERVICE_PARK']:ret(0);return
            sf(args[2],'pvr_gpu_service_reply','result',enums['PVR_GPU_SERVICE_BUSY'] if case=='close-refused' and op==2 else
               enums['PVR_GPU_SERVICE_FAULT'] if case=='park-failed' and op==enums['PVR_GPU_SERVICE_PARK'] else 0)
            sf(args[2],'pvr_gpu_service_reply','epoch',4 if case=='reply-epoch' else 3,8)
            phase=enums['PVR_GPU_SERVICE_PARKED'] if op==enums['PVR_GPU_SERVICE_PARK'] else enums['PVR_GPU_SERVICE_STOPPED']
            sf(args[2],'pvr_gpu_service_reply','phase',phase);ret(1)
        elif name=='uxQueueMessagesWaiting':ret(case=='queue-not-empty' or (case=='peer-completion' and args[0]==0x8900))
        elif name=='vTaskDelay':state['time']+=1000;ret()
        elif name=='vTaskSuspend':
            assert args[0]==0x4567 and state['requests'][-1]==enums['PVR_GPU_SERVICE_PARK']
            for name,value in (('event_wakes',19),('deadline_wakes',7),('idle_wakes',3),('idle_wait_us',1000030)):
                sf(service,'pvr_gpu_service',name,value,8)
            state['suspended']+=1;ret()
        else:raise AssertionError(name)
    u.hook_add(UC_HOOK_CODE,hook)
    def invoke(name,*args):
        u.reg_write(UC_ARM64_REG_SP,SCRATCH + 0xf000);u.reg_write(UC_ARM64_REG_LR,SCRATCH)
        for i,value in enumerate(args):u.reg_write(UC_ARM64_REG_X0+i,value)
        u.emu_start(image.address(name),SCRATCH,count=2000000)
        assert state['exit'] is not None or u.reg_read(UC_ARM64_REG_PC)==SCRATCH,(case,'budget exhausted')
        return u.reg_read(UC_ARM64_REG_X0)
    if case in ('recognition-cutoff','finalizing-window','finalizing-expired'):
        state['time']=56000000 if case=='finalizing-window' else 57000000 if case=='finalizing-expired' else 55000000
        if case!='recognition-cutoff':put(image.address('return_state','/apps/os/gpu.c'),1)
        invoke('os_cpu_return_supervise')
        # Past its cutoff the supervisor notes the progress site and requests the DEADLINE stop (target 4); inside
        # the GPU's finalizing window it requests none.
        assert state['exit'] is None,(case,state)
        stopping=invoke('os_stop_requested')&0xffffffff,get(image.address('target','/apps/os/cpu-return.c'))
        assert stopping==((0,0) if case=='finalizing-window' else (1,4)),(case,stopping)
        if 'os_cpu_return_watchdog' in image.symbols:assert get(0x0205000c)==0x14af
        assert not invoke('os_gpu_return_ready') and not state['requests'] and not state['suspended']
        rows.append({'name':case,'passed':True,'stop':stopping})
        continue
    if case=='late-finalizer':state['time']=55000000
    result=invoke('os_gpu_retire') if zero_jobs else invoke('os_gpu_queue_return',6 if case=='sequence-mismatch' else 7)
    success=case in ('opened','thermal-parked','begin-expired','no-completed-job','thermal-parked-no-jobs','render-only','compute-and-render')

    assert bool(result)==success and state['suspended']==int(success),(case,result,state)
    assert bool(invoke('os_gpu_return_ready'))==success
    if success:
        raw=bytes(u.mem_read(image.address('os_gpu_return_report'),96))
        assert struct.unpack('<8Q',raw[:64])==(0x3152475033333741,report_version,64,epoch,generation,render_jobs + (0 if zero_jobs else 7),63,report_value)
        assert struct.unpack_from('<4Q',raw,64)==(19,7,3,1000030), 'Counters must be copied after suspension'
        (a.output/(case+'-gpu-report.bin')).write_bytes(raw)
        text=b'MODEL ONLY GPU application output\n';u.mem_write(SCRATCH + 0x1000,text)
        state['time']=57000000 if case=='begin-expired' else 56000000
        if case!='begin-expired':invoke('os_cpu_return_supervise')
        # ss_finish's record is the one admission published (os_result_memory, apps/os/application.c), here in scratch.
        result_address=SCRATCH + 0x4000
        put(image.address('published','/apps/os/application.c'),result_address,8)
        put(image.address('published_capacity','/apps/os/application.c'),len(text),8)
        fixed=image.address('ss_result_record')   # names the published record (status SS_RESULT_PUBLISHED)
        sf(fixed,'ss_result','magic',0x31544c5553455241,8);sf(fixed,'ss_result','status',3,8)
        sf(result_address,'ss_result','magic',0x31544c5553455241,8)
        sf(result_address,'ss_result','status',1,8)
        sf(result_address,'ss_result','payload_bytes',len(text),8)
        invoke('os_cpu_return_begin',SCRATCH + 0x1000,len(text))
        assert state['exit']==(0x738 if case=='begin-expired' else None),(case,state)
        assert bool(invoke('os_stop_requested'))==(case!='begin-expired')
        (a.output/(case+'-result.bin')).write_bytes(u.mem_read(result_address,56))
        assert state['requests']==([] if parked else [2])+[enums['PVR_GPU_SERVICE_PARK']]
    else:assert get(image.address('os_gpu_return_report'),8)==0
    rows.append({'name':case,'passed':True,'requests':state['requests'],'worker_suspensions':state['suspended']})
save(a.output/'results.json',{'physical_access':False,'cases':rows,'image_sha256':identity})
print('PASS linked GPU queue return:',len(rows),'cases')
