/* The OS owns USB0. Application requests cross a task-notified mailbox; no
 * application code runs in the privileged USB owner. */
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
    /* After the host's stop closed the board, losing it is the expected end, not a failure: the stop is the record. */
    if(board_resident_completion_stop())for(;;)vTaskSuspend(NULL);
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
/* The host's access rule grants the runner only 1f3a:efe8 on a board's port (tools/usb-access.py, session_rule), so
 * every lifetime uses that ID; bcdDevice 0x0100 and the product string tell this device from the boot ROM's FEL
 * device (bcdDevice 0x02b3). */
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
#include "../board/usb0_service.h"
#include "usb0-wait.h"
#ifdef SUNSTONE_A733_FAULT_PAGE
#include "a733_fault.h"
#endif
#include "thermal-report.h"
#include "perf.h"
/* Operations 5, 6 and 8 return fixed records without a frame header. */
static _Alignas(8) union {
#ifdef SUNSTONE_A733_FAULT_PAGE
    struct a733_fault_report fault;
#endif
    uint8_t npu[OS_NPU_REPORT_BYTES],perf[OS_PERF_REPORT_BYTES];
} report;
static const uint8_t *output;
static size_t frame_bytes,sent,transferred;
static struct ss_host_request request;
static unsigned used,waiting,app_frame,app_success,stop_frame;
void tud_mount_cb(void){}
void tud_umount_cb(void){}
void tud_suspend_cb(bool wake){(void)wake;}
void tud_vendor_rx_cb(uint8_t interface,const uint8_t *buffer,uint32_t bytes)
{(void)buffer;(void)bytes;if(interface)stop(USB0_STOP_RX_INTERFACE,interface);}
void tud_vendor_tx_complete_cb(uint8_t interface){if(interface)stop(USB0_STOP_TX_INTERFACE,interface);}
void tud_vendor_tx_cb(uint8_t interface,uint32_t bytes)
{
    if(interface||!board_live(NULL)||bytes>sent-transferred||(app_success&&usb0_export_live()<0))stop(USB0_STOP_TX_TRANSFER,0);
    transferred+=bytes;
    if(transferred==frame_bytes&&sent==frame_bytes){if(app_frame)os_host_delivered();
        /* The stop takes effect once the host holds its acknowledgement, so closing the board cannot cut the reply. */
        if(stop_frame&&!os_resident_host_stop())stop(USB0_STOP_STOP_REQUEST,1);
        frame_bytes=0;app_frame=0;stop_frame=0;}
}
static void queue(const void *data,size_t bytes)
{output=data;frame_bytes=bytes;sent=transferred=0;usb0_service_again=1;}
static int os_request(void)
{
    if(request.op==SS_HOST_RESULT_OP){
        if(request.flags||!request.count||request.argument)stop(USB0_STOP_RESULT_REQUEST,0);
        struct ss_host_frame *h=os_host_frame();
        unsigned ready=os_application_finished();
        /* The published record, or the fixed one after a failure (os_application_result). */
        const struct ss_result *r=os_application_result();
        size_t total=(size_t)r->bytes;
        if(total>UINT32_MAX)stop(USB0_STOP_RESULT_REQUEST,0);
        size_t n=0;
        if(ready&&request.offset<total){n=total-request.offset;if(n>request.count)n=request.count;
            memcpy(h+1,(const uint8_t *)r+request.offset,n);}
        *h=(struct ss_host_frame){.magic=SS_FRAME_MAGIC,.version=1,.state=ready,.bytes=n,
            .total=total,.offset=request.offset,.op=request.op,.epoch=board.session.epoch,.generation=board.session.generation};
        queue(h,sizeof(*h)+n);return 1;
    }
    /* The host's stop (SS_HOST_STOP_OP): the resident lifetime accepts it (state 1) and, once the frame is delivered,
     * its supervisor ends renewal at its next pass; another lifetime refuses it (state 2). */
    if(request.op==SS_HOST_STOP_OP){
        if(request.flags||request.offset||request.count||request.argument)stop(USB0_STOP_STOP_REQUEST,0);
        struct ss_host_frame *h=os_host_frame();
        stop_frame=os_lifetime()==A733_LIFETIME_RESIDENT;
        *h=(struct ss_host_frame){.magic=SS_FRAME_MAGIC,.version=1,.state=stop_frame?1:2,.op=request.op,
            .epoch=board.session.epoch,.generation=board.session.generation};
        queue(h,sizeof(*h));return 1;
    }
#ifdef SUNSTONE_A733_FAULT_PAGE
    if(request.op==5){if(request.flags||request.offset||request.count||request.argument)stop(USB0_STOP_FAULT_REQUEST,0);
        report.fault=a733_fault_previous;queue(&report.fault,sizeof(report.fault));return 1;}
#endif
    /* Operation 6 exists for a session that grants the NPU. */
    if(request.op==6&&os_granted(OS_GRANT_NPU)){if(request.flags||request.offset||request.count||request.argument)stop(USB0_STOP_NPU_REQUEST,0);
        os_npu_report_copy(report.npu);queue(report.npu,sizeof(report.npu));return 1;}
    /* Operations 7 and 8 exist for a session that grants the CPU clock, and the second for one that grants perf. */
    if(request.op==7&&os_granted(OS_GRANT_CPU_CLOCK)){if(request.flags||!request.count)stop(USB0_STOP_THERMAL_REQUEST,0);
        struct ss_host_frame *h=os_host_frame();
        size_t copied=0;uint32_t total=0;
        int r=os_thermal_report_copy(request.argument,request.offset,request.count,(uint8_t *)(h+1),&copied,&total);
        if(r!=1)copied=0;
        *h=(struct ss_host_frame){.magic=SS_FRAME_MAGIC,.version=1,.state=r<0?2:r?1:0,.bytes=copied,.total=total,
            .offset=request.offset,.op=request.op,.epoch=board.session.epoch,.generation=board.session.generation};
        queue(h,sizeof(*h)+copied);return 1;}
    if(request.op==8&&os_perf_enabled()){unsigned command=request.flags;
        if(request.count||command>OS_PERF_SWITCH||(command!=OS_PERF_SWITCH&&(request.offset||request.argument))||
           (request.offset&~OS_PERF_SELECTION_MASK))stop(USB0_STOP_PERF_REQUEST,0);
        os_perf_usb(command,request.offset,request.argument,report.perf);queue(report.perf,sizeof(report.perf));return 1;}
    return 0;
}
static void exchange(void)
{
    BOARD_PROGRESS(BOARD_SERVICE_USB0);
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
    if(waiting){
        struct ss_host_frame *h=os_host_reply();
        if(!h)return;
        if(h->state==1){int live=usb0_export_live();if(live<0)stop(USB0_STOP_REPLY_EXPORT,live);if(!live)return;}
        h->storage=atomic_load_explicit(&board.result,memory_order_acquire);
        app_frame=1;app_success=h->state==1;waiting=0;queue(h,sizeof(*h)+(size_t)h->bytes);return;
    }
    unsigned available=tud_vendor_available();if(!available)return;
    unsigned n=sizeof(request)-used;if(n>available)n=available;
    unsigned got=tud_vendor_read((uint8_t *)&request+used,n);if(!got||got>n)stop(USB0_STOP_RECEIVE,(int)got);used+=got;
    if(used!=sizeof(request))return;used=0;
    app_success=0;if(os_request())return;
    if(!os_host_offer(&request))stop(USB0_STOP_OFFER,0);waiting=1;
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
