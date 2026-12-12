#!/usr/bin/env python3
"""Exercise the native mailbox and frame exchange with a modeled USB FIFO."""
import argparse
from pathlib import Path
import subprocess

from harness import CLANG, environment

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]
CHECK_INPUTS = ['apps/os/application.c', 'apps/os/large.c', 'apps/os/usb0.c',
                'apps/os/thermal.c', 'include/sunstone_app.h', 'include/sunstone_session.h',
                'include/sunstone_stack_callbacks.h']

FIXTURE = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>
#include "sunstone_app.h"
#include "sunstone_session.h"
#include "sunstone_stack_callbacks.h"
#include "sunstone_usb0_stop.h"
#include "thermal-report.h"
#include "perf.h"

#define LARGE_REPLY ((uint32_t)UINT16_MAX+4177)
#define OS_RESULT_FIXED_BYTES (sizeof(struct ss_result)+sizeof(struct ss_failure))
#define OS_NPU_REPORT_BYTES 104u
enum { OS_GRANT_USB0=1, OS_GRANT_CPU_CLOCK=2, OS_GRANT_NPU=4, OS_MEMORY_CACHED=0,
       OS_MEMORY_EL0_WRITE=4, SUNSTONE_DEADLINE_ERROR=-1 };
enum { SMALL_OP=1, LARGE_OP=9, FIFO_BYTES=4096, PANEL_BYTES=512 };
enum { A733_LIFETIME_RESIDENT=2, A733_LIFETIME_RETURN=3 };

static uint8_t source[LARGE_REPLY], wire[sizeof(struct ss_host_frame)+LARGE_REPLY];
static struct {struct ss_result header; uint8_t payload[2*UINT16_MAX];} result;
static size_t published_capacity=sizeof(result.payload), alloc_bytes, allocated, rx_cursor, tx_bytes, tx_done;
static struct ss_host_request rx;
static struct {
    struct {uint64_t epoch,generation;} session;
    atomic_uint result;
} board={.session={17,21},.result=3};
static unsigned usb0_service_again, notifications, reason;
static int export_live=1, board_alive=1, deny_alloc, ready=1;
static jmp_buf stopped;
#define BOARD_PROGRESS(id) ((void)0)

typedef void *TaskHandle_t;
static void app(const struct ss_grant *grant){(void)grant;}
static const struct {void (*main)(const struct ss_grant *);} ss_application={app};
static int os_granted(unsigned mask){return mask==OS_GRANT_USB0;}
static void *os_owner_memory(size_t bytes,size_t align,unsigned attrs)
{
    assert(!align&&attrs==OS_MEMORY_EL0_WRITE);
    ++allocated;alloc_bytes=bytes;
    return deny_alloc?NULL:calloc(1,bytes);
}
size_t os_thermal_report_capacity(void){return 0;}
static int os_application_finished(void){return ready;}
static const struct ss_result *os_application_result(void){return &result.header;}
int os_thermal_report_copy(uint64_t g,uint32_t o,size_t n,uint8_t *p,size_t *c,uint32_t *t)
{(void)g;(void)o;(void)n;(void)p;(void)c;(void)t;abort();}
static void os_npu_report_copy(uint8_t *p){(void)p;abort();}
int os_perf_enabled(void){return 0;}
void os_perf_usb(unsigned c,uint32_t s,uint64_t e,uint8_t *p){(void)c;(void)s;(void)e;(void)p;abort();}
static int board_live(void *p){(void)p;return board_alive;}
static int usb0_export_live(void){return export_live;}
static void os_wake(TaskHandle_t t){(void)t;}
static TaskHandle_t xTaskGetCurrentTaskHandle(void){return NULL;}
static uint64_t a733_smp_counter(void){return 0;}
static int application_wait_until_unless(uint64_t until,int (*done)(void)){(void)until;(void)done;abort();}
static void os_usb0_notify(void){++notifications;}
static _Noreturn void stop(unsigned site,int result_code){(void)result_code;reason=site;longjmp(stopped,1);}
static unsigned lifetime=A733_LIFETIME_RESIDENT, host_stops;
static unsigned os_lifetime(void){return lifetime;}
static int os_resident_host_stop(void){if(lifetime!=A733_LIFETIME_RESIDENT)return 0;++host_stops;return 1;}

