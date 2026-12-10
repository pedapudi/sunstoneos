#!/usr/bin/env python3
"""The OS's counter conversion and the counter clock, executed on the host.

include/a733_counter_time.h converts counter values to microseconds with a multiply and shift prepared from CNTFRQ_EL0,
and back. The check compares the conversion with the exact floor(t * 10^6 / f), computed in 128 bits, at 24 MHz and at
other rates, at the ends of the range and at 200,000 pseudo-random values each: the conversion is never below the exact value, exceeds it
by at most one below 2^63 ticks, and equals it below 2^63 / d ticks at a whole d MHz. It requires the conversion to be
nondecreasing and the inverse to return the first counter value that reaches a microsecond.
The nanosecond conversion stays within -2 ns and +1 ns of exact time through 12 years at 24 MHz, remains
nondecreasing at the 64-bit limits, and saturates when nanoseconds no longer fit.
The NPU elapsed clock preserves fractional time across samples and low-56-bit wraps at explicit counter rates.

platform/a733/counter_clock.c runs with a modeled exception level, core number and counter
(SUNSTONE_COUNTER_MODEL). The cases: readings rise with the counter; a reading below its core's history faults the
object and keeps the caller's output; a core's history does not refuse another core's lower reading; a caller stopped
between its sample and its swap, while another caller on its core raises the history, samples again instead of
faulting; eight threads, one per modeled core, read a shared rising counter without a fault, each seeing
nondecreasing time. Two mutations, the conversion's rounding and the backward fault, must each fail the check.
"""
import argparse
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['include/a733_counter_time.h', 'include/a733_counter_clock.h', 'platform/a733/counter_clock.c',
                'include/counter_clock.h', 'runtime/counter_clock.c', 'runtime/deadline-a733.c', 'checks/counter-time.py']
GATE_RUNS = [['--output', '{output}']]

