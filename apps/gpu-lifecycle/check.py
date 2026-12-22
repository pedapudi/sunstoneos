#!/usr/bin/env python3
"""Check lifecycle application calls, failure stops and complete payload decoding."""
import argparse
import importlib.util
import json
import os
from pathlib import Path
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--build', type=Path, required=True)
p.add_argument('--cc', default='/usr/bin/clang-21')
a = p.parse_args()
a.build.mkdir(parents=True, exist_ok=True)
generated = a.build / 'generated'
generated.mkdir(parents=True, exist_ok=True)
(generated/'FreeRTOS.h').write_text('#include <stdint.h>\ntypedef uint64_t TickType_t;\n')
(generated/'task.h').write_text('TickType_t xTaskGetTickCount(void);\nvoid vTaskDelay(TickType_t);\n')
(generated/'errno.h').write_text('#define ENOENT 2\n')
fixture = r'''
#include "sunstone_app.h"
void gpu_lifecycle_main(void);
#include "gpu_queue.h"
#include "gpu_queue_dispatch_probe.h"
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static jmp_buf done;
static unsigned mode, fail_at, creates, submits, waits, closes, opens, recovers, releases, peers, terminal;
static unsigned accepted, terminal_value;
static uint32_t input[130], output[67];
static uint64_t ticks;
static unsigned attempts, delays;
static uint64_t counter_ticks=2400;
static unsigned idle_waits;
int ss_main_task(unsigned priority,uint32_t stack_bytes,uint32_t affinity){(void)priority;(void)stack_bytes;(void)affinity;return 0;}
int ss_progress_window(uint64_t window_us){(void)window_us;return 0;}
void gpu_queue_peer_main(void) {}
void gpu_queue_peer_release(void) {assert(submits==1 && !releases);++releases;}
int gpu_queue_peer_accepted(uint32_t ticks) {assert(ticks==50 && submits==1 && releases==1);accepted=mode!=14;return accepted;}
int gpu_queue_peer_wait(uint32_t ticks) {assert(ticks==4000 && releases==1);++peers;return mode!=11;}
/* The peer saw the recovery's reset and resubmitted once (apps/gpu-queue-peer/main.c). */
unsigned gpu_queue_peer_resets(void) {assert(peers==1);return GPU_LIFECYCLE_RECOVERY || mode==26;}
#ifdef SUNSTONE_GPU_LIFECYCLE_RATES
#include "accel-rates.h"
static unsigned samples, active, handoff;
static const unsigned after[]={1,4,7,7,10};
int ss_file_open(const char *name,unsigned flags)
{assert(!strcmp(name,"/input/rates") && flags==SS_FILE_READ);return mode<23?-ENOENT:7;}
long ss_file_read(int fd,uint64_t off,void *data,size_t size)
{assert(fd==7 && !off && size==2);*(char *)data=mode==23?'H':mode==25?'X':'L';return 1;}
int ss_file_close(int fd){assert(fd==7);return 0;}
int ss_clock_ready(void)
{return mode!=32 && !(mode==34 && waits==4) && (mode!=24 || ticks>=3);}
int ss_throttled(void)
{return mode==33 || (mode==23 && ticks<3) || (mode==30 && waits==4);}
void ss_activity_begin(void)
{
 assert(ss_clock_ready() && !ss_throttled() && !idle_waits && !submits);
 assert(!active && (mode>=23)==!handoff);active=1;
}
void ss_activity_end(int success){assert(active && success && closes);active=0;}
int accel_perf_sample(unsigned request,struct accel_perf_sample *r,void (*work)(void))
{
 if(!r){assert(!request && !work && mode<23 && !handoff);++handoff;return 1;}
 unsigned middle=mode==23?1:2, requests[]={0,middle,0,1,0};
 assert(active && !handoff && work && peers==1 && !closes && !opens && samples<5);
 assert(waits==submits && waits==after[samples] && request==requests[samples]);
 unsigned low=middle==2 && (samples==1 || samples==2);
 ++samples;
 if(mode==27 && fail_at==samples)return 6;
 if(mode==29 && fail_at==samples)low=!low;
 *r=(struct accel_perf_sample){10,20,low?600:1008,low?800:960,samples,16,request,31};
 return 1;
}
#endif
static unsigned acquires;
int ss_memory_acquire(uint64_t bytes,unsigned access,void **base)
{
 /* The input, which the CPU fills and the GPU reads, then the output, which the GPU writes and the CPU only reads. */
 if(!acquires++){assert(bytes==520 && access==(SS_MEMORY_READ|SS_MEMORY_WRITE|SS_MEMORY_GPU_READ));*base=input;}
 else{assert(bytes==260 && access==(SS_MEMORY_READ|SS_MEMORY_GPU_WRITE));*base=output;}
 return SS_MEMORY_OK;
}
int gpu_queue_context_create(const struct gpu_queue_context_config *c,uint32_t ticks,
 struct gpu_queue_context *ctx,struct gpu_queue_lease_info *info)
{
 ++creates;assert(ticks==4000 && c->job_us==200000 && c->lease_count==2);
 assert(c->program->abi==GPU_QUEUE_ABI_GRID_INLINE&&c->program->local_size[0]==32);
 assert(c->lease[0].address==(uintptr_t)output && c->lease[1].address==(uintptr_t)input);
 if(mode==2)return GPU_QUEUE_REFUSED;
 *ctx=(struct gpu_queue_context){.generation=19};
 info[0]=(struct gpu_queue_lease_info){.address=(uintptr_t)output};
 info[1]=(struct gpu_queue_lease_info){.address=(uintptr_t)input};
 if(mode==3)++info[0].address;
 return GPU_QUEUE_OK;
}
int gpu_queue_submit(struct gpu_queue_context ctx,const struct gpu_queue_job *j)
{
 assert(counter_ticks>=2400+24000000 && idle_waits==2);
 ++attempts;if(submits==waits)++submits;assert(ctx.generation==19 && j->sequence==submits && j->bindings==2 && j->argument_bytes==4);
 assert(j->groups[0]==3 && j->groups[1]==1 && j->groups[2]==1 && !j->not_after_us);
 assert(j->binding[0].sync_bytes==260 && j->binding[1].sync_bytes==520);
 if(submits==fail_at){
  if(mode==4 || mode==28 || mode==17 || ((mode==15 || mode==18) && delays<3))return GPU_QUEUE_PARKED;
  if(mode==18)return GPU_QUEUE_REFUSED;
 }
 for(unsigned i=0;i<65;++i){unsigned at=(i+j->sequence-1)%65;
  assert(input[i]==UINT32_MAX-3u*at && input[65+i]==7u*at+9u);
  if(!(mode==12 && submits==fail_at))output[i]=input[i]+input[65+i];}
 if(mode==6 && submits==fail_at)++output[64];
 return mode==4 && submits==fail_at?GPU_QUEUE_PARKED:GPU_QUEUE_OK;
}
int gpu_queue_wait(struct gpu_queue_context ctx,struct gpu_queue_record *r,uint32_t ticks)
{
 ++waits;assert(ctx.generation==19 && ticks==4000 && waits==submits);
 *r=(struct gpu_queue_record){.sequence=waits,.kick_to_done_us=100+waits};
 if(mode==31 && waits==fail_at)r->kick_to_done_us=0;
 if(mode==5 && waits==fail_at)return GPU_QUEUE_TIMEOUT;
 if(mode==13 && waits==fail_at)++r->sequence;
 if(GPU_LIFECYCLE_RECOVERY && waits==1){r->result=GPU_QUEUE_FAULT;r->detail=GPU_QUEUE_HANG;
  if(!mode)r->reserved=18;
  if(mode==22)r->reserved=GPU_QUEUE_PEER_UPDATE_AFTER_SEAL|18;
  if(mode==9)r->detail=GPU_QUEUE_RESET;return GPU_QUEUE_FAULT;}
 r->result=GPU_QUEUE_OK;return GPU_QUEUE_OK;
}
int gpu_queue_close(struct gpu_queue_context ctx,uint32_t ticks)
{assert(ctx.generation==19 && ticks==4000);++closes;return mode==7 && closes==fail_at?GPU_QUEUE_FAULT:GPU_QUEUE_OK;}
int gpu_queue_open(struct gpu_queue_context ctx,uint32_t ticks)
{assert(ctx.generation==19 && ticks==4000 && closes==opens+1);++opens;return mode==8 && opens==fail_at?GPU_QUEUE_FAULT:GPU_QUEUE_OK;}
int gpu_queue_recover(struct gpu_queue_context ctx,uint32_t ticks)
{assert(ctx.generation==19 && ticks==4000 && waits==1 && !recovers);++recovers;return mode==10?GPU_QUEUE_FAULT:GPU_QUEUE_OK;}
uint64_t xTaskGetTickCount(void){return ticks;}
void vTaskDelay(uint64_t n){assert(n==1);ticks+=n;++delays;}
uint64_t ss_counter_ticks(void){return mode==21 && idle_waits?2376:counter_ticks;}
void ss_usb_wait(uint32_t us)
{
#ifdef SUNSTONE_GPU_LIFECYCLE_RATES
 assert(active);
#endif
 assert(creates==1 && !submits && us==(idle_waits?750000:1000000));
 counter_ticks+=(uint64_t)(idle_waits?us:250000)*24;++idle_waits;}
void ss_progress(void) {}
_Noreturn void ss_fail(uint32_t detail){terminal=detail;longjmp(done,1);}
_Noreturn void ss_fail_value(uint32_t detail,uint32_t value)
{terminal=detail;terminal_value=value;longjmp(done,1);}
_Noreturn void ss_finish(const void *data,size_t bytes)
{
 const uint32_t *r=data;assert(bytes==(mode>=23?168:88) && r[0]==0x314c5047 && r[6]==8840 && r[10]==1 && r[11]==65);
 if(GPU_LIFECYCLE_RECOVERY){
  assert(r[1]==(mode==22?4u:mode?2u:3u) && r[2]==2 && r[3]==1 && r[4]==1 && r[5]==2);
  assert(r[7]==GPU_QUEUE_FAULT && r[8]==GPU_QUEUE_HANG && r[9]==1);
  assert(r[12]==102 && r[13]==(r[1]>=3?17u:0u));
  for(unsigned i=14;i<22;++i)assert(!r[i]);
 }
#ifdef SUNSTONE_GPU_LIFECYCLE_RATES
 else if(mode>=23){
  assert(!active && samples==5 && r[1]==mode-18 && r[2]==1 && r[3]==1 && r[4]==10 && r[5]==10);
  assert(closes==1 && !opens && !recovers && waits==10);
 }
#endif
 else{assert(r[1]==1 && r[2]==10 && r[3]==10 && r[4]==10 && r[5]==10 && !r[7] && !r[8] && !r[9]);for(unsigned i=0;i<10;++i)assert(r[12+i]==101+i);}
 assert(fwrite(data,1,bytes,stdout)==bytes);
 terminal=0;longjmp(done,1);
}
int main(int argc,char **argv)
{
 assert(argc==3);mode=strtoul(argv[1],0,10);fail_at=strtoul(argv[2],0,10);
 output[65]=0x12345678;output[66]=0x87654321;
 if(mode==17)ticks=UINT64_MAX-100;
 if(mode==20)counter_ticks=UINT64_MAX-100;
 if(!setjmp(done))gpu_lifecycle_main();
#if GPU_LIFECYCLE_FAIL_AFTER_SUBMIT
 if(!mode){assert(terminal==0x770 && terminal_value==0x47505501 && creates==1 &&
  submits==1 && accepted==1 && releases==1 && !waits && !closes && !opens && !recovers);
  return 0;}
#endif
#ifdef SUNSTONE_GPU_LIFECYCLE_RATES
 if(mode>=23){
  assert(!opens && !recovers && attempts==submits);
  if(mode==32 || mode==33){
   assert(terminal==16 && delays==500 && !active && !idle_waits && !submits && !samples);
   return 0;
  }
  assert(delays==(mode==23 || mode==24?3u:0u));
  if(mode==23 || mode==24)assert(!terminal && closes==1);
  else{
   assert(!closes);
   if(mode==25)assert(terminal==15 && !creates);
   if(mode==26)assert(terminal==14 && waits==1 && !samples);
   if(mode==27)assert(terminal_value==(fail_at<<24 | 6u<<16));
   if(mode==27 || mode==29)assert(terminal==15 && samples==fail_at && submits==after[samples-1]);
   if(mode==28)assert(terminal==4 && submits==fail_at && waits==submits-1);
   if(mode==31)assert(terminal==5 && submits==4 && samples==1);
   if(mode==30 || mode==34)assert(terminal==4 && submits==4 && samples==2);
  }
  return 0;
 }
#endif
 unsigned expected=mode==22?0:mode>=20?13:mode==15?0:mode>=17?4:mode;
 if(mode==5)expected=GPU_LIFECYCLE_RECOVERY && fail_at==1?9:5;
 if(mode==12)expected=6;if(mode==13)expected=GPU_LIFECYCLE_RECOVERY && fail_at==1?9:5;
 if(mode==14)expected=12;
 assert(terminal==expected && creates==1);
 if(!mode || mode==15 || mode==22){assert(submits==(GPU_LIFECYCLE_RECOVERY?2:10) && waits==submits);assert(closes==(GPU_LIFECYCLE_RECOVERY?1:10));assert(opens==(GPU_LIFECYCLE_RECOVERY?0:9));assert(recovers==GPU_LIFECYCLE_RECOVERY && releases==1 && peers==1);}
 if(mode==4 || mode==28 || mode==17 || mode==18)assert(submits==fail_at && waits==submits-1);
 if(mode==20 || mode==21)assert(!submits && !waits && idle_waits==(mode==20?0:1));
 if(mode==5 || mode==6 || mode==12 || mode==13)assert(submits==fail_at && waits==fail_at);
 if(mode==7)assert(closes==fail_at);
 if(mode==8)assert(opens==fail_at && submits==fail_at);
 if(mode==9 || mode==10)assert(submits==1 && !closes);
 if(mode==11)assert(peers==1 && !closes);
 assert(attempts==submits+delays);
 assert(delays==(mode==4 || mode==17?500:mode==15 || mode==18?3:0));
 assert(output[65]==0x12345678 && output[66]==0x87654321);return 0;
}
'''
(a.build/'fixture.c').write_text(fixture)
flags=['-std=c11', '-Wall', '-Wextra', '-Werror', '-I'+str(ROOT/'include'),
       '-I'+str(generated), '-I'+str(ROOT/'apps/thermal-perf'), '-I'+str(ROOT/'apps/gpu-queue-peer'), '-DGPU_LIFECYCLE_PEER=1']
