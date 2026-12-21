#!/usr/bin/env python3
"""Exercise the native mailbox and frame exchange with a modeled USB FIFO: application replies, paged OS results, refusals
of malformed or unknown requests, the console operation, memory reads once halted, and the channel reset (vendor request, mount, unmount) with a
request the application holds or a packet in flight."""
import argparse
from pathlib import Path
import subprocess

from harness import CLANG, environment

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]
CHECK_INPUTS = ['apps/os/application.c', 'apps/os/application.h', 'apps/os/large.c', 'apps/os/usb0.c', 'apps/os/console.h',
                'include/a733_mapping_check.h',
                'apps/os/thermal.c', 'include/sunstone_app.h', 'include/sunstone_host.h']

FIXTURE = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>
#include "sunstone_app.h"
#include "sunstone_host.h"
#include "sunstone_usb0_stop.h"
#include "thermal-report.h"
#include "perf.h"

#define LARGE_REPLY ((uint32_t)UINT16_MAX+4177)
#define OS_RESULT_FIXED_BYTES (sizeof(struct ss_result)+sizeof(struct ss_failure))
#define OS_NPU_REPORT_BYTES 104u
enum { OS_SERVICE_NPU=1, OS_MEMORY_CACHED=0, SUNSTONE_DEADLINE_ERROR=-1 };
enum { SMALL_OP=1, LARGE_OP=9, FIFO_BYTES=4096, PANEL_BYTES=512 };

static uint8_t source[LARGE_REPLY], wire[sizeof(struct ss_host_frame)+LARGE_REPLY];
static uint8_t rxbuf[1024];
static size_t rx_len;
static size_t os_bytes, app_bytes;
static struct {struct ss_result header; uint8_t payload[2*UINT16_MAX];} result;
static size_t published_capacity=sizeof(result.payload), alloc_bytes, allocated, rx_cursor, tx_bytes, tx_done;
static struct ss_host_request rx;
static struct {
    atomic_uint result;
} board={.result=3};
/* The boot record (apps/os/os-boot.h): the frames carry its epoch and generation. */
static const struct {uint64_t epoch,generation;} boot={17,21};
#define os_boot() (&boot)
/* The NPU report answers once the NPU service has been opened; this model never opens it. */
static int os_service_started(unsigned service){(void)service;return 0;}
static unsigned usb0_service_again, notifications, reason;
static int export_live=1, board_alive=1, deny_alloc, ready=1;
static jmp_buf stopped;
#define BOARD_PROGRESS(id) ((void)0)

