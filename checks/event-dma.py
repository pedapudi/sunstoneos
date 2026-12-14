#!/usr/bin/env python3
"""Run DMA0's GIC retirement wait with a modeled absolute compare.

The wait is the audio service's mask callback (apps/os/audio.c), which retires DMA0's one pool, the RAM-copy channel's
too (apps/os/dma.c). Between GIC reads it sleeps to an absolute time on the counter, bounded by the stop's deadline,
rather than for scheduler ticks.
"""
import argparse
import importlib.util
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['apps/os/audio.c', 'checks/os-dma-mask.py', 'include/a733_platform_locks.h']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    spec = importlib.util.spec_from_file_location('dma_mask', ROOT / 'checks/os-dma-mask.py')
    extract = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(extract)
    body = extract.function((ROOT / 'apps/os/audio.c').read_text(), 'mask')
    wait = 'sunstone_deadline_wait_until(end-time<1000?end:time+1000)<0'
    assert body.count(wait) == 1
    prelude = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
typedef void *TaskHandle_t;
struct spi { int unused; };
struct dma_service_i2s_irq { struct spi spi; unsigned masked; };
static struct { struct { struct { TaskHandle_t worker; } service; } pool; struct dma_service_i2s_irq irq; } audio_state,
    *audio=&audio_state;
''' + 'enum { A733_PLATFORM_LOCK_COUNT=%d };' % extract.lock_count() + r'''
static struct { struct { struct { void *mutex[A733_PLATFORM_LOCK_COUNT]; } locks; } shared; } providers;
static uint64_t now_us,return_deadline;
static unsigned calls,waits,registered,stalled,notification;
static int register_ok=1,wait_ok=1;
static uint64_t os_stop_deadline_us(void){return return_deadline;}
static uint64_t a733_smp_counter(void){return now_us*24;}
static int a733_task_context_owner_el1(TaskHandle_t t){return t==(void *)1;}
static TaskHandle_t xTaskGetCurrentTaskHandle(void){return (void *)1;}
static TaskHandle_t xSemaphoreGetMutexHolder(void *p){(void)p;return NULL;}
static int gicv3_spi_mask(struct spi *s){assert(s==&audio->irq.spi);return 1;}
static int gicv3_spi_masked(struct spi *s){assert(s==&audio->irq.spi&&now_us<return_deadline);++calls;return !stalled&&calls>=3;}
static int sunstone_deadline_register(void){++registered;return register_ok;}
static int sunstone_deadline_wait_until(uint64_t d){
    ++waits;assert(d>now_us&&d<=return_deadline);
    if(notification){notification=0;now_us+=17;return 0;}
    now_us=d;return wait_ok?1:-1;
}
static void vTaskDelay(unsigned n){(void)n;exit(88);}
static void taskENTER_CRITICAL(void){}
static void taskEXIT_CRITICAL(void){}
'''
    cases = r'''
static void reset(void){
    audio->irq.masked=0;audio->pool.service.worker=(void *)1;
    now_us=127;return_deadline=5000;
    calls=waits=registered=stalled=notification=0;register_ok=wait_ok=1;
}
int main(void){
    reset();assert(mask(&audio->irq)==1&&audio->irq.masked&&calls==3&&waits==2&&registered==1&&now_us==2127);
    reset();notification=1;assert(mask(&audio->irq)==1&&now_us==1144&&waits==2);
    reset();stalled=1;return_deadline=1570;
    assert(mask(&audio->irq)==-1&&!audio->irq.masked&&now_us==1570&&waits==2&&calls==2);
    reset();register_ok=0;assert(mask(&audio->irq)==-1&&!calls);
    reset();wait_ok=0;assert(mask(&audio->irq)==-1&&!audio->irq.masked);
    puts("PASS DMA0 retirement: absolute retry, notification, exact expiry and retained failure");
}
'''
    for name, source in [('current', body), ('tick-mutation', body.replace(wait, '(vTaskDelay(1),0)'))]:
        unit = args.output / (name + '.c')
        binary = args.output / name
        unit.write_text(prelude + source + cases)
        subprocess.run(['clang-21', '-std=c11', '-O1', '-g', '-Wall', '-Wextra',
                        '-Wno-unused-function', '-Wno-unused-variable', '-fsanitize=address,undefined',
                        str(unit), '-o', str(binary)], check=True)
        result = subprocess.run([str(binary)], capture_output=True, text=True)
        if name == 'current':
            assert result.returncode == 0, result.stdout + result.stderr
            print(result.stdout.strip())
        else:
            assert result.returncode == 88, 'scheduler tick mutation survived: ' + result.stdout + result.stderr
            print('PASS DMA0 scheduler tick mutation is rejected')


if __name__ == '__main__':
    main()