cases=[]
payloads={}
for recovery in (0, 1):
    definitions=['-DGPU_LIFECYCLE_RECOVERY='+str(recovery)]
    if not recovery: definitions.append('-DSUNSTONE_GPU_LIFECYCLE_RATES=1')
    binary=a.build/('lifecycle-'+str(recovery))
    subprocess.run([a.cc,*flags,*definitions,'-fsanitize=address,undefined','-fno-sanitize-recover=all',
                    str(a.build/'fixture.c'),str(ROOT/'apps/gpu-lifecycle/main.c'),'-o',str(binary)],check=True)
    selected=[(mode,1) for mode in ((0,2,3,4,5,6,7,8,11,13,15,17,18,20,21) if not recovery else (0,2,3,4,5,7,9,10,11,13,14,15,17,18,20,21,22))]
    selected += ([(mode,10) for mode in (4,5,6,7,12,13,15,17,18)] + [(8,9)] if not recovery else [(mode,2) for mode in (4,5,6,13,15,17,18)])
    if not recovery:
        selected += [(23,1),(24,1),(25,1),(26,1),(28,5),(30,1),(31,4),(32,1),(33,1),(34,1)]
        selected += [(mode,at) for mode in (27,29) for at in range(1,6)]
    for mode,at in selected:
        run=subprocess.run([str(binary),str(mode),str(at)],check=True,stdout=subprocess.PIPE,env={**os.environ,'ASAN_OPTIONS':'detect_leaks=0'})
        if run.stdout:
            payloads[struct.unpack_from('<I',run.stdout,4)[0]]=run.stdout
        cases.append({'recovery':bool(recovery),'injected_failure':mode,'at':at})
    subprocess.run([a.cc,*flags,*definitions,'--target=aarch64-none-elf','-ffreestanding','-mgeneral-regs-only',
                    '-c',str(ROOT/'apps/gpu-lifecycle/main.c'),'-o',str(a.build/('lifecycle-'+str(recovery)+'.o'))],check=True)