typedef void *TaskHandle_t;
static void app(void){}
static const struct {void (*main)(void);} ss_application={app};
/* os_host_memory takes the OS's own frame first and the application's mailbox frame second. */
static void *os_owner_memory(size_t bytes,size_t align,unsigned attrs)
{
    assert(!align&&attrs==OS_MEMORY_CACHED);
    ++allocated;alloc_bytes=bytes;
    if(allocated%2==0)os_bytes=bytes;else app_bytes=bytes;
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
static int os_application_export_live(void){return export_live;}
static void os_wake(TaskHandle_t t){(void)t;}
static TaskHandle_t xTaskGetCurrentTaskHandle(void){return NULL;}
static uint64_t a733_smp_counter(void){return 0;}
static int application_wait_until_unless(uint64_t until,int (*done)(void)){(void)until;(void)done;abort();}
static void os_usb0_notify(void){++notifications;}
/* SS_HOST_MEMORY_OP: the OS serves memory once halted, and only what its tables map as Normal. The model maps the
 * process's memory as Normal write-back, except the page of `unmapped`. */
#include "a733_mapping_check.h"
static int halted,snapshot_ready,revoke_snapshot,translation_calls;
static int os_stop_halted(void){return halted;}
static int os_stop_snapshot_ready(void){return snapshot_ready;}
static _Alignas(4096) uint8_t unmapped[4096];
int aarch64_device_translate(uintptr_t a,int write,struct aarch64_translation *t)
{
    (void)write;++translation_calls;
    if(revoke_snapshot)snapshot_ready=0;
    if(a>>12==(uintptr_t)unmapped>>12)return 0;
    t->physical=a;t->attributes=0xff;t->shareability=3;return 1;
}
static _Noreturn void stop(unsigned site,int result_code){(void)result_code;reason=site;longjmp(stopped,1);}

static unsigned tud_vendor_available(void){return (unsigned)(rx_len-rx_cursor);}
static unsigned tud_vendor_read(void *p,unsigned n)
{
    if(n>7)n=7;
    memcpy(p,rxbuf+rx_cursor,n);
    rx_cursor+=n;
    return n;
}
static void tud_vendor_read_flush(void){rx_cursor=rx_len;}
/* Bytes the controller holds (one packet) still reach the host; the FIFO behind them is dropped. */
static size_t held;
static void tud_vendor_write_clear(void){tx_bytes=tx_done+held;}
static int in_busy;
static bool usbd_edpt_busy(uint8_t port,uint8_t address){assert(!port&&address==0x81);return in_busy;}
typedef struct {
    struct {uint8_t recipient:5,type:2,direction:1;} bmRequestType_bit;
    uint8_t bRequest;uint16_t wValue,wIndex,wLength;
} tusb_control_request_t;
enum { TUSB_DIR_OUT=0, TUSB_REQ_TYPE_VENDOR=2, TUSB_REQ_RCPT_DEVICE=0, CONTROL_STAGE_SETUP=1, CONTROL_STAGE_ACK=3 };
static unsigned statuses;
static bool tud_control_status(uint8_t port,const tusb_control_request_t *setup){(void)port;(void)setup;++statuses;return true;}
/* The console (apps/os/console.h): a command prints its line back, then ends with the line's length as its status. */
int os_console_begin(const char *line,size_t bytes) __attribute__((weak));
int os_console_output(uint8_t *out,size_t cap,size_t *taken) __attribute__((weak));
void os_console_end(void) __attribute__((weak));
void os_console_asked(void) __attribute__((weak));
static char console_line[SS_HOST_CONSOLE_LINE_MAX];
static size_t console_bytes,console_printed;
static unsigned console_ends,console_running;
int os_console_begin(const char *line,size_t bytes)
{
    assert(bytes&&bytes<=sizeof console_line&&!console_running);
    memcpy(console_line,line,bytes);console_bytes=bytes;console_printed=0;console_running=1;return 1;
}
int os_console_output(uint8_t *out,size_t cap,size_t *taken)
{
    assert(console_running);
    size_t n=console_bytes-console_printed;if(n>cap)n=cap;
    memcpy(out,console_line+console_printed,n);console_printed+=n;*taken=n;
    if(n)return -1;
    console_running=0;return (int)console_bytes;
}
void os_console_end(void){++console_ends;console_running=0;}
/* Each request for the running command's output is an ask: the console ends a command whose host stops asking. */
static unsigned console_asks;
void os_console_asked(void){assert(console_running);++console_asks;}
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

static void feed_bytes(const void *p,size_t n)
{
    assert(rx_cursor==rx_len&&n<=sizeof rxbuf);
    memcpy(rxbuf,p,n);rx_len=n;rx_cursor=0;
    while(tud_vendor_available())exchange();
}
static void feed(struct ss_host_request r){rx=r;feed_bytes(&r,sizeof r);}
/* One OS frame, all of it sent: its header in h, its payload at wire+sizeof(h). */
static struct ss_host_frame os_frame_sent(void)
{
    tx_bytes=tx_done=0;
    for(unsigned i=0;i<8&&!frame_bytes;++i)exchange();
    assert(frame_bytes);
    size_t bytes=frame_bytes;
    while(tx_done<bytes){exchange();size_t n=tx_bytes-tx_done;assert(n);tx_done+=n;tud_vendor_tx_cb(0,n);}
    assert(!frame_bytes);
    struct ss_host_frame h;memcpy(&h,wire,sizeof(h));
    assert(h.magic==SS_FRAME_MAGIC&&sizeof(h)+h.bytes==bytes);
    return h;
}
static void refused_with(struct ss_host_request r,const char *why)
{
    feed(r);
    struct ss_host_frame h=os_frame_sent();
    assert(h.op==r.op&&h.state==SS_HOST_REFUSED&&h.bytes==strlen(why)&&!memcmp(wire+sizeof(h),why,h.bytes));
}
static void reset_request(void)
{
    tusb_control_request_t setup={{TUSB_REQ_RCPT_DEVICE,TUSB_REQ_TYPE_VENDOR,TUSB_DIR_OUT},SS_HOST_RESET_REQUEST,0,0,0};
    unsigned before=statuses;
    assert(tud_vendor_control_xfer_cb(0,CONTROL_STAGE_SETUP,&setup)&&statuses==before+1);
    assert(tud_vendor_control_xfer_cb(0,CONTROL_STAGE_ACK,&setup)&&statuses==before+1);
}
static void channel_cases(void)
{
    struct ss_host_request req;
    /* Unknown and malformed requests are refused, with the rest of the OUT stream; the OS keeps serving. */
    refused_with((struct ss_host_request){.op=0x90},"no such operation");
    refused_with((struct ss_host_request){.op=SS_HOST_RESULT_OP},"malformed result request");
    refused_with((struct ss_host_request){.op=SS_HOST_CONSOLE_OP,.count=64},"no command is running");
    refused_with((struct ss_host_request){.op=SS_HOST_CONSOLE_OP,.flags=SS_HOST_CONSOLE_RUN,.count=64,
        .argument=SS_HOST_CONSOLE_LINE_MAX+1},"a command line has 1 to 256 bytes");
    refused_with((struct ss_host_request){.op=SS_HOST_CONSOLE_OP,.flags=SS_HOST_CONSOLE_RUN},"malformed console request");
    refused_with((struct ss_host_request){.op=SS_HOST_CONSOLE_OP,.flags=7,.count=8},"malformed console request");
    /* Memory: malformed, before the halt, unsafe halt, unmapped, revoked or successful. */
    static uint8_t memory[100];
    for(unsigned i=0;i<sizeof memory;++i)memory[i]=(uint8_t)(i*7+3);
    refused_with((struct ss_host_request){.op=SS_HOST_MEMORY_OP,.argument=(uintptr_t)memory},"malformed memory request");
    refused_with((struct ss_host_request){.op=SS_HOST_MEMORY_OP,.count=100,.argument=(uintptr_t)memory},
        "memory is read only once the board has halted");
    halted=1;
    refused_with((struct ss_host_request){.op=SS_HOST_MEMORY_OP,.count=100,.argument=(uintptr_t)memory},
        "memory readback requires a quiescent halt");
    assert(!translation_calls);
    snapshot_ready=1;
    refused_with((struct ss_host_request){.op=SS_HOST_MEMORY_OP,.count=8,.argument=(uintptr_t)unmapped},
        "the OS does not map that memory as Normal");
    revoke_snapshot=1;
    refused_with((struct ss_host_request){.op=SS_HOST_MEMORY_OP,.count=100,.argument=(uintptr_t)memory},
        "memory readback requires a quiescent halt");
    revoke_snapshot=0;snapshot_ready=1;
    feed((struct ss_host_request){.op=SS_HOST_MEMORY_OP,.count=100,.argument=(uintptr_t)memory});
    {struct ss_host_frame m=os_frame_sent();
     assert(m.op==SS_HOST_MEMORY_OP&&m.state==1&&m.bytes==100&&m.total==100&&!memcmp(wire+sizeof(m),memory,100));}
    /* A console command: the line follows its request, possibly in pieces; output pages of count bytes, then the end
     * with the exit status. The console still runs when a halted snapshot is refused. */
    snapshot_ready=0;
    static const char text[]="log -i usb";
    struct {struct ss_host_request r;char line[sizeof text-1];} __attribute__((packed)) run=
        {{.op=SS_HOST_CONSOLE_OP,.flags=SS_HOST_CONSOLE_RUN,.count=4,.argument=sizeof text-1},{0}};
    memcpy(run.line,text,sizeof text-1);
    feed_bytes(&run,sizeof run);
    struct ss_host_frame h=os_frame_sent();
    assert(h.op==SS_HOST_CONSOLE_OP&&h.state==SS_HOST_CONSOLE_OUTPUT&&h.bytes==4&&!h.offset&&!memcmp(wire+sizeof(h),"log ",4));
    size_t offset=4;
    for(;;){
        unsigned asks=console_asks;
        feed((struct ss_host_request){.op=SS_HOST_CONSOLE_OP,.count=4});
        assert(console_asks==asks+1);
        h=os_frame_sent();
        assert(h.offset==offset&&!memcmp(wire+sizeof(h),text+offset,h.bytes));
        offset+=h.bytes;
        if(h.state==SS_HOST_CONSOLE_DONE)break;
        assert(h.state==SS_HOST_CONSOLE_OUTPUT&&h.bytes);
    }
    assert(offset==sizeof text-1&&h.total==sizeof text-1);
    /* A host whose bulk wait ended just as the command did asks again: refused, and no ask. */
    unsigned asks=console_asks;
    refused_with((struct ss_host_request){.op=SS_HOST_CONSOLE_OP,.count=4},"no command is running");
    assert(console_asks==asks);
    /* The vendor reset request ends a running command and drops a half-read line. */
    feed_bytes(&run,sizeof run);
    exchange();     /* the line is whole: the next pass starts it */
    assert(console_running);
    unsigned ends=console_ends;
    tx_bytes=tx_done=0;reset_request();
    assert(!console_running&&console_ends==ends+1&&!frame_bytes);
    feed_bytes(&run,sizeof run.r+3);
    reset_request();
    feed((struct ss_host_request){.op=0x90});
    h=os_frame_sent();assert(h.state==SS_HOST_REFUSED&&h.op==0x90);
    /* Any other control request is not this interface's. */
    tusb_control_request_t other={{TUSB_REQ_RCPT_DEVICE,TUSB_REQ_TYPE_VENDOR,TUSB_DIR_OUT},SS_HOST_RESET_REQUEST,1,0,0};
    assert(!tud_vendor_control_xfer_cb(0,CONTROL_STAGE_SETUP,&other));
    other.wValue=0;other.bRequest=2;assert(!tud_vendor_control_xfer_cb(0,CONTROL_STAGE_SETUP,&other));
    /* A reset withdraws a request the application has not taken. */
    feed((struct ss_host_request){.op=SMALL_OP});
    assert(app_waiting);
    reset_request();
    assert(!app_waiting&&!app_abandoned&&ss_host_recv(&req,0)==0);
    /* A request the application holds at the reset: its reply is dropped when it comes, and the next request waits
     * for that. Disconnect and configuration reset the same way. */
    feed((struct ss_host_request){.op=SMALL_OP});
    assert(ss_host_recv(&req,0)==1);
    tud_umount_cb();
    assert(app_abandoned);
    refused_with((struct ss_host_request){.op=SMALL_OP},"an application request is pending");
    struct ss_host_reply small={.version=1,.state=1,.bytes=3,.data=source};
    assert(ss_host_send(&small)==1);
    tud_mount_cb();
    exchange();
    assert(!app_abandoned&&!os_host_reply());
    feed((struct ss_host_request){.op=SMALL_OP});
    assert(app_waiting&&ss_host_recv(&req,0)==1&&ss_host_send(&small)==1);
    h=os_frame_sent();assert(h.op==SMALL_OP&&h.state==1&&h.bytes==3&&!os_host_reply());
    /* A packet in flight at the reset completes after it: that completion is not the next frame's. */
    feed((struct ss_host_request){.op=0x90});
    tx_bytes=tx_done=0;exchange();exchange();
    assert(frame_bytes&&tx_bytes);
    held=tx_bytes<PANEL_BYTES?tx_bytes:PANEL_BYTES;in_busy=1;
    reset_request();
    in_busy=0;
    assert(!frame_bytes&&tx_bytes==held);
    tud_vendor_tx_cb(0,(uint32_t)held);
    held=0;
    feed((struct ss_host_request){.op=0x90});
    h=os_frame_sent();assert(h.state==SS_HOST_REFUSED);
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
    assert(os_host_memory()&&allocated==3);
    /* The OS's frame holds a uint16_t page of the result; the application's its own largest reply. */
    assert(os_bytes==sizeof(struct ss_host_frame)+UINT16_MAX);
#ifdef LEGACY
    const uint32_t max_reply=SS_HOST_PAYLOAD_BYTES;
#else
    const uint32_t max_reply=LARGE_REPLY;
#endif
    assert(app_bytes==sizeof(struct ss_host_frame)+max_reply);
    for(size_t i=0;i<sizeof(source);++i)source[i]=(i*17+i/509)%251;
    result.header.bytes=sizeof(result);
    memcpy(result.payload,source,sizeof(source));
    struct ss_host_request req;
    struct ss_host_reply reply={.version=34,.state=1,.total=987654,.bytes=max_reply+1,.tag={4,7,9},.data=source};
    feed((struct ss_host_request){.op=LARGE_OP,.offset=593,.count=0});
    assert(app_waiting&&ss_host_recv(&req,0)==1&&req.op==LARGE_OP&&ss_host_recv(&req,0)==0);
    assert(ss_host_send(&reply)==-1&&!notifications);
    reply.bytes=max_reply;
    assert(ss_host_send(&reply)==1&&notifications==1&&ss_host_send(&reply)==-1);
    memset(source,0,sizeof(source));
    export_live=0;exchange();assert(app_waiting&&!tx_bytes);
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

    channel_cases();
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
    page = next(line for line in (ROOT / 'apps/os/application.h').read_text().splitlines()
                if line.startswith('#define OS_HOST_CONSOLE_PAGE '))
    usb = (ROOT / 'apps/os/usb0.c').read_text()
    source = args.output / 'usb0-host-reply.c'
    source.write_text(page + '\n' + FIXTURE + app[app.index('extern const uint32_t ss_host_reply_limits'):] +
                      usb[usb.index('static _Alignas(8) union'):usb.index('void board_usb0_task')] + CASES)
    for mode in ('declared', 'legacy', 'invalid'):
        binary = args.output / mode
        subprocess.run([CLANG, '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=address,undefined', '-I', ROOT / 'include', '-I', ROOT / 'apps/os',
                        '-D' + mode.upper(), source, '-o', binary], check=True, env=environment())
        subprocess.run([binary], check=True, env=environment())
    print('PASS USB0 declared and legacy replies, paged OS results, refusals, the console, channel resets and transfer '
          'failure ownership')


if __name__ == '__main__':
    main()
