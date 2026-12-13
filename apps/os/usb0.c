/* The OS owns USB0. Application requests cross a task-notified mailbox; no
 * application code runs in the privileged USB owner. Console commands run on the
 * console task (apps/os/console.c); this task copies their line and output.
 *
 * The host's input never stops the OS: a request the OS does not serve gets a
 * refusal frame (SS_HOST_REFUSED, include/sunstone_session.h), and a request
 * that TinyUSB fails is stalled. stop() remains for the OS's own invariants and
 * for the end of the session. */
#include "os.h"
#include "cpu-return.h"
#include "quiesce.h"
#include "sunstone_stack_callbacks.h"
#include "application.h"
#include "../board/application.h"
#include "../board/session.h"
#include "boot.h"
#include "platform.h"
#include "tusb.h"
#include "device/dcd.h"
#include <string.h>
#include "sunstone_crumb.h"
#include "sunstone_usb0_stop.h"
enum { USB0_UNSTARTED, USB0_STARTED, USB0_SEALED };
static atomic_uint usb0_startup;
static enum os_quiesce_result usb0_quiesce_step(struct os_quiesce *);
static struct os_quiesce usb0_quiesce={
    .owner=OS_QUIESCE_USB0,.order=OS_QUIESCE_DEVICES,.step=usb0_quiesce_step
};
/* Only inspect these owner fields after sealing startup. The constructor
 * copies configuration without calling providers or touching the controller. */
static int usb0_untouched(void)
{
    const struct a733_native_usb *p=&providers.shared;
    if(p->usb_step||p->usb_rail_index||p->usb_step_result||p->usb_io_denial||p->usb_provider_denial||
       atomic_load_explicit(&p->usb_prepared,memory_order_acquire)||
       p->usb.stage||p->usb.step||p->usb.fault||p->usb.held||
       atomic_load_explicit(&p->usb.busy,memory_order_acquire)||
       p->usb.wrote||p->usb.writes_attempted||p->usb.writes_completed||p->usb.poll_writes||
       p->usb.last_now||p->usb.wait_until||p->usb.last_address||p->usb.last_sample_us||
       p->usb.failure.kind||p->usb.token.id||p->usb_rail.id||p->usb_power.provider)return 0;
    for(unsigned i=0;i<4;++i)if(p->usb_request[i].id)return 0;
    return 1;
}
static enum os_quiesce_result usb0_quiesce_step(struct os_quiesce *q)
{
    unsigned state=USB0_UNSTARTED;
    if(atomic_compare_exchange_strong_explicit(&usb0_startup,&state,USB0_SEALED,
        memory_order_acq_rel,memory_order_acquire))state=USB0_SEALED;
    if(state==USB0_SEALED&&usb0_untouched())return OS_QUIESCE_DONE;
    const unsigned reason=state==USB0_SEALED?USB0_STOP_RETURN_PROOF:USB0_STOP_RETURN_ACTIVE;
    (void)os_quiesce_fault(q,SUNSTONE_CRUMB_FAIL_RETURN|(SUNSTONE_CRUMB_FAIL_USB0<<12)|reason,
        state,__builtin_return_address(0));
    return OS_QUIESCE_FAULT;
}
static int usb0_claim_start(void)
{
    unsigned state=USB0_UNSTARTED;
    return atomic_compare_exchange_strong_explicit(&usb0_startup,&state,USB0_STARTED,
        memory_order_acq_rel,memory_order_acquire);
}
static void usb0_wait_retire(void);
static _Noreturn void stop(unsigned reason,int result)
{
    const unsigned provider=reason==USB0_STOP_START_PROVIDER||reason==USB0_STOP_PROVIDER_RETAIN;
    const unsigned step=provider?(providers.shared.usb_step|(providers.shared.usb_rail_index<<8)):0;
    const uint32_t site=SUNSTONE_CRUMB_FAIL_RETURN|(SUNSTONE_CRUMB_FAIL_USB0<<12)|reason|((step&0x7fff)<<16);
    usb0_wait_retire();
    if(!os_quiesce_fault(&usb0_quiesce,site,(uint32_t)result,__builtin_return_address(0)))
        board_fail_at(site,(uint32_t)result,__builtin_return_address(0));
    for(;;)vTaskSuspend(NULL);
}
void board_usb0_provider_fail(void *unused)
{(void)unused;stop(USB0_STOP_PROVIDER_RETAIN,providers.shared.usb.failure.callback_result);}
static int usb0_live(void)
{
    if(os_cpu_return_failing()||os_quiesce_requested(&usb0_quiesce))stop(USB0_STOP_RETURN_ACTIVE,USB0_STARTED);
    return board_live(NULL);
}
/* The ROM's IDs in every lifetime, because the host's access rule grants only those on a board's port; bcdDevice
 * (USB0_BCD, 0x0100) tells this device from the ROM's FEL device (tools/usb-access.py discover()). */