binary=a.build/'lifecycle-failure-return'
subprocess.run([a.cc,*flags,'-DGPU_LIFECYCLE_RECOVERY=0','-DGPU_LIFECYCLE_FAIL_AFTER_SUBMIT=1',
                '-fsanitize=address,undefined','-fno-sanitize-recover=all',
                str(a.build/'fixture.c'),str(ROOT/'apps/gpu-lifecycle/main.c'),'-o',str(binary)],check=True)
for mode in (0,2,4,14):
    subprocess.run([str(binary),str(mode),'1'],check=True,env={**os.environ,'ASAN_OPTIONS':'detect_leaks=0'})
    cases.append({'failure_return':True,'injected_failure':mode,'at':1})
spec=importlib.util.spec_from_file_location('lifecycle_host',ROOT/'apps/gpu-lifecycle/host.py')
host=importlib.util.module_from_spec(spec);spec.loader.exec_module(host)
decoder_cases=0
assert set(payloads)=={1,2,3,4,5,6}
for mode in (5,6):
    raw=payloads.pop(mode)
    decoded=host.decode(raw);decoder_cases+=1
    assert decoded['middle_mode']==('high' if mode==5 else 'low')
    assert decoded['warmup_us']==101 and decoded['solo_kick_to_done_us']==[list(range(i,i+3)) for i in (102,105,108)]
    for offset in (4,8,12,16,36,40,88,95,96,98,100,101,102,103,167):
        changed=bytearray(raw)
        changed[offset]^=0x80
        try:host.decode(changed)
        except ValueError:decoder_cases+=1
        else:raise AssertionError(('accepted changed GPU rate field',mode,offset))
    for changed in (raw[:88],raw[:-1],raw+b'0'):
        try:host.decode(changed)
        except ValueError:decoder_cases+=1
        else:raise AssertionError('accepted changed rate payload length')