static unsigned tud_vendor_available(void){return sizeof(rx)-rx_cursor;}
static unsigned tud_vendor_read(void *p,unsigned n)
{
    if(n>7)n=7;
    memcpy(p,(uint8_t *)&rx+rx_cursor,n);
    rx_cursor+=n;
    return n;
}
static uint32_t tud_vendor_write_available(void){return FIFO_BYTES-(tx_bytes-tx_done);}
static uint32_t tud_vendor_write(const void *p,uint32_t n)
{
    assert(n&&n<=tud_vendor_write_available()&&n<=sizeof(wire)-tx_bytes);
    memcpy(wire+tx_bytes,p,n);
    tx_bytes+=n;
    return n;
}
static void tud_vendor_flush(void){}
'''

CASES = r'''
#ifndef LEGACY
const uint32_t ss_host_reply_limits[SS_HOST_OPERATION_COUNT]={
    [LARGE_OP]=LARGE_REPLY,[SMALL_OP]=17,
#ifdef INVALID
    [SS_HOST_OS_REPORT_FIRST]=1,
#endif
};
#endif

static void feed(struct ss_host_request r)
{
    rx=r;rx_cursor=0;
    while(tud_vendor_available())exchange();
}
static void drain(size_t bytes)
{
    size_t packets=0;
    while(tx_done<bytes){
        exchange();
        size_t n=tx_bytes-tx_done;if(n>PANEL_BYTES)n=PANEL_BYTES;
        assert(n&&n<=bytes-tx_done);
        tx_done+=n;
        tud_vendor_tx_cb(0,n);
        if(tx_done<bytes&&app_frame)assert(os_host_reply()!=NULL&&!os_host_offer(&rx));
        ++packets;
    }
    assert(tx_bytes==bytes&&!frame_bytes&&os_host_reply()==NULL&&packets==(bytes+PANEL_BYTES-1)/PANEL_BYTES);
}