#define USB0_PID 0xefe8
#define USB0_PRODUCT "sunstoneos native OS"
#define USB0_SERIAL "sunstoneos-a733-board"
#define USB0_LIVE() usb0_live()
#define USB0_PROVIDERS (&providers.shared)
#define USB0_STOP(reason,result) stop(reason,result)
#define USB0_PROVIDER_RESULT(result) (providers.shared.usb_step_result)
static void usb0_wait_service(int busy,uint64_t start);
static void usb0_wait_start(void);
static void usb0_wait_retry(void);
#define USB0_SERVICE_WAIT(busy,start) usb0_wait_service(busy,start)
#define USB0_START_WAIT() usb0_wait_start()
#define USB0_RETRY_WAIT() usb0_wait_retry()
/* TinyUSB asserts on requests the host can send: an invalid request type, endpoint number or configuration index
 * (device/usbd.c). The assertion fails its call and TinyUSB stalls the request, so the OS logs the first and serves on. */
static void usb0_assert(void);
#define USB0_ASSERT() usb0_assert()
#include "../board/usb0_service.h"
#include "usb0-wait.h"
#ifdef SUNSTONE_A733_FAULT_PAGE
#include "a733_fault.h"
#endif
#include "thermal-report.h"
#include "perf.h"
#include "device/usbd_pvt.h"
#ifdef SUNSTONE_SYSINFO_LOG
#include "sunstone_log_owner.h"
#endif
/* The console (apps/os/console.c), in every image. */
#include "console.h"
/* A device-stack assertion stalls the request (TU_ASSERT returns false): log the first, count them all. */
static unsigned asserts;
static void usb0_assert(void)
{
#ifdef SUNSTONE_SYSINFO_LOG
    static const char text[]="request failed in the device stack; stalled";
    if(!asserts)(void)os_log_append(portGET_CORE_ID(),SS_LOG_WARNING,SS_LOG_USB,text,sizeof text-1);
#endif
    ++asserts;
}
/* Operations 5, 6 and 8 return fixed records without a frame header. */
static _Alignas(8) union {
#ifdef SUNSTONE_A733_FAULT_PAGE
    struct a733_fault_report fault;
#endif
    uint8_t npu[OS_NPU_REPORT_BYTES],perf[OS_PERF_REPORT_BYTES];
} report;

/* The frame being sent. */
static const uint8_t *output;
static size_t frame_bytes,sent,transferred;
/* 1 while a frame is queued or in flight: the owner's copy of frame_bytes != 0 for other tasks (os_usb0_sending). */
static atomic_uint sending;
int os_usb0_sending(void){return (int)atomic_load_explicit(&sending,memory_order_acquire);}
static unsigned stale_in;       /* 1: an IN transfer queued before the last channel reset has yet to complete */
/* The request being read, and a console line after it. */
static struct ss_host_request request;
static unsigned used;
static char line[SS_HOST_CONSOLE_LINE_MAX];
static size_t line_need,line_used;
/* The application's request: offered, then its reply in flight; abandoned by a reset while the application holds it. */
static unsigned app_waiting,app_abandoned,app_frame,app_success;
/* The console: a RUN waiting for the console to end its previous command; the host waiting for output; a command
 * started on this channel whose end the host has not been sent. */
