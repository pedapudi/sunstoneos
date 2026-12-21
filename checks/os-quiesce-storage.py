#!/usr/bin/env python3
"""Exercise the storage return adapters with modeled SD completion and close outcomes.

The compiled fragments are the SD0 owner's production registration, supervisor callback and owner step. Hardware results
are supplied by the fixture; these cases establish software ordering, not card or filesystem qualification. The native
close body is exercised by checks/os-quiesce-storage-wait.py.
"""
import argparse
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['apps/os/sd_owner.c', 'apps/os/sd_hw.h',
                'apps/os/large.c', 'apps/os/quiesce.c', 'apps/os/quiesce.h']


def function(source, name):
    match = re.search(r'^\S[^\n]*\b' + re.escape(name) + r'\([^;]*?\)\s*\{', source, re.M)
    assert match, name
    start = source.index('{', match.start())
    depth, end = 1, start + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[match.start():end]


PREAMBLE = r'''
#include <assert.h>
#include <stdint.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdlib.h>
#include "quiesce.h"
#include "fat32_rw.h"
#undef SUNSTONE_CRUMB_HERE
#define SUNSTONE_CRUMB_HERE() ((const void *)0x1234)
static int requested, failing;
int os_stop_requested(void){return requested;}
static unsigned notified;
static void xTaskNotifyGive(void *p){assert(p);++notified;}
static void platform_exit(unsigned status){(void)status;abort();}
static unsigned close_calls, close_ok=1;
static void fake_close(void){++close_calls;}
static int fake_closed(void){return close_ok;}
'''

OWNER_SETUP = r'''
#include "sd_hw.h"
static void *owner=(void *)1;
static atomic_uint storage_state, posting;
static atomic_int closed;
static unsigned writes_enabled;
struct request { atomic_int done; };
static _Atomic(struct request *) writer_slot;
static void finish(struct request *r,int ok){atomic_store(&r->done,ok?1:-1);}
static uint32_t diag_word(void){return 0x123;}
static int write_admitted=1;
static int fake_admitted(void){return write_admitted;}
static const struct os_sd_device hardware_device={.buffer_sectors=64};
static struct os_sd_hw hardware={.device=&hardware_device,.write_admitted=fake_admitted,
                                 .close=fake_close,.closed=fake_closed};
static const struct os_sd_hw *hw=&hardware;
'''

OWNER_TEST = r'''
int main(int argc,char **argv)
{
    assert(argc==2);int test=atoi(argv[1]);
    assert(os_sd_quiesce_register());assert(storage_quiesce.registered);
    if(test)atomic_store(&storage_state,SD_OPEN);
    if(test==2||test==3||test==8){writes_enabled=1;assert(retirement_enable());}
    if(test==2)assert(retirement_write(FWR_PHASE_RAW,0));
    if(test==3)atomic_store(&storage_state,SD_CLOSED);
    if(test==4)close_ok=0;
    if(test==5)atomic_store(&storage_state,SD_FAILED);
    if(test==6)atomic_store(&posting,1);
    if(test==7)atomic_store(&storage_state,SD_STARTING);
    requested=failing=1;
    enum os_quiesce_result r=os_quiesce_step_to(NULL,OS_QUIESCE_PMIC,NULL);
    if(test==0||test==3){assert(r==OS_QUIESCE_DONE);assert(close_calls==0);return 0;}
    if(test==2||test==5){assert(r==OS_QUIESCE_FAULT);assert(close_calls==0);return 0;}
    assert(r==OS_QUIESCE_PENDING);assert(close_calls==0);assert(notified);
    if(test==7){
        assert(!owner_open_allowed());assert(storage_state==SD_CLOSED);
        assert(os_quiesce_step_to(NULL,OS_QUIESCE_PMIC,NULL)==OS_QUIESCE_DONE);assert(!close_calls);return 0;
    }
    struct request writer={0};writer_slot=&writer;
    assert(owner_quiesce_step());
    if(test==6){
        assert(close_calls==0);assert(storage_quiesce.result==OS_QUIESCE_PENDING);
        assert(writer.done==0);atomic_store(&posting,0);
        assert(owner_quiesce_step());
    }
    assert(writer.done==-1);
    r=os_quiesce_step_to(NULL,OS_QUIESCE_PMIC,NULL);
    if(test==2){assert(r==OS_QUIESCE_FAULT);assert(close_calls==0);assert(storage_quiesce.site==0x1902);}
    else if(test==4){assert(r==OS_QUIESCE_FAULT);assert(close_calls==1);}
    else {assert(r==OS_QUIESCE_DONE);assert(close_calls==1);}
    unsigned calls=close_calls;
    assert(owner_quiesce_step());
    assert(close_calls==calls);               /* no retry after uncertain close */
    return 0;
}
'''