for mode,raw in payloads.items():
    words=list(struct.unpack('<22I',raw))
    decoded=host.decode(raw);decoder_cases+=1
    assert decoded['mode']==mode and decoded.get("pending_peer_us")== (17 if mode>=3 else None)
    assert decoded.get("peer_update_after_seal")== (True if mode==4 else None)
    for index in range(12):
        changed=words.copy();changed[index]^=0x100
        try:host.decode(struct.pack('<22I',*changed))
        except ValueError:decoder_cases+=1
        else:raise AssertionError(('accepted changed field',mode,index))
    for index in range(12,22):
        changed=words.copy();changed[index]=200000 if mode==1 or index==12 or (mode>=3 and index==13) else 1
        try:host.decode(struct.pack('<22I',*changed))
        except ValueError:decoder_cases+=1
        else:raise AssertionError(('accepted changed timing',mode,index))
    for changed in (raw[:-1],raw+b'\0'):
        try:host.decode(changed)
        except ValueError:decoder_cases+=1
        else:raise AssertionError('accepted changed payload length')
result=dict(physical_access=False,application_cases=cases,decoder_cases=decoder_cases,
            scope='Application control flow and payload format; queue callbacks model GPU completion.')
(a.build/'result.json').write_text(json.dumps(result,indent=2)+'\n')
print(json.dumps(dict(application_cases=len(cases),decoder_cases=decoder_cases,physical_access=False)))