static unsigned console_run,console_wait,console_active;
static uint16_t console_count;
static uint32_t console_offset;

void tud_suspend_cb(bool wake){(void)wake;}
void tud_vendor_tx_cb(uint8_t interface,uint32_t bytes)
{
    if(stale_in){stale_in=0;return;}
    if(interface||!board_live(NULL)||bytes>sent-transferred||(app_success&&usb0_export_live()<0))stop(USB0_STOP_TX_TRANSFER,0);
    transferred+=bytes;
    if(transferred==frame_bytes&&sent==frame_bytes){
        if(app_frame)os_host_delivered();
        frame_bytes=0;app_frame=0;atomic_store_explicit(&sending,0,memory_order_release);
    }
}
/* Drop every request, reply and command of the channel, and both FIFOs: on the host's reset request, at configuration
 * and at disconnect (a bus reset is followed by configuration). Bytes of a packet the controller already holds still
 * reach the host, which drains them after its reset; their completion is the stale one tud_vendor_tx_cb skips. */
static void channel_reset(void)
{
    if(app_frame)os_host_delivered();
    if(app_waiting&&!os_host_abandon())app_abandoned=1;
    output=NULL;frame_bytes=sent=transferred=0;atomic_store_explicit(&sending,0,memory_order_release);
    used=0;line_need=line_used=0;
    app_waiting=app_frame=app_success=0;
    console_run=console_wait=console_active=0;
    os_console_end();
    tud_vendor_read_flush();
    stale_in=usbd_edpt_busy(0,0x81);
    tud_vendor_write_clear();
}
void tud_mount_cb(void){channel_reset();}
void tud_umount_cb(void){channel_reset();}
bool tud_vendor_control_xfer_cb(uint8_t rhport,uint8_t stage,const tusb_control_request_t *setup)
{
    if(setup->bmRequestType_bit.direction!=TUSB_DIR_OUT||setup->bmRequestType_bit.type!=TUSB_REQ_TYPE_VENDOR||
       setup->bmRequestType_bit.recipient!=TUSB_REQ_RCPT_DEVICE||setup->bRequest!=SS_HOST_RESET_REQUEST||
       setup->wValue||setup->wIndex||setup->wLength)return false;
    if(stage!=CONTROL_STAGE_SETUP)return true;
    channel_reset();
    return tud_control_status(rhport,setup);
}
static void queue(const void *data,size_t bytes)
{output=data;frame_bytes=bytes;sent=transferred=0;usb0_service_again=1;atomic_store_explicit(&sending,bytes!=0,memory_order_release);}
static struct ss_host_frame *os_reply(unsigned state,size_t bytes,uint32_t total,uint32_t offset,uint8_t op)
{
    struct ss_host_frame *h=os_host_frame();
    *h=(struct ss_host_frame){.magic=SS_FRAME_MAGIC,.version=1,.state=state,.bytes=(uint32_t)bytes,.total=total,
        .offset=offset,.op=op,.epoch=board.session.epoch,.generation=board.session.generation};
    return h;
}
/* After a refused request the OUT stream may not start at a request: drop what has arrived. */
static void refuse(uint8_t op,const char *why)
{
    size_t n=strlen(why);
    struct ss_host_frame *h=os_reply(SS_HOST_REFUSED,n,0,0,op);
    memcpy(h+1,why,n);
    tud_vendor_read_flush();
    queue(h,sizeof(*h)+n);
}
static void console_request(void)
{
    if(!request.count||request.offset){refuse(request.op,"malformed console request");return;}
    if(request.flags==SS_HOST_CONSOLE_RUN){
        if(!request.argument||request.argument>sizeof line){refuse(request.op,"a command line has 1 to 256 bytes");return;}
        console_wait=console_run=0;
        console_count=request.count;line_need=(size_t)request.argument;line_used=0;
        return;
    }
    if(request.flags||request.argument){refuse(request.op,"malformed console request");return;}
    if(!console_active&&!console_run){refuse(request.op,"no command is running");return;}
    console_count=request.count;console_wait=1;
    os_console_asked();
}
static void os_request(void)
{
    if(request.op==SS_HOST_RESULT_OP){
        if(request.flags||!request.count||request.argument){refuse(request.op,"malformed result request");return;}
        unsigned ready=os_application_finished();
        /* The published record, or the fixed one after a failure (os_application_result). */
        const struct ss_result *r=os_application_result();
        size_t total=(size_t)r->bytes;
        if(total>UINT32_MAX)stop(USB0_STOP_RESULT_REQUEST,0);
        size_t n=0;
        struct ss_host_frame *h=os_host_frame();
        if(ready&&request.offset<total){n=total-request.offset;if(n>request.count)n=request.count;
            if(n>os_host_frame_bytes())n=os_host_frame_bytes();
            memcpy(h+1,(const uint8_t *)r+request.offset,n);}
        os_reply(ready,n,(uint32_t)total,request.offset,request.op);
        queue(h,sizeof(*h)+n);return;
    }
    if(request.op==SS_HOST_CONSOLE_OP){console_request();return;}
#ifdef SUNSTONE_A733_FAULT_PAGE
    if(request.op==5){if(request.flags||request.offset||request.count||request.argument){refuse(request.op,"malformed fault request");return;}
        report.fault=a733_fault_previous;queue(&report.fault,sizeof(report.fault));return;}
#endif
    /* Operation 6 exists for a session that grants the NPU. */
    if(request.op==6&&os_granted(OS_GRANT_NPU)){
        if(request.flags||request.offset||request.count||request.argument){refuse(request.op,"malformed NPU request");return;}
        os_npu_report_copy(report.npu);queue(report.npu,sizeof(report.npu));return;}
    /* Operations 7 and 8 exist for a session that grants the CPU clock, and the second for one that grants perf. */
    if(request.op==7&&os_granted(OS_GRANT_CPU_CLOCK)){
        if(request.flags||!request.count){refuse(request.op,"malformed thermal request");return;}
        struct ss_host_frame *h=os_host_frame();
        size_t copied=0,cap=request.count<os_host_frame_bytes()?request.count:os_host_frame_bytes();uint32_t total=0;
        int r=os_thermal_report_copy(request.argument,request.offset,(uint16_t)cap,(uint8_t *)(h+1),&copied,&total);
        if(r!=1)copied=0;
        os_reply(r<0?2:r?1:0,copied,total,request.offset,request.op);
        queue(h,sizeof(*h)+copied);return;}
    if(request.op==8&&os_perf_enabled()){unsigned command=request.flags;
        if(request.count||command>OS_PERF_SWITCH||(command!=OS_PERF_SWITCH&&(request.offset||request.argument))||
           (request.offset&~OS_PERF_SELECTION_MASK)){refuse(request.op,"malformed performance request");return;}
        os_perf_usb(command,request.offset,request.argument,report.perf);queue(report.perf,sizeof(report.perf));return;}
    refuse(request.op,"no such operation in this session");
}
static void application_request(void)
{
    if(app_waiting||app_abandoned){refuse(request.op,"an application request is pending");return;}
    if(!os_host_offer(&request)){refuse(request.op,"the application takes no requests");return;}
    app_waiting=1;
}
/* The console's next frame: output once there is some, or the end. 1 when a frame was queued. */
static int console_reply(void)
{
    struct ss_host_frame *h=os_host_frame();
    size_t cap=os_host_frame_bytes(),n=0;
    if(cap>console_count)cap=console_count;
    int status=os_console_output((uint8_t *)(h+1),cap,&n);
    if(!n&&status<0)return 0;
    os_reply(status<0?SS_HOST_CONSOLE_OUTPUT:SS_HOST_CONSOLE_DONE,n,status<0?0:(uint32_t)status,console_offset,SS_HOST_CONSOLE_OP);
    console_offset+=(uint32_t)n;console_wait=0;
    if(status>=0)console_active=0;
    queue(h,sizeof(*h)+n);return 1;
}
static void exchange(void)
{
    BOARD_PROGRESS(BOARD_SERVICE_USB0);
#ifdef SUNSTONE_SYSINFO_LOG
    os_application_log_main();
#endif
    if(frame_bytes){if(!board_live(NULL))stop(USB0_STOP_OUTPUT_LIVE,0);
        if(app_success){int live=usb0_export_live();if(live<0)stop(USB0_STOP_OUTPUT_EXPORT,live);if(!live)return;}
        /* The TinyUSB FIFO accepts a uint16_t count per write and starts
         * packet transmission as it fills. Flush the final partial packet. */
        uint32_t n=tud_vendor_write_available();
        if(n>frame_bytes-sent)n=(uint32_t)(frame_bytes-sent);
        if(n){
            uint32_t wrote=tud_vendor_write(output+sent,n);
            if(wrote>n)stop(USB0_STOP_TX_TRANSFER,0);
            sent+=wrote;
        }
        if(sent==frame_bytes)tud_vendor_flush();
        return;}
    /* A reply the application finished after the host reset the channel. */
    if(app_abandoned&&os_host_reply()){os_host_delivered();app_abandoned=0;}
    if(app_waiting){
        struct ss_host_frame *h=os_host_reply();
        int live=1;
        if(h&&h->state==1){live=usb0_export_live();if(live<0)stop(USB0_STOP_REPLY_EXPORT,live);}
        if(h&&live){
            h->storage=atomic_load_explicit(&board.result,memory_order_acquire);
            app_frame=1;app_success=h->state==1;app_waiting=0;queue(h,sizeof(*h)+(size_t)h->bytes);return;
        }
    }
    if(console_run){
        int started=os_console_begin(line,line_used);
        if(started<0){console_run=0;refuse(SS_HOST_CONSOLE_OP,"the console is not running");return;}
        if(started){console_run=0;console_active=console_wait=1;console_offset=0;}
    }
    if(console_wait&&!console_run&&console_reply())return;
    unsigned available=tud_vendor_available();if(!available)return;
    if(line_need){
        size_t n=line_need-line_used;if(n>available)n=available;
        unsigned got=tud_vendor_read(line+line_used,(uint32_t)n);if(got>n)stop(USB0_STOP_RECEIVE,(int)got);
        line_used+=got;
        if(line_used==line_need){line_need=0;console_run=1;usb0_service_again=1;}
        return;
    }
    unsigned n=sizeof(request)-used;if(n>available)n=available;
    unsigned got=tud_vendor_read((uint8_t *)&request+used,n);if(got>n)stop(USB0_STOP_RECEIVE,(int)got);used+=got;
    if(used!=sizeof(request))return;used=0;
    app_success=0;
    if(request.op>=SS_HOST_OS_FIRST||(request.op>=SS_HOST_OS_REPORT_FIRST&&request.op<=SS_HOST_OS_REPORT_LAST))os_request();
    else application_request();
}
void board_usb0_task(void *unused)
{
    (void)unused;
    if(!os_granted(OS_GRANT_USB0))for(;;)vTaskSuspend(NULL);
    SS_STACK_TARGET(os_quiesce.step, usb0_quiesce_step);
    SS_STACK_TARGET(os_quiesce.expired, 0);
    if(!os_quiesce_register(&usb0_quiesce))stop(USB0_STOP_REGISTRATION,0);
    if(!usb0_claim_start())for(;;)vTaskSuspend(NULL);
    if(!usb0_wait_bind())stop(USB0_STOP_REGISTRATION,1);
    usb0_service_start();os_application_usb_ready();usb0_service_run(exchange);
}
