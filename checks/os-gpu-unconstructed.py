#!/usr/bin/env python3
"""Run the actual application finish with an unconstructed GPU.

The boot record, the published result record, the clock and the current task are modeled. The linked finish
(ss_finish, apps/os/application.c), GPU quiescence and retirement, result writer and receipt producer execute.
A GPU whose constructor never ran must return an untouched receipt that names this boot (os_boot). A finish from
another task, without a published result record, with the GPU's client bound, or with any nonzero GPU state must
refuse before device or worker callbacks. Firmware, scheduling and physical recovery remain outside this check.
"""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import struct
from elftools.elf.elffile import ELFFile
from elf_image import Image
from harness import machine as harness_machine, hook_addresses, instruction_sites, RESULT_SVC, refused, save, skip_crumbs, map_segments
from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM
from unicorn.arm64_const import UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2, UC_ARM64_REG_PC, UC_ARM64_REG_LR, UC_ARM64_REG_SP

ROOT=Path(__file__).resolve().parents[1]
SCRATCH = 0x50000000

GATE_RUNS = [['--image', '{elf:ret-gpu}', '--output', '{output}']]
spec=importlib.util.spec_from_file_location('gpu_return_rules',ROOT/'apps/os/gpu-return.py')
decoder=importlib.util.module_from_spec(spec);spec.loader.exec_module(decoder)


def require(ok,reason):
    if not ok:raise ValueError(reason)


