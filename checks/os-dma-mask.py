#!/usr/bin/env python3
"""Exercise DMA0's retirement mask callback with timed GIC replies.

DMA0 has one pool per boot, the audio service's (apps/os/audio.c), which also carries the RAM-copy channel
(apps/os/dma.c); its worker masks INTID 143 through the audio service's mask callback when the stop retires the pool.
The callback is compiled from the source with a modeled GIC, counter, task context and platform mutexes.
"""
import argparse
import json
import re
import subprocess
from pathlib import Path
from harness import CLANG, SANITIZE, environment

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['apps/os/audio.c', 'apps/os/cpu-return.h', 'include/a733_task_context.h',
                'include/a733_platform_locks.h', 'drivers/dma/dma_service.c']


def function(text, name):
    match = re.search(r'^static int ' + name + r'\([^;]*?\)\s*\{', text, re.M)
    assert match, name
    end, depth = match.end(), 1
    while depth:
        depth += (text[end] == '{') - (text[end] == '}')
        end += 1
    return text[match.start():end]


def lock_count():
    """A733_PLATFORM_LOCK_COUNT, the number of platform mutexes the callback must not hold."""
    enum = re.search(r'enum a733_platform_lock \{([^}]*)\}', (ROOT / 'include/a733_platform_locks.h').read_text())[1]
    names = [n.strip() for n in enum.split(',') if n.strip()]
    assert names[-1] == 'A733_PLATFORM_LOCK_COUNT'
    return len(names) - 1


PRELUDE = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef void *TaskHandle_t;
struct dma_service_i2s_irq { unsigned spi,masked; };
static struct { struct { struct { TaskHandle_t worker; } service; } pool; struct dma_service_i2s_irq irq; } audio_state,
    *audio=&audio_state;