int main(void)
{
#ifdef INVALID
    assert(!os_host_memory()&&!allocated);
    return 0;
#endif
    deny_alloc=1;
    assert(!os_host_memory()&&allocated==1);
    deny_alloc=0;
    assert(os_host_memory()&&allocated==2);
#ifdef LEGACY
    const uint32_t max_reply=SS_HOST_PAYLOAD_BYTES;
    assert(alloc_bytes==sizeof(struct ss_host_frame)+UINT16_MAX);
#else
    const uint32_t max_reply=LARGE_REPLY;
    assert(alloc_bytes==sizeof(struct ss_host_frame)+max_reply);
#endif
    for(size_t i=0;i<sizeof(source);++i)source[i]=(i*17+i/509)%251;
    result.header.bytes=sizeof(result);
    memcpy(result.payload,source,sizeof(source));
    struct ss_host_request req;
    struct ss_host_reply reply={.version=34,.state=1,.total=987654,.bytes=max_reply+1,.tag={4,7,9},.data=source};
    feed((struct ss_host_request){.op=LARGE_OP,.offset=593,.count=0});
    assert(waiting&&ss_host_recv(&req,0)==1&&req.op==LARGE_OP&&ss_host_recv(&req,0)==0);
    assert(ss_host_send(&reply)==-1&&!notifications);
    reply.bytes=max_reply;
    assert(ss_host_send(&reply)==1&&notifications==1&&ss_host_send(&reply)==-1);
    memset(source,0,sizeof(source));
    export_live=0;exchange();assert(waiting&&!tx_bytes);
    export_live=1;exchange();assert(app_frame);
    drain(sizeof(struct ss_host_frame)+max_reply);
    struct ss_host_frame h;memcpy(&h,wire,sizeof(h));
    assert(h.op==LARGE_OP&&h.version==34&&h.state==1&&h.bytes==max_reply&&h.total==987654&&h.offset==593&&
        h.epoch==17&&h.generation==21&&h.storage==3&&memcmp(h.tag,reply.tag,sizeof(h.tag))==0);
    assert(memcmp(wire+sizeof(h),result.payload,max_reply)==0);

    tx_bytes=tx_done=0;
    feed((struct ss_host_request){.op=SS_HOST_RESULT_OP,.count=UINT16_MAX,.offset=23});
    drain(sizeof(h)+UINT16_MAX);
    memcpy(&h,wire,sizeof(h));
    assert(h.op==SS_HOST_RESULT_OP&&h.state==1&&h.bytes==UINT16_MAX&&h.total==sizeof(result)&&h.offset==23);
    assert(memcmp(wire+sizeof(h),(uint8_t *)&result+23,h.bytes)==0);

    /* The host stop: a header frame, and the stop only once the host holds it. */
    tx_bytes=tx_done=0;
    feed((struct ss_host_request){.op=SS_HOST_STOP_OP});
    assert(!host_stops);
    drain(sizeof(h));
    memcpy(&h,wire,sizeof(h));
    assert(h.magic==SS_FRAME_MAGIC&&h.op==SS_HOST_STOP_OP&&h.state==1&&!h.bytes&&!h.total&&h.epoch==17&&h.generation==21);
    assert(host_stops==1);
    tx_bytes=tx_done=0;lifetime=A733_LIFETIME_RETURN;
    feed((struct ss_host_request){.op=SS_HOST_STOP_OP});
    drain(sizeof(h));
    memcpy(&h,wire,sizeof(h));
    assert(h.op==SS_HOST_STOP_OP&&h.state==2&&host_stops==1);
    lifetime=A733_LIFETIME_RESIDENT;tx_bytes=tx_done=0;
    if(!setjmp(stopped)){feed((struct ss_host_request){.op=SS_HOST_STOP_OP,.count=1});abort();}
    assert(reason==USB0_STOP_STOP_REQUEST&&host_stops==1);
    used=0;

    tx_bytes=tx_done=0;
    feed((struct ss_host_request){.op=SMALL_OP});
    assert(ss_host_recv(&req,0)==1);
#ifndef LEGACY
    reply.bytes=18;assert(ss_host_send(&reply)==-1);
#endif
    reply.bytes=17;assert(ss_host_send(&reply)==1);
    exchange();exchange();
    export_live=-1;
    if(!setjmp(stopped)){tud_vendor_tx_cb(0,1);abort();}
    assert(reason==USB0_STOP_TX_TRANSFER&&os_host_reply()!=NULL&&!os_host_offer(&req));
    free(os_host_frame());
    return 0;
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    app = (ROOT / 'apps/os/application.c').read_text()
    usb = (ROOT / 'apps/os/usb0.c').read_text()
    source = args.output / 'usb0-host-reply.c'
    source.write_text(FIXTURE + app[app.index('extern const uint32_t ss_host_reply_limits'):] +
                      usb[usb.index('static _Alignas(8) union'):usb.index('void board_usb0_task')] + CASES)
    for mode in ('declared', 'legacy', 'invalid'):
        binary = args.output / mode
        subprocess.run([CLANG, '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=address,undefined', '-I', ROOT / 'include', '-I', ROOT / 'apps/os',
                        '-D' + mode.upper(), source, '-o', binary], check=True, env=environment())
        subprocess.run([binary], check=True, env=environment())
    print('PASS USB0 declared and legacy replies, paged OS results, the host stop, and transfer failure ownership')


if __name__ == '__main__':
    main()