TEST = r'''
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
static uint64_t model_hz=24000000;
static _Atomic uint64_t model_counter;
static _Thread_local uint64_t model_thread_core;
static _Thread_local int stall_after_sample;
static atomic_int stalled,resume;
uint64_t a733_counter_model_frequency(void){return model_hz;}
uint64_t a733_counter_model_level(void){return 4;}
uint64_t a733_counter_model_core(void){return model_thread_core;}
uint64_t a733_counter_model_ticks(void)
{
    const uint64_t t=atomic_load(&model_counter);
    if(stall_after_sample){stall_after_sample=0;atomic_store(&stalled,1);while(!atomic_load(&resume))sched_yield();}
    return t;
}
#include "a733_counter_clock.h"
#include "a733_counter_time.h"
#include "counter_clock.inc"
#include "elapsed_counter_clock.inc"

static uint64_t state=0x9e3779b97f4a7c15ull;
static uint64_t next(void){state^=state<<13;state^=state>>7;state^=state<<17;return state;}
static uint64_t exact(uint64_t t,uint64_t hz){return (uint64_t)(((unsigned __int128)t*1000000u)/hz);}

static void nanoseconds(void)
{
    const uint64_t hz = 24000000, twelve_years = hz * (12u * 36525u / 100u * UINT64_C(86400));
    model_hz = hz;
    atomic_store(&a733_counter_time_state.hz, 0);
    const uint64_t saturation = (uint64_t)(((unsigned __int128)UINT64_MAX * hz) / 1000000000u);
    for (unsigned i = 0; i < 100000; ++i) {
        const uint64_t t = i < 1000 ? i : i < 2000 ? twelve_years - (i - 1000) : next() % (twelve_years + 1);
        const uint64_t ns = a733_counter_time_ns(t);
        const unsigned __int128 exact_num = (unsigned __int128)t * 1000000000u;
        const unsigned __int128 actual_num = (unsigned __int128)ns * hz;
        assert(actual_num + 2 * hz >= exact_num && actual_num < exact_num + hz);
        assert(ns <= a733_counter_time_ns(t + 1));
        const uint64_t edge = i < 1000 ? saturation - 500 + i : next() >> (i % 64);
        assert(a733_counter_time_ns(edge) <= a733_counter_time_ns(edge + 1));
    }
    assert(a733_counter_time_ns(0) == 0);
    assert(a733_counter_time_ns(UINT64_MAX - 1) == UINT64_MAX);
    assert(a733_counter_time_ns(UINT64_MAX) == UINT64_MAX);
}

static void elapsed_clock(uint32_t hz)
{
    const uint64_t mask = (UINT64_C(1) << 56) - 1;
    uint64_t start = mask - 4, counter = start;
    unsigned __int128 total = 0;
    struct counter_clock elapsed = {0};
    assert(counter_clock_start(&elapsed, hz, counter));
    for (unsigned i = 0; i < 10000; ++i) {
        const uint64_t step = i < 256 ? 1 : next() >> 9;
        counter = (counter + step) & mask;
        total += step;
        assert(counter_clock_sample(&elapsed, counter));
        assert(elapsed.microseconds == (uint64_t)(total * 1000000u / hz));
        assert(elapsed.remainder == (uint64_t)(total * 1000000u % hz));
    }
    const uint64_t us = elapsed.microseconds, remainder = elapsed.remainder;
    assert(!counter_clock_sample(&elapsed, counter - 1));
    assert(elapsed.previous == counter && elapsed.microseconds == us && elapsed.remainder == remainder);
}

static void conversion(uint64_t hz)
{
    uint64_t mult,inverse;
    assert(a733_counter_time_parameters(hz,&mult,&inverse));
    const int whole=hz%1000000u==0;
    const uint64_t exact_below=whole?(UINT64_C(1)<<63)/(hz/1000000u):0;
    uint64_t previous=0;
    for(unsigned i=0;i<200000;++i){
        uint64_t t=i<1000?i:i<2000?UINT64_MAX-(i-1000):next()>>(next()%64);
        const uint64_t us=a733_counter_time_convert(t,mult),reference=exact(t,hz);
        /* Never below the exact value; above it by less than 1 + t / 2^63, and equal to it below the exact bound for
         * whole MHz. */
        assert(us>=reference&&us-reference<=1+(t>>63));
        if(t<exact_below)assert(us==reference);
        if(i<1000){assert(us>=previous);previous=us;}
    }
    /* The inverse at the same rate. */
    model_hz=hz;atomic_store(&a733_counter_time_state.hz,0);(void)a733_counter_time_ready();
    for(unsigned i=0;i<200000;++i){
        const uint64_t us=i<1000?i:next()>>(next()%64);
        const uint64_t t=a733_counter_time_ticks(us);
        if(t==UINT64_MAX&&a733_counter_time_convert(UINT64_MAX,mult)<us)continue;
        assert(a733_counter_time_convert(t,mult)>=us);
        assert(!t||a733_counter_time_convert(t-1,mult)<us);
    }
    assert(a733_counter_time_ticks(UINT64_MAX)==UINT64_MAX||a733_counter_time_convert(UINT64_MAX,mult)==UINT64_MAX);
}

static struct a733_counter_clock shared;
struct worker{unsigned core,calls;};
static void *reader(void *argument)
{
    const struct worker *w=argument;model_thread_core=w->core;uint64_t last=0,now=0;
    for(unsigned i=0;i<w->calls;++i){
        atomic_fetch_add(&model_counter,1+(next()&3));
        assert(a733_counter_clock_now(&shared,&now)==1&&now>=last);last=now;
    }
    return NULL;
}
static void *stalled_reader(void *result)
{
    model_thread_core=3;stall_after_sample=1;
    assert(a733_counter_clock_now(&shared,result)==1);
    return NULL;
}
int main(void)
{
    static const uint64_t rates[]={24000000,1000000,19200000,25000000,50000000,54000000,100000000,4294967295u,
                                   32768000,1000001};
    for(unsigned i=0;i<sizeof rates/sizeof rates[0];++i){
        conversion(rates[i]);
        elapsed_clock((uint32_t)rates[i]);
    }
    elapsed_clock(1);
    elapsed_clock(999999);
    nanoseconds();
    {uint64_t m,v;assert(!a733_counter_time_parameters(999999,&m,&v)&&!a733_counter_time_parameters(UINT64_C(1)<<32,&m,&v));}
    /* 24 MHz is a plain division by 24 in the range of a board's life. */
    model_hz=24000000;atomic_store(&a733_counter_time_state.hz,0);
    for(unsigned i=0;i<100000;++i){const uint64_t t=next()>>6; /* below 2^63 / 24 */assert(a733_counter_time_us(t)==t/24);
        assert(a733_counter_time_ticks(t/24)==t/24*24);}

    /* The clock: refused at a rate other than the expected one, then rising readings. */
    struct a733_counter_clock c={0};uint64_t out=7;
    atomic_store(&model_counter,24000000);
    assert(!a733_counter_clock_init(&c,25000000));
    assert(a733_counter_clock_init(&c,24000000)&&!a733_counter_clock_init(&c,24000000));
    model_thread_core=0;
    atomic_store(&model_counter,48000000);assert(a733_counter_clock_now(&c,&out)==1&&out==2000000);
    /* Another core's history does not refuse a lower reading: readings across cores are ordered by the hardware. */
    model_thread_core=1;atomic_store(&model_counter,47999990);
    assert(a733_counter_clock_now(&c,&out)==1&&out==1999999);
    /* Below its own core's history: the object faults and the output is kept. */
    model_thread_core=0;atomic_store(&model_counter,47999999);out=7;
    assert(a733_counter_clock_now(&c,&out)==0&&out==7&&atomic_load(&c.failed));
    atomic_store(&model_counter,48000024);assert(a733_counter_clock_now(&c,&out)==0&&out==7);

    /* A caller stopped after its sample while another caller on its core raises the history samples again. */
    atomic_store(&model_counter,24000000);assert(a733_counter_clock_init(&shared,24000000));
    atomic_store(&model_counter,24000240);
    uint64_t stalled_out=0;pthread_t id;assert(!pthread_create(&id,NULL,stalled_reader,&stalled_out));
    while(!atomic_load(&stalled))sched_yield();
    model_thread_core=3;atomic_store(&model_counter,24000480);
    assert(a733_counter_clock_now(&shared,&out)==1&&out==1000020);
    atomic_store(&resume,1);assert(!pthread_join(id,NULL));
    assert(stalled_out==1000020&&!atomic_load(&shared.failed));

    /* Eight cores read a rising counter concurrently. */
    pthread_t ids[8];struct worker w[8];
    for(unsigned i=0;i<8;++i){w[i]=(struct worker){i,200000};assert(!pthread_create(&ids[i],NULL,reader,&w[i]));}
    for(unsigned i=0;i<8;++i)assert(!pthread_join(ids[i],NULL));
    assert(!atomic_load(&shared.failed));
    puts("PASS counter conversion at ten rates, inverse, nanosecond bounds, elapsed wrap and carry, counter history");
    return 0;
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    clock = (ROOT / 'platform/a733/counter_clock.c').read_text()
    header = (ROOT / 'include/a733_counter_time.h').read_text()

    def run(name, clock_source, time_header):
        work = args.output / name
        (work / 'include').mkdir(parents=True, exist_ok=True)
        (work / 'include/a733_counter_time.h').write_text(time_header)
        (work / 'include/a733_counter_clock.h').write_text((ROOT / 'include/a733_counter_clock.h').read_text())
        (work / 'include/counter_clock.h').write_text((ROOT / 'include/counter_clock.h').read_text())
        (work / 'counter_clock.inc').write_text(clock_source)
        (work / 'elapsed_counter_clock.inc').write_text((ROOT / 'runtime/counter_clock.c').read_text())
        (work / 'test.c').write_text(TEST)
        exe = work / 'test'
        subprocess.run(['clang-21', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-DSUNSTONE_COUNTER_MODEL',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-pthread',
                        '-I', str(work / 'include'), '-I', str(work), str(work / 'test.c'), '-o', str(exe)],
                       check=True, capture_output=True)
        return subprocess.run([str(exe)], capture_output=True, text=True, timeout=300)

    real = run('real', clock, header)
    assert real.returncode == 0, real.stdout + real.stderr
    mutants = {
        'conversion rounds down': (clock, header.replace(' + spill / hz + (spill % hz != 0);', ' + spill / hz;')),
        'no backward fault': (clock.replace('if(ticks<last){atomic_store_explicit(&c->failed,1,memory_order_release);return 0;}',
                       'if(ticks<last)ticks=last;'), header),
    }
    for name, (source, text) in mutants.items():
        assert source != clock or text != header, name
        assert run('mutant-' + name.replace(' ', '-'), source, text).returncode != 0, name + ' passed'
    print(real.stdout.strip() + '; two mutants fail')


if __name__ == '__main__':
    main()