static struct { struct { struct { void *mutex[A733_PLATFORM_LOCK_COUNT]; } locks; } shared; } providers;
static uint64_t now,deadline;
static unsigned masks,reads,delays,ready_after,invalid_context,held,late_mask,late_read,extend,registered,register_bad;
static unsigned critical,critical_entries,late_handler,handler_calls;
static int mask_result,read_fault;
static int a733_task_context_owner_el1(TaskHandle_t t)
{return !invalid_context&&t==audio->pool.service.worker&&t;}
static TaskHandle_t xTaskGetCurrentTaskHandle(void){return audio->pool.service.worker;}
static TaskHandle_t xSemaphoreGetMutexHolder(void *m)
{return held==(uintptr_t)m?audio->pool.service.worker:NULL;}
static uint64_t os_stop_deadline_us(void){return deadline;}
/* The counter ticks at 24 MHz; each read advances the modeled time by 1 us. */
static uint64_t a733_smp_counter(void){return 24*now++;}
static int gicv3_spi_mask(void *s)
{assert(s==&audio->irq.spi&&registered&&now<deadline);++masks;if(late_mask)now=deadline;return mask_result;}
static int gicv3_spi_masked(void *s)
{assert(s==&audio->irq.spi&&now<deadline);++reads;if(late_read)now=deadline;return read_fault?-1:reads>ready_after;}
static int sunstone_deadline_register(void){++registered;return !register_bad;}
static int sunstone_deadline_wait_until(uint64_t until)
{
    assert(until>now&&until<=deadline&&!invalid_context&&!held&&!audio->irq.masked&&!critical);
    assert(reads&&reads<=ready_after&&now<deadline);
    ++delays;now=until;if(extend)deadline+=1000000;
    return 1;
}
static void taskENTER_CRITICAL(void)
{assert(!critical);if(late_handler){++handler_calls;audio->irq.masked=1;}critical=1;++critical_entries;}
static void taskEXIT_CRITICAL(void)
{assert(critical);critical=0;if(late_handler){++handler_calls;audio->irq.masked=1;}}
'''
TEST = r'''
static void reset(void)
{
    memset(audio,0,sizeof *audio);audio->pool.service.worker=(void *)1;
    for(unsigned i=0;i<A733_PLATFORM_LOCK_COUNT;++i)providers.shared.locks.mutex[i]=(void *)(uintptr_t)(i+1);
    now=0;deadline=10000;masks=reads=delays=ready_after=invalid_context=held=late_mask=late_read=extend=0;
    registered=register_bad=critical=critical_entries=late_handler=handler_calls=0;mask_result=1;read_fault=0;
}
int main(void)
{
    reset();assert(mask(&audio->irq)==1&&masks==1&&reads==1&&!delays&&audio->irq.masked&&critical_entries==1&&!critical);
    reset();ready_after=3;assert(mask(&audio->irq)==1&&masks==1&&reads==4&&delays==3&&audio->irq.masked);
    /* The stop's deadline passes while GICD_CTLR.RWP is pending: no access after it, here or in a later call. */
    reset();ready_after=100;deadline=2500;assert(mask(&audio->irq)==-1&&masks==1&&reads==3&&delays==3&&!audio->irq.masked);
    unsigned count=masks+reads;assert(mask(&audio->irq)==-1&&masks+reads==count);
    /* The deadline read at entry bounds the whole wait; a later publication does not extend it. */
    reset();ready_after=100;deadline=2500;extend=1;assert(mask(&audio->irq)==-1&&delays==3&&!audio->irq.masked);
    /* No stop deadline: the pool retires only in a stop, so the callback refuses before any GIC access. */
    reset();deadline=0;assert(mask(&audio->irq)==-1&&!masks&&!reads&&!delays);
    reset();late_handler=1;assert(mask(&audio->irq)==1&&audio->irq.masked&&handler_calls==2&&critical_entries==1&&!critical);
    reset();now=deadline;assert(mask(&audio->irq)==-1&&!masks&&!reads&&!delays);
    reset();invalid_context=1;assert(mask(&audio->irq)==-1&&!masks&&!reads&&!delays&&!registered);
    for(unsigned i=1;i<=A733_PLATFORM_LOCK_COUNT;++i){
        reset();held=i;assert(mask(&audio->irq)==-1&&!masks&&!reads&&!delays&&!registered);
    }
    reset();register_bad=1;assert(mask(&audio->irq)==-1&&!masks&&!reads&&!delays);
    reset();late_mask=1;assert(mask(&audio->irq)==-1&&masks==1&&!reads&&!delays);
    reset();late_read=1;assert(mask(&audio->irq)==-1&&masks==1&&reads==1&&!audio->irq.masked);
    reset();mask_result=0;assert(mask(&audio->irq)==-1&&masks==1&&!reads);
    reset();read_fault=1;assert(mask(&audio->irq)==-1&&reads==1&&!delays&&!audio->irq.masked);
    puts("PASS DMA0 IRQ retirement: delayed RWP, stop deadline, no access after expiry, task and mutex admission");
}
'''

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    text = (ROOT / 'apps/os/audio.c').read_text()
    callback = function(text, 'mask')
    wait = 'sunstone_deadline_wait_until(end-time<1000?end:time+1000)<0'
    expiry = 'if(r<0||a733_smp_counter()/24>=end)return -1;'
    assert callback.count(wait) == 1 and callback.count(expiry) == 1
    prelude = 'enum { A733_PLATFORM_LOCK_COUNT=%d };\n' % lock_count() + PRELUDE
    variants = {'normal': callback, 'no-yield': callback.replace(wait, '0'),
                'masked-after-expiry': callback.replace(expiry, 'if(r<0)return -1;'),
                'unsynchronized-publication': callback.replace('taskENTER_CRITICAL();', '').replace('taskEXIT_CRITICAL();', '')}
    results = {}
    for name, source in variants.items():
        c = args.output / (name + '.c')
        c.write_text(prelude + source + TEST)
        binary = args.output / name
        command = [str(CLANG), '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                   '-Wno-unused-function', *SANITIZE, str(c), '-o', str(binary)]
        result = subprocess.run(command, text=True, capture_output=True, env=environment())
        (args.output / (name + '-build.log')).write_text(result.stdout + result.stderr)
        assert result.returncode == 0, result.stderr
        result = subprocess.run([str(binary)], text=True, capture_output=True, env=environment(), timeout=10)
        (args.output / (name + '-run.log')).write_text(result.stdout + result.stderr)
        assert (result.returncode == 0) == (name == 'normal'), (name, result.stdout, result.stderr)
        if name != 'normal':
            assert 'Assertion' in result.stderr
        results[name] = dict(returncode=result.returncode, command=command)
    (args.output / 'result.json').write_text(json.dumps(results, indent=2) + '\n')
    print('PASS DMA0 retirement mask; three compiled mutants rejected')


if __name__ == '__main__':
    main()