def run_image(path,output):
    image=Image(path,{'os_boot','a733_gpu_platform'})
    private=[]
    with path.open('rb') as stream:
        for cu in ELFFile(stream).get_dwarf_info().iter_CUs():
            unit=cu.get_top_DIE().attributes['DW_AT_name'].value.decode()
            if not unit.endswith('/apps/os/gpu.c'):continue
            for die in cu.iter_DIEs():
                if die.tag!='DW_TAG_variable' or die.attributes.get('DW_AT_name') is None or die.attributes['DW_AT_name'].value!=b'gpu':continue
                typ=die.get_DIE_from_attribute('DW_AT_type')
                private.append((typ.attributes['DW_AT_byte_size'].value,
                    {m.attributes['DW_AT_name'].value.decode():m.attributes['DW_AT_data_member_location'].value
                     for m in typ.iter_children() if m.tag=='DW_TAG_member'}))
    assert len(private)==1,'Private GPU state must be unambiguous'
    gpu_bytes,gpu_fields=private[0]
    # The GPU service reads the application's task from the same handle ss_finish checks (os_application_main_task), so
    # a finish from the main task always names it: there is no case with the application task unknown.
    cases=['never-constructed','wrong-task','no-result-record','bound-gpu-client','nonzero-platform-performance']
    cases += ['nonzero-'+field for field in gpu_fields]
    result_sites=instruction_sites(image.parts,lambda word:word==RESULT_SVC)
    rows=[]
    for case in cases:
        u=harness_machine()
        map_segments(u, image.segments, extra=((SCRATCH, 0x20000),))
        words=[]
        def record_word(machine,address,size,unused):
            words.append((machine.reg_read(UC_ARM64_REG_X0),machine.reg_read(UC_ARM64_REG_X1)))
        hook_addresses(u,result_sites,record_word)
        skip_crumbs(u,image)
        def put(address,value,size=4):u.mem_write(address,int(value).to_bytes(size,'little'))
        def get(address,size=4):return int.from_bytes(u.mem_read(address,size),'little')
        def field(base,typ,name):return base+image.layouts[typ][name]
        gpu=image.address('gpu','/apps/os/gpu.c')
        # The main task's handle, as the OS sets it when it creates the task: the address of its task storage.
        app_task_address=image.address('main_task','/apps/os/application.c');task=image.address('main_task_state','/apps/os/application.c')
        put(app_task_address,task,8)
        assert task,'Image must register an application task'
        # The boot record EL3 admission published (apps/os/admission.c): the receipt names its epoch and generation.
        record=image.address('record','apps/os/admission.c')
        put(field(record,'os_boot','epoch'),123,8);put(field(record,'os_boot','generation'),456,8)
        # The record that admission publishes (os_result_memory, apps/os/application.c), modeled in scratch memory.
        published,capacity=SCRATCH + 0x2000,64
        u.mem_write(published,struct.pack('<7Q',0x31544c5553455241,1,56+capacity,123,456,0,0))
        put(image.address('published','/apps/os/application.c'),0 if case=='no-result-record' else published,8)
        put(image.address('published_capacity','/apps/os/application.c'),capacity,8)
        fixed=image.address('ss_result_record')   # names the published record (status SS_RESULT_PUBLISHED)
        u.mem_write(fixed,struct.pack('<7Q',0x31544c5553455241,1,104,123,456,3,16))
        assert bytes(u.mem_read(gpu,gpu_bytes))==bytes(gpu_bytes),'GPU state must start wholly zero'
        state={'clock_us':1000000,'task':task,'terminal':None,'retire_entries':0,'quiesce_entries':0,'worker_callbacks':[]}
        if case=='wrong-task':state['task']=task+16
        elif case=='bound-gpu-client':put(image.address('os_gpu_client_task','/apps/os/gpu.c'),task,8)
        elif case=='nonzero-platform-performance':put(gpu+gpu_fields['power']+image.layouts['a733_gpu_platform']['perf'],1,1)
        elif case.startswith('nonzero-'):put(gpu+gpu_fields[case.removeprefix('nonzero-')],1,1)
        callbacks=('eTaskGetState','uxQueueMessagesWaiting','pvr_gpu_service_send_epoch',
                   'pvr_gpu_service_collect','a733_gpu_backend_stopped')
        names=['a733_smp_counter','ucPortGetCoreID','xTaskGetCurrentTaskHandle','board_live','os_gpu_queue_quiesce','board_fail','board_fail_at','platform_exit',
               'vTaskSuspend','os_gpu_retire','os_usb_service_retire',*callbacks]
        hooks={image.address(name):name for name in names}
        def ret(value=0):u.reg_write(UC_ARM64_REG_X0,value);u.reg_write(UC_ARM64_REG_PC,u.reg_read(UC_ARM64_REG_LR))
        def hook(machine,address,size,unused):
            name=hooks[address];arg=machine.reg_read(UC_ARM64_REG_X0)
            if name=='a733_smp_counter':ret(state['clock_us']*24)
            elif name=='ucPortGetCoreID':ret(6)         # the application's core: the scheduler port reads it from a user-visible register
            elif name=='xTaskGetCurrentTaskHandle':ret(state['task'])
            elif name=='os_gpu_retire':state['retire_entries']+=1
            elif name=='os_usb_service_retire':
                # The owner may rearm the borrowed receive page immediately.
                assert not words and get(published+40,8)==get(published+48,8)==0
                machine.mem_write(SCRATCH + 0x1000,b'x'*len(payload))
            elif name=='os_gpu_queue_quiesce':state['quiesce_entries']+=1
            elif name=='board_live':ret(1)
            elif name=='board_fail_at':
                # ss_fail enters the located failure boundary directly. Stop
                # before its independent failure-return claim changes result
                # state; retain the exact refusal instead of accepting a park.
                state['failure']={'site':arg,'value':machine.reg_read(UC_ARM64_REG_X1),'caller':machine.reg_read(UC_ARM64_REG_X2)}
                state['terminal']='located-failure';machine.emu_stop()
            elif name=='board_fail':state['terminal']='unlocated-board-fail';machine.emu_stop()
            elif name=='platform_exit':state['terminal']='exit-'+hex(arg);machine.emu_stop()
            elif name=='vTaskSuspend':
                if arg:state['worker_callbacks'].append(name)
                state['terminal']='application-suspended' if not arg else 'worker-suspended';machine.emu_stop()
            else:state['worker_callbacks'].append(name);state['terminal']='unexpected-worker-callback';machine.emu_stop()
        hook_addresses(u,hooks,hook)
        def call(name,*args,terminal=False):
            u.reg_write(UC_ARM64_REG_SP,SCRATCH + 0x1f000);u.reg_write(UC_ARM64_REG_LR,SCRATCH)
            for i,arg in enumerate(args):u.reg_write(UC_ARM64_REG_X0+i,arg)
            # Finish now checks wholly zero GPU state in both generic
            # quiescence and untouched retirement. Bound those byte walks
            # by the exact linked state size as well as fixed call overhead.
            u.emu_start(image.address(name),SCRATCH,count=1000000+24*gpu_bytes)
            assert (state['terminal'] is not None) if terminal else u.reg_read(UC_ARM64_REG_PC)==SCRATCH,(case,name,'execution budget or unexpected terminal')
            return u.reg_read(UC_ARM64_REG_X0)&0xffffffff
        payload=b'GPU-free application result\n' if capacity>=28 else b'GPU-free'
        assert 0<len(payload)<=capacity,(str(path),'fixture payload exceeds registered result capacity')
        u.mem_write(SCRATCH + 0x1000,payload)
        call('ss_finish',SCRATCH + 0x1000,len(payload),terminal=True)
        success=case=='never-constructed'
        result_address=published;receipt=bytes(u.mem_read(image.address('os_gpu_return_report'),64))
        finished=get(image.address('finished','/apps/os/application.c'))
        closing=int(get(image.address('target','/apps/os/cpu-return.c'))!=0)
        passed=not state['worker_callbacks'] and state['retire_entries']<=1 and state['quiesce_entries']<=1
        if success:
            # The finish publishes and suspends its task; it requests no stop (closing stays 0).
            passed=passed and state['retire_entries']==1 and state['quiesce_entries']==1 and state['terminal']=='application-suspended' and finished==1 and closing==0
            if passed:
                result=bytes(u.mem_read(result_address,56+len(payload)))
                assert struct.unpack_from('<7Q',result)==(0x31544c5553455241,1,
                    56+capacity,123,456,1,len(payload))
                assert result[56:]==payload
                assert words==[(int.from_bytes(payload[:4],'little'),len(payload))]
                assert bytes(u.mem_read(SCRATCH + 0x1000,len(payload)))==b'x'*len(payload)
                decoded=decoder.decode(receipt,123,456,require,allow_untouched=True)
                assert decoded=={'jobs':0,'gpu_untouched':True,'device_never_opened':True}
                refused(lambda:decoder.decode(receipt,123,456,require),'not admitted')
                (output/(path.stem+'-'+case+'-receipt.bin')).write_bytes(receipt)
                (output/(path.stem+'-'+case+'-result.bin')).write_bytes(result)
        else:
            detail=0x756 if case in ('wrong-task','no-result-record') else 0x757 if case=='bound-gpu-client' else 0x75e
            failure=state.get('failure',{})
            passed=passed and state['terminal']=='located-failure' and failure.get('site')==(0x80004000|detail) and \
                failure.get('value')==detail and bool(failure.get('caller')) and \
                finished==0 and closing==0 and receipt==bytes(64)
        rows.append(dict(case=case,passed=passed,expected_success=success,payload_bytes=len(payload),result_capacity=capacity,finished=finished,closing=closing,model=state))
    return dict(image=str(path),image_sha256=hashlib.sha256(path.read_bytes()).hexdigest(),cases=rows,passed=all(r['passed'] for r in rows))


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image',type=Path,nargs='+',required=True)
    parser.add_argument('--output',type=Path,required=True)
    args=parser.parse_args();args.output.mkdir(parents=True,exist_ok=False)
    results=[]
    for path in args.image:
        results.append(run_image(path,args.output))
        save(args.output/'results.json',dict(physical_access=False,scope=__doc__,images=results,passed=all(r['passed'] for r in results)))
    assert all(r['passed'] for r in results),[(r['image'],[v['case'] for v in r['cases'] if not v['passed']]) for r in results]
    print('PASS unconstructed GPU finish:',sum(len(r['cases']) for r in results),'cases over',len(results),'images')


if __name__=='__main__':main()
