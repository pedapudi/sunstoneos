#!/usr/bin/env python3
"""Run the queue-add application against a strict host queue and injected failures."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--build', '{output}']]
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--build', type=Path, required=True)
p.add_argument('--cc', default='clang')
sys.path.insert(0, str(Path(__file__).resolve().parent))
a = p.parse_args()
a.build.mkdir(parents=True, exist_ok=True)
generated = a.build / 'generated'
subprocess.run([sys.executable, str(ROOT/'tools/sunstone-manifest.py'), 'emit',
                '--manifest', str(ROOT/'apps/queue-add/manifest.json'), '--output', str(generated)], check=True)
fixture = r'''
#include "queue_add-app.h"
#include "gpu_queue.h"
#include <assert.h>
#include <setjmp.h>
#include "host_rtos.h"
#include <stdlib.h>
#include <string.h>
static jmp_buf done;
#ifndef QUEUE_ADD_JOBS
#define QUEUE_ADD_JOBS 1u
#endif
static unsigned mode, fail_at, creates, submits, waits, closes, terminal, progress, attempts, delays;
static uint32_t input[130], output[67];
static unsigned acquires;
int ss_memory_acquire(uint64_t bytes, unsigned access, void **base)
{
    /* The input, which the CPU fills and the GPU reads, then the output, which the GPU writes and the CPU only reads. */
    if(!acquires++) { assert(bytes == 520 && access == (SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_GPU_READ)); *base = input; }
    else { assert(bytes == 260 && access == (SS_MEMORY_READ | SS_MEMORY_GPU_WRITE)); *base = output; }
    return SS_MEMORY_OK;
}
int gpu_queue_context_create(const struct gpu_queue_context_config *c, uint32_t ticks,
                            struct gpu_queue_context *ctx, struct gpu_queue_lease_info *info)
{
    ++creates;
    assert(ticks && c->lease_count == 2 && c->job_us == 200000);
    assert(c->program->abi == GPU_QUEUE_ABI_GRID_INLINE && c->program->coefficients == 3);
    assert(c->program->local_size[0] == 32 && c->program->code_bytes > 0);
    assert(c->lease[0].address == (uintptr_t)output && c->lease[1].address == (uintptr_t)input);
    assert(!c->lease[0].bytes && !c->lease[1].bytes);   /* the whole allocation */
    if(mode == 2) return GPU_QUEUE_REFUSED;
    *ctx = (struct gpu_queue_context){.generation=19, .client=0};
    info[0] = (struct gpu_queue_lease_info){.address=(uintptr_t)output, .bytes=2097152};
    info[1] = (struct gpu_queue_lease_info){.address=(uintptr_t)input, .bytes=2097152};
    if(mode == 3) ++info[0].address;
    return GPU_QUEUE_OK;
}
int gpu_queue_submit(struct gpu_queue_context ctx, const struct gpu_queue_job *j)
{
    ++attempts;
    if(submits == waits) ++submits;
    assert(ctx.generation == 19 && j->sequence == submits && j->bindings == 2 && j->argument_bytes == 4);
    assert(creates == 1 && !closes && waits + 1 == submits && submits <= QUEUE_ADD_JOBS);
    assert(j->groups[0] == 3 && j->groups[1] == 1 && j->groups[2] == 1);
    assert(!j->reserved && !j->not_after_us);
    assert(j->binding[0].lease == 0 && j->binding[1].lease == 1);
    assert(j->binding[0].sync_bytes == 260 && j->binding[1].sync_bytes == 520);
    for(unsigned i=0;i<2;++i) assert(!j->binding[i].address && !j->binding[i].sync_offset && !j->binding[i].reserved);
    assert(j->arguments[0] == 65 && !j->arguments[1] && !j->arguments[2] && !j->arguments[3]);
    if(submits == fail_at) {
        if(mode == 4 || mode == 16 || mode == 17 || ((mode == 15 || mode == 18) && delays < 3))
            return GPU_QUEUE_PARKED;
        if(mode == 18) return GPU_QUEUE_REFUSED;
    }
    for(unsigned i=0;i<65;++i) {
        unsigned at=(i+j->sequence-1)%65;
        assert(input[i] == UINT32_MAX-3u*at && input[65+i] == 7u*at+9u);
        if(mode != 10 || submits != fail_at) output[i] = input[i] + input[65+i];
    }
    if(mode == 6 && submits == fail_at) ++output[64];
    if(submits == fail_at) {
        if(mode == 4) return GPU_QUEUE_PARKED;
        if(mode == 11) return GPU_QUEUE_BUSY;
        if(mode == 12) return GPU_QUEUE_REFUSED;
        if(mode == 13) return GPU_QUEUE_FAULT;
        if(mode == 14) return GPU_QUEUE_TIMEOUT;
    }
    return GPU_QUEUE_OK;
}
int gpu_queue_wait(struct gpu_queue_context ctx, struct gpu_queue_record *r, uint32_t ticks)
{
    ++waits;assert(ctx.generation == 19 && ticks);
    assert(submits == waits && waits <= QUEUE_ADD_JOBS);
    *r=(struct gpu_queue_record){.sequence=mode == 8 && waits == fail_at ? waits+1 : waits,
        .result=mode == 9 && waits == fail_at ? GPU_QUEUE_FAULT : GPU_QUEUE_OK,
        .kick_to_done_us=100+waits};
    return mode == 5 && waits == fail_at ? GPU_QUEUE_TIMEOUT : GPU_QUEUE_OK;
}
int gpu_queue_close(struct gpu_queue_context ctx, uint32_t ticks)
{
    ++closes;assert(ctx.generation == 19 && ticks);
    assert(submits == QUEUE_ADD_JOBS && waits == QUEUE_ADD_JOBS);
    return mode == 7 ? GPU_QUEUE_FAULT : GPU_QUEUE_OK;
}
/* The application's own delay calls, counted and checked, then run on the real kernel. */
void __real_vTaskDelay(TickType_t n);
void __wrap_vTaskDelay(TickType_t n) { assert(n == 1);++delays;__real_vTaskDelay(n); }
int ss_live(void) { return mode == 16 && delays == 2 ? -1 : 1; }
void ss_progress(void) { ++progress; }
_Noreturn void ss_fail(uint32_t detail) { terminal=detail;longjmp(done,1); }
_Noreturn void ss_finish(const void *data, size_t bytes)
{
    assert(bytes == 48);
    const uint32_t *r=data;
    assert(r[0] == QUEUE_ADD_JOBS && r[1] == 65 && r[2] == 8840 && r[3] == QUEUE_ADD_JOBS);
    for(unsigned i=0;i<8;++i) assert(r[4+i] == (i<QUEUE_ADD_JOBS ? 101+i : 0));
    terminal=0;longjmp(done,1);
}
static void scenario(void *arg)
{
    char **argv = arg;mode=(unsigned)strtoul(argv[1],0,10);fail_at=(unsigned)strtoul(argv[2],0,10);
    assert(fail_at >= 1 && fail_at <= QUEUE_ADD_JOBS);
    struct ss_grant g={.devices=SS_DEVICE_GPU};
    output[65]=0x12345678;output[66]=0x87654321;
    if(mode == 1) g.devices=0;
    if(!setjmp(done)) queue_add_main(&g);
    unsigned expected=mode <= 7 ? mode : mode == 10 ? 6 : 5;
    if(mode == 4 || mode == 16 || mode == 17) expected=0x400u | (fail_at << 4) | GPU_QUEUE_PARKED;
    if(mode >= 11 && mode <= 14) {
        unsigned result=mode == 11 ? GPU_QUEUE_BUSY : mode == 12 ? GPU_QUEUE_REFUSED :
                        mode == 13 ? GPU_QUEUE_FAULT : GPU_QUEUE_TIMEOUT;
        expected=0x400u | (fail_at << 4) | result;
    }
    if(mode == 15) expected=0;
    if(mode == 18) expected=0x400u | (fail_at << 4) | GPU_QUEUE_REFUSED;
    unsigned expected_submits=mode == 0 || mode == 7 || mode == 15 ? QUEUE_ADD_JOBS : mode >= 4 ? fail_at : 0;
    unsigned expected_waits=mode == 4 || (mode >= 11 && mode != 15) ? fail_at-1 : expected_submits;
    assert(terminal == expected && creates == (mode != 1));
    assert(submits == expected_submits && waits == expected_waits);
    assert(closes == (mode == 0 || mode == 7 || mode == 15));
    assert(progress == submits + delays && attempts == submits + delays);
    assert(delays == (mode == 4 || mode == 17 ? 500 : mode == 16 ? 2 : mode == 15 || mode == 18 ? 3 : 0));
    assert(output[65] == 0x12345678 && output[66] == 0x87654321);
}
int main(int argc, char **argv)
{
    assert(argc == 3);
    host_rtos_run(scenario, argv, 2, 10000000);
    return 0;
}
'''
(a.build/'fixture.c').write_text(fixture)
import host_rtos
from harness import environment
flags=['-std=c11','-Wall','-Wextra','-Werror','-I'+str(ROOT/'include'),'-I'+str(generated)]
cases=[]
case_names=['success-with-partial-workgroup-and-unsigned-wrap','missing-device','create-refused',
            'lease-address-mismatch','submit-parked','wait-timeout','wrong-output','close-fault',
            'wrong-completion-sequence','fault-completion','stale-output',
            'submit-busy','submit-refused','submit-fault','submit-timeout',
            'parked-then-ready','parked-session-ended','parked-tick-wrap-deadline','parked-then-refused']
link=['-Wl,--wrap=vTaskDelay']
def run_case(binary,mode,fail_at):
    done=subprocess.run([str(binary),str(mode),str(fail_at)],capture_output=True,text=True,
                        env={**environment(),'ASAN_OPTIONS':'detect_leaks=0'})
    return done.returncode
for jobs,definitions in [(1,[]),(8,['QUEUE_ADD_JOBS=8'])]:
    # Kernel objects are compiled per build directory: the wrap case starts the tick near
    # the 64-bit limit (configINITIAL_TICK_COUNT), so it has its own.
    binary=host_rtos.build(a.build/'kernel',[a.build/'fixture.c',ROOT/'apps/queue-add/main.c'],
                           'queue-add-'+str(jobs),defines=definitions,includes=[generated],link=link)
    wrap=host_rtos.build(a.build/'kernel-wrap',[a.build/'fixture.c',ROOT/'apps/queue-add/main.c'],
                         'queue-add-wrap-'+str(jobs),defines=definitions+['configINITIAL_TICK_COUNT=(UINT64_MAX-100)'],
                         includes=[generated],link=link)
    injected=[(mode,1) for mode in range(19)]
    if jobs == 8:injected += [(mode,8) for mode in (4,5,6,8,9,10,11,12,13,14,15,16,17,18)]
    for mode,fail_at in injected:
        assert run_case(wrap if mode == 17 else binary,mode,fail_at)==0,(jobs,mode,fail_at)
        cases.append({'case':case_names[mode],'jobs':jobs,'injection_job':fail_at if mode >= 4 and mode != 7 else None})
    subprocess.run([a.cc,*flags,*['-D'+d for d in definitions],'--target=aarch64-none-elf','-ffreestanding','-mgeneral-regs-only',
                    '-I'+str(host_rtos.KERNEL/'include'),'-I'+str(host_rtos.KERNEL/'portable/GCC/ARM_AARCH64_SRE'),
                    '-c',str(ROOT/'apps/queue-add/main.c'),'-o',str(a.build/('queue-add-'+str(jobs)+'.o'))],check=True)
# Negative control: a wait that ignores the session end must fail the parked-session-ended case.
mutant=host_rtos.mutated(a.build,'apps/queue-add/main.c','ss_live() < 0 || ','0 || ')
control=host_rtos.build(a.build/'kernel',[a.build/'fixture.c',mutant],'queue-add-control',includes=[generated,ROOT/'apps/queue-add'],
                        link=link,flags=['-w'])
assert run_case(control,16,1)!=0,'control passed'
for jobs in (0,9):
    refused=subprocess.run([a.cc,*flags,'-I'+str(host_rtos.KERNEL/'include'),'-I'+str(host_rtos.KERNEL/'portable/GCC/ARM_AARCH64_SRE'),'-DQUEUE_ADD_JOBS='+str(jobs),'-c',str(ROOT/'apps/queue-add/main.c'),
                            '-o',str(a.build/'invalid-jobs.o')],capture_output=True,text=True)
    assert refused.returncode and 'one to eight serial jobs' in refused.stderr
    cases.append({'case':'invalid-job-count-refused','jobs':jobs})
result={'schema':'sunstone-queue-add-host-v2','physical_access':False,'cases':cases,
    'scope':'Application calls and error handling; queue callbacks model GPU completion, not device execution.'}
(a.build/'result.json').write_text(json.dumps(result,indent=2)+'\n')
print(json.dumps({'schema':result['schema'],'physical_access':False,'cases':len(cases)}))