STATS_SETUP = r'''
#include "sunstone_storage.h"
static atomic_int ready=1;
static _Atomic uint64_t idle_us, wake_count, first_us;
static _Atomic uint32_t owner_core_mask, caller_core_mask;
static uint64_t sunstone_deadline_now_us(void){return 5;}
static uint64_t zero(void){return 0;}
static void counts(uint32_t e[8],uint32_t *s,uint32_t *r){(void)e;*s=*r=0;}
struct os_sd_hw {uint64_t (*owner_sleep_us)(void);uint64_t (*owner_wakes)(void);void (*irq_counts)(uint32_t *,uint32_t *,uint32_t *);};
static const struct os_sd_hw hardware={zero,zero,counts},*hw=&hardware;
int main(void){struct ss_storage_owner_stats s;return !ss_storage_owner_stats(&s);}
'''


def adapter(source):
    a = source.index('enum { SD_UNOPENED')
    enum = source[a:source.index(';', a)+1]
    a = source.index('static struct os_quiesce storage_quiesce=')
    descriptor = source[a:source.index(';', a)+1]
    # The card's closing as the source has it; the host links no os_stop_resident, so a stop request closes the card.
    closing = 'extern int os_stop_resident(void) __attribute__((weak));\n' + function(source, 'os_sd_closing')
    return (enum + '\n' + function(source, 'storage_quiesce_step') + '\n' + descriptor + '\n' + closing + '\n' +
            function(source, 'os_sd_quiesce_register'))


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output',type=Path,required=True)
    parser.add_argument('--case',action='append',choices=('owner',))
    args=parser.parse_args();args.output.mkdir(parents=True,exist_ok=True)
    owner=(ROOT/'apps/os/sd_owner.c').read_text()
    # The large core service's start registers the card owner's stop, before the scheduler (apps/os/large.c).
    start=function((ROOT/'apps/os/large.c').read_text(),'os_large_start')
    assert 'os_sd_quiesce_register()' in start
    assert 'os_sd_closing()' in function(owner,'post')
    assert 'os_sd_closing()' in function(owner,'start')
    assert 'owner_quiesce_step()' in function(owner,'owner_main')
    tracker=owner[owner.index('/* Owner-only fields;'):owner.index('static enum os_quiesce_result storage_quiesce_step')]
    variants={'owner':PREAMBLE+OWNER_SETUP+tracker+adapter(owner)+'\n'+function(owner,'owner_quiesce_step')+'\n'+function(owner,'owner_open_allowed')+OWNER_TEST}
    def check(text,name,cases):
        d=args.output/name;d.mkdir(exist_ok=True)
        src=d/'check.c';src.write_text(text);binary=d/'check'
        command=['clang-21','-std=c11','-O1','-g','-Wall','-Wextra','-Werror=missing-field-initializers','-Wno-unused-function',
                 '-fsanitize=address,undefined','-I'+str(ROOT/'include'),'-I'+str(ROOT/'apps/os'),str(src),str(ROOT/'apps/os/quiesce.c'),'-o',str(binary)]
        built=subprocess.run(command,capture_output=True,text=True)
        (d/'build.log').write_text(built.stdout+built.stderr)
        assert built.returncode==0,built.stderr
        for i in range(cases):
            run=subprocess.run([str(binary),str(i)],capture_output=True,text=True)
            if run.returncode:return False
        return True
    for name,text in variants.items():
        if args.case and name not in args.case:continue
        cases=9
        assert check(text,name,cases),name
        absent=text.replace('os_quiesce_register(&storage_quiesce)','1')
        assert not check(absent,name+'-missing-registration',cases)
        call=function(text,'storage_quiesce_step')
        exits=text.replace(call,call.replace('{','{platform_exit(9);',1),1)
        assert not check(exits,name+'-exit',cases)
    # The owner's statistics literal is compiled with the image's -Wextra, which reports an initializer that stops short of the
    # struct's fields; the host shim's flags would not.
    assert check(PREAMBLE+STATS_SETUP.replace('int main',function(owner,'ss_storage_owner_stats')+'\nint main'),'stats',1)
    print('PASS storage quiescence cases and registration, exit, deadline and ownership mutants; native hardware effects are modeled')


if __name__=='__main__':main()
