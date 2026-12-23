#!/usr/bin/env python3
"""Exercise the native DMA diagnostic consumer, host decoder and public C++ ABI."""
import argparse
import importlib.util
import json
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['apps/dma-events/main.c', 'apps/dma-events/report.h',
                'apps/dma-events/host.py', 'apps/os/dma.c', 'include/sunstone_dma.h',
                'checks/control-stop-config/FreeRTOS.h', 'checks/control-stop-config/task.h']


def execute(out, name, source, includes):
    unit, binary = out / (name + '.c'), out / name
    unit.write_text(source)
    command = ['clang-21', '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Wno-unused-function',
               '-fsanitize=address,undefined', *['-I' + str(p) for p in includes], str(unit), '-o', str(binary)]
    subprocess.run(command, check=True)
    result = subprocess.run([str(binary), str(out / (name + '.bin'))], capture_output=True, text=True)
    (out / (name + '.log')).write_text(result.stdout + result.stderr)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    consumer = r'''
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sunstone_app.h"
#include "sunstone_dma.h"
#include "report.h"
#include "task.h"
#define pdMS_TO_TICKS(ms) (ms)
static jmp_buf parked, ended;
static unsigned notified;
TaskHandle_t xTaskGetCurrentTaskHandle(void){return (TaskHandle_t)&ended;}
uint32_t ss_worker_cores(void){return SS_CORES_A55;}
BaseType_t xTaskNotifyGive(TaskHandle_t receiver){
    assert(receiver==xTaskGetCurrentTaskHandle());notified=1;return pdPASS;
}
void vTaskSuspend(TaskHandle_t task){assert(!task && notified);longjmp(parked,1);}
uint32_t ulTaskNotifyTake(BaseType_t clear,TickType_t ticks){(void)clear;(void)ticks;abort();}
void *ss_task_create_static_affinity_set(void (*fn)(void *),const char *name,uint32_t words,void *arg,
    unsigned long priority,void *stack,void *tcb,unsigned long mask){
    assert(mask==SS_CORES_A55 && priority && words && stack && name);
    if(!setjmp(parked))fn(arg);
    assert(notified);return tcb;
}
static uint64_t time_us;
static unsigned selected,site,phase,pending,answered,jobs,snapshots;
static uint32_t src,dst,copy_bytes;
static unsigned char source[4096],destination[4096];
static struct dma_event_result captured;
uint64_t ss_counter_ticks(void){return time_us*24;}
int ss_main_task(unsigned priority,uint32_t stack_bytes,uint32_t affinity){(void)priority;(void)stack_bytes;(void)affinity;return 0;}
int ss_progress_window(uint64_t window_us){(void)window_us;return 0;}
void ss_progress(void){}
int ss_clock_ready(void){return 1;}
int ss_throttled(void){return 0;}
int ss_clock_info(char *out,size_t n){const char *s="CLOCK cpu_l_mhz=1794 cpu_b_mhz=2002 cpu_l_mv=1000 cpu_b_mv=1050 ";assert(n>strlen(s));strcpy(out,s);return strlen(s);}
void ss_wait_until(uint64_t until){(void)until;abort();}
int ss_sleep_until(uint64_t until){assert(until>time_us&&!pending);time_us=until;return 1;}
int ss_dma_wait_until(uint64_t until){
    assert(pending && until==UINT64_MAX);
    time_us+=250;
    if(selected==2&&pending==6)return -1;
    if(pending==3){memcpy(destination+dst,source+src,copy_bytes);if(selected==1&&jobs)destination[37]^=1;}
    answered=pending;pending=0;return 1;
}
static int operation(unsigned op){
    assert(!pending||pending==op);
    if(answered==op){answered=0;return 1;}
    pending=op;return 0;
}
int ss_dma_open(struct ss_dma_buffers *out){int r=operation(1);if(r)*out=(struct ss_dma_buffers){source,destination,4096,0};return r;}
int ss_dma_submit(uint32_t from,uint32_t to,uint32_t n){
    assert(from==(jobs?77:0)&&to==(jobs?157:0)&&n==(jobs?1025:4096));
    src=from;dst=to;copy_bytes=n;return operation(2);
}
int ss_dma_complete(void){int r=operation(3);if(r)++jobs;return r;}
int ss_dma_reap(void){return operation(4);}
int ss_dma_close(void){return operation(5);}
int ss_dma_retire(void){int r=operation(6);if(r)phase=1;return r;}
int ss_dma_owner_stats(struct ss_dma_owner_stats *out){
    ++snapshots;*out=(struct ss_dma_owner_stats){.waits=7,.wakes=3,.waiting=1,.retired=phase,.irqs=jobs};
    if(selected==3&&snapshots==2)++out->wakes;
    if(selected==4&&jobs)out->deadline_expiries=1;
    if(selected==5)out->irqs=0;
    if(selected==6)out->irqs=jobs==1?0:jobs;
    return 1;
}
void ss_activity_begin(void){}
void ss_activity_end(int success){assert(success);}
_Noreturn void ss_fail(uint32_t code){site=code;longjmp(ended,1);}
_Noreturn void ss_fail_value(uint32_t code,uint32_t value){assert(value==37);ss_fail(code);}
_Noreturn void ss_finish(const void *data,size_t bytes){assert(bytes==sizeof(captured));memcpy(&captured,data,bytes);longjmp(ended,2);}
'''
    consumer += '\n#include "' + str(ROOT / 'apps/dma-events/main.c') + '"\n'
    consumer += r'''
int main(int argc,char **argv){
    assert(argc==2);
    for(selected=0;selected<7;++selected){
        time_us=1;site=phase=pending=answered=jobs=snapshots=notified=0;atomic_store(&completed,0);
        int result=setjmp(ended);if(!result)dma_events_main();
        if(!selected){assert(result==2&&captured.jobs==2&&captured.compared_bytes==5121&&
            captured.idle_end_us-captured.idle_begin_us==1000000&&captured.stopped.retired&&snapshots==7&&
            captured.job_irqs[0]==1&&captured.job_irqs[1]==1);
            FILE *f=fopen(argv[1],"wb");assert(f&&fwrite(&captured,sizeof(captured),1,f)==1&&fclose(f)==0);}
        else assert(result==1&&site==(selected==1?0xd0a:selected==2?0xd11:selected==3?0xd07:0xd10));
    }
    puts("PASS native DMA consumer: exact output, no-event idle, corrupt byte, retained timeout, idle wake, job expiry and missing IRQ");
}
'''
    includes = [ROOT / 'include', ROOT / 'apps/dma-events', ROOT / 'checks/control-stop-config']
    run = execute(out, 'consumer', consumer, includes)
    assert run.returncode == 0, run.stdout + run.stderr
    print(run.stdout.strip())
    spec = importlib.util.spec_from_file_location('decoder', ROOT / 'apps/dma-events/host.py')
    decoder = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(decoder)
    payload = (out / 'consumer.bin').read_bytes()
    assert decoder.decode(payload)['job_irqs'] == 2
    for offset in (0, 8, decoder.HEAD.size + decoder.SNAPSHOT.size + 8,
                   decoder.HEAD.size + 2 * decoder.SNAPSHOT.size + 56 + 4,
                   decoder.HEAD.size + 3 * decoder.SNAPSHOT.size):
        changed = bytearray(payload)
        changed[offset] ^= 1
        try:
            decoder.decode(changed)
        except ValueError:
            continue
        raise AssertionError('DMA decoder accepted a changed result field at ' + str(offset))
    print('PASS DMA decoder consumes the native result and refuses five changed fields')
    cpp = subprocess.run(['clang-21', '-std=c++17', '-x', 'c++', '-fsyntax-only', '-I' + str(ROOT / 'include'), '-'],
                         input='#include <stddef.h>\n#include "sunstone_dma.h"\nstatic_assert(sizeof(struct ss_dma_owner_stats)==64&&offsetof(struct ss_dma_owner_stats,waiting)==56&&offsetof(struct ss_dma_owner_stats,retired)==60);\n',
                         text=True, capture_output=True)
    (out / 'owner-stats-cpp.log').write_text(cpp.stdout + cpp.stderr)
    assert cpp.returncode == 0, cpp.stderr
    (out / 'result.json').write_text(json.dumps({
        'passed': True, 'physical_access': False,
        'consumer_cases': 7, 'decoder_mutants': 5,
        'public_owner_stats_abi_verified': True,
    }, indent=2) + '\n')


if __name__ == '__main__':
    main()
