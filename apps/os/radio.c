/* Radio owner entry of the integrated OS image (docs/os-image.md). The
 * board composition owns the AIC8800 module in the radio workload: main.c
 * starts the radio owner and the network client before the start list runs.
 * The session grants the owner for the Wi-Fi station (the radio device) or
 * for the Bluetooth controller alone (the bluetooth device), and then the
 * station stays off. main.c refuses radio and crypto engine owners equal to
 * a board owner, but it cannot see the owners the OS session adds. This entry refuses those collisions before any
 * provider is constructed. */
#include "os.h"
#include "sunstone_stack_callbacks.h"
#include "cpu-return.h"
#include "quiesce.h"
#include "radio-quiesce.h"
#include "../board/application.h"
#include "a733_mapping_check.h"
#include "a733_storage_digest.h"
#include "sunstone_crumb.h"
#include "sunstone_wifi_credential.h"
#include <string.h>
static enum os_quiesce_result radio_quiesce_step(struct os_quiesce *);
static void radio_quiesce_expired(struct os_quiesce *);
static struct os_quiesce radio_quiesce={
    .owner=OS_QUIESCE_RADIO,.order=OS_QUIESCE_DEVICES,.step=radio_quiesce_step,.expired=radio_quiesce_expired
};
static unsigned shutdown_started,module_notified;
extern int os_headset_module_release_ready(void) __attribute__((weak));
extern void os_headset_module_down(int proved) __attribute__((weak));
/* The Bluetooth controller service (apps/os/bluetooth.c): 1 closed, 0 open, -1 retained. Absent outside the radio station. */
extern int os_bluetooth_closed(void) __attribute__((weak));
static enum os_quiesce_result radio_quiesce_step(struct os_quiesce *q)
{
    if(os_quiesce_result(q)==OS_QUIESCE_DONE)return OS_QUIESCE_DONE;
    if(board.handles[5])xTaskNotifyGive(board.handles[5]);
    if(board.handles[6])xTaskNotifyGive(board.handles[6]);
    return os_quiesce_result(q);
}
/* The radio has not stopped by the return's bound: its owner task no longer reaches its own deadlines. The record names
 * where the stage stood when the client and the owner last ran (board_radio_trail); code 0x90b. */
extern struct board_radio *os_board_radio(void);
static void radio_quiesce_expired(struct os_quiesce *q)
{(void)os_quiesce_fault(q,SUNSTONE_CRUMB_FAIL_BOARD<<12|0x90bu,board_radio_trail(os_board_radio()),SUNSTONE_CRUMB_HERE());}
/* The CPU0 supervisor's call (os_cpu_return_supervise): the radio's stall watch. */
int os_radio_quiesce_requested(void)
{return os_quiesce_requested(&radio_quiesce);}
int os_radio_quiesce_parked(void)
{return os_radio_quiesce_requested()&&os_quiesce_result(&radio_quiesce)!=OS_QUIESCE_PENDING;}
int os_radio_quiesce_fault(uint32_t value,const void *caller)
{return os_quiesce_fault(&radio_quiesce,SUNSTONE_CRUMB_FAIL_BOARD<<12|0x901u,value,caller);}
static void radio_quiesce_refuse(uint32_t value)
{
    if(!os_radio_quiesce_fault(value,SUNSTONE_CRUMB_HERE()))
        board_fail_at(SUNSTONE_CRUMB_FAIL_BOARD<<12|0x901u,value,SUNSTONE_CRUMB_HERE());
}
static void radio_module_stopped(struct board_radio *r)
{
    if(!module_notified&&os_headset_module_down&&os_granted(OS_GRANT_HEADSET)){
        os_headset_module_down(a733_radio_session_peer_stopped(&r->session));module_notified=1;
    }
}
static enum board_radio_result radio_terminal_result(struct board_radio *r,enum a733_radio_session_result result)
{
    enum board_radio_result terminal=board_radio_stop_result(r,result);
#ifdef SUNSTONE_A733_OS_RADIO_SCAN
    os_radio_scan_step(r,(int)terminal);
#else
    (void)terminal;
#endif
    return terminal;
}
/* The owner bypasses ordinary board/session polling as soon as return is
 * requested. The accepted SDIO transfer drains while Bluetooth closes; only
 * its protocol release authorizes the shared module's physical shutdown. */
/* docs/designs/failure-return-audit.md, "A faulted device service closes before it reports". The failure shutdown
 * that retain() runs on this task is the vendor-order close (docs/designs/radio-vendor-power-sequence.md); a step
 * that fails leaves the platform unclean, and the fault then stays. A shared Bluetooth client never released the
 * module before that shutdown, so a headset session keeps its fault. */
int os_radio_failure_closed(const struct board_radio *r)
{return r->config.scan_only&&!os_granted(OS_GRANT_HEADSET)&&a733_radio_platform_clean(&r->platform);}
int os_radio_quiesce_poll(struct board_radio *r,int result)
{
    (void)result;
    if(!os_radio_quiesce_requested())return 0;
    if(os_quiesce_result(&radio_quiesce)!=OS_QUIESCE_PENDING){
        if(os_quiesce_result(&radio_quiesce)==OS_QUIESCE_FAULT)
            (void)radio_terminal_result(r,A733_SESSION_RETAINED);
        radio_module_stopped(r);return 2;
    }
    if(!shutdown_started){
        uint64_t deadline=os_cpu_return_deadline_us();
        if(!deadline)return 1;
#ifdef SUNSTONE_A733_OS_RADIO_SCAN
        if(r->config.scan_only&&atomic_load_explicit(&r->failed,memory_order_acquire)){
            /* A failed station has no session to stop. Its failure shutdown continues on this task; once it has
             * read back every step the fault is in the record and the return completes, otherwise it stays FAULT. */
            if(r->platform.aborting&&!r->platform.abort_done){(void)board_radio_external_failure(r);return 1;}
            if(!os_radio_failure_closed(r)){
                radio_quiesce_refuse(r->platform.fail_line?r->platform.fail_line<<16|(r->platform.fail_stage&0xffffu):
                    r->session.fail_line<<16|0x100u|(r->session.fail_stage&0xfeffu));
                (void)radio_terminal_result(r,A733_SESSION_RETAINED);radio_module_stopped(r);return 2;
            }
            radio_module_stopped(r);
            if(r->config.associate){
                int ce=os_ce_retire_step(os_cpu_return_deadline_us());
                if(!ce)return 1;
                if(ce<0){radio_quiesce_refuse(0x905u|(uint32_t)-ce<<16);return 2;}
            }
            os_wifi_credential_poll();
            if(os_wifi_credential_wiped()){os_quiesce_complete(&radio_quiesce);return 2;}
            return 1;
        }
#endif
        /* Bluetooth's UART1 closes before the module loses power; a retained port leaves its own fault record. */
        if(os_bluetooth_closed&&!os_bluetooth_closed())return 1;
        if(!a733_radio_session_stop(&r->session,deadline)){
            radio_quiesce_refuse(0x904u);(void)radio_terminal_result(r,A733_SESSION_RETAINED);radio_module_stopped(r);return 2;
        }
        shutdown_started=1;
    }
    if(os_granted(OS_GRANT_HEADSET)){
        int release=os_headset_module_release_ready?os_headset_module_release_ready():-1;
        if(release<0){
            (void)a733_radio_session_retain(&r->session);
            radio_quiesce_refuse(0x906u);(void)radio_terminal_result(r,A733_SESSION_RETAINED);radio_module_stopped(r);return 2;
        }
        if(release&&!a733_radio_session_stop_release(&r->session)){
            radio_quiesce_refuse(0x907u);(void)radio_terminal_result(r,A733_SESSION_RETAINED);radio_module_stopped(r);return 2;
        }
    }
    enum a733_radio_session_result stopped=a733_radio_session_poll(&r->session);
    if(stopped==A733_SESSION_RETAINED||stopped==A733_SESSION_INVALID){
        radio_quiesce_refuse(r->platform.fail_line?r->platform.fail_line<<16|(r->platform.fail_stage&0xffffu):
            r->session.fail_line<<16|0x100u|(r->session.fail_stage&0xfeffu));
        (void)radio_terminal_result(r,stopped);radio_module_stopped(r);return 2;
    }
    if(stopped==A733_SESSION_DOWN){
        if(radio_terminal_result(r,stopped)!=BOARD_RADIO_DOWN){
            radio_quiesce_refuse(0x908u);radio_module_stopped(r);return 2;
        }
        radio_module_stopped(r);
        /* The full station also owns its own CE entropy source and DMA, and
         * WLAN shutdown supplies no drain or memory-release proof for it. */
        if(!r->config.scan_only){radio_quiesce_refuse(0x905u);return 2;}
#ifdef SUNSTONE_A733_OS_RADIO_SCAN
        /* The association stage's CE: drained, taken down, its token and page
         * released (apps/os/ce_probe.c), before the return may complete. */
        if(r->config.associate){
            int ce=os_ce_retire_step(os_cpu_return_deadline_us());
            if(!ce)return 1;
            if(ce<0){radio_quiesce_refuse(0x905u|(uint32_t)-ce<<16);return 2;}
        }
#else
        if(r->config.associate){radio_quiesce_refuse(0x905u);return 2;}
#endif
        os_wifi_credential_poll();
        if(os_wifi_credential_wiped()){os_quiesce_complete(&radio_quiesce);return 2;}
    }
    return 1;
}
#ifdef SUNSTONE_A733_RADIO_IRQ
uint64_t board_runtime_deadline_us(void);
static unsigned radio_wait_registered[2];
void os_radio_irq(void){board_radio_irq(os_board_radio());}
static int radio_blocked_until(unsigned service,unsigned index,uint64_t until)
{
    if(xTaskGetCurrentTaskHandle()!=board.handles[index]||!board.handles[index])return 0;
    if(!radio_wait_registered[index-5]){
        if(!board_service_deadline_register(service))return 0;
        radio_wait_registered[index-5]=1;
    }
    /* The certificate is the supervisor's operation cutoff (apps/os/services.c services_state): past it, a service that
     * has not reported is stale at once. A wait that ends at until leaves the owner to wake and report after it, so the
     * cutoff is until plus the service's reporting window (os_services), inside the runtime. A cutoff equal to until
     * made every expiring wait stale until the owner's next report: resident runs 1797185989290152909-59eef3f7 and
     * 1797186464093981957-8017fdc1 (main) stopped there during the module's bring-up. */
    const uint64_t window=os_services[service].window_us,end=board_runtime_deadline_us();
    return board_service_blocked_until(service,until<end&&window<end-until?until+window:end);
}
int os_radio_owner_blocked_until(uint64_t until)
{return radio_blocked_until(OS_SERVICE_RADIO,5,until);}
int os_radio_client_blocked_until(uint64_t until)
{return radio_blocked_until(OS_SERVICE_NETWORK,6,until);}
#endif
static struct board_radio_profile profile;
static unsigned admitted;
/* The CPU0 supervisor samples the upload (board_radio_watch); outside the owner and quiesce code the checks extract. */
void os_radio_watch(void){board_radio_watch(os_board_radio(),a733_smp_counter()/24u);}
/* Capture the radio platform, session and recovery state in the RTC first-failure
 * record before a733_clock_retain() marks the shared clock registry failed. */
void a733_radio_platform_retained_note(const struct a733_radio_platform *p,unsigned line,const void *here)
{
    const struct board_radio *r=os_board_radio();
    if(!r||p!=&r->platform)return;
    const unsigned fail_line=(p->fail_line?p->fail_line:line)&0xfffu;
    const uint32_t aux=(p->stage&0x3fu)|((uint32_t)(r->recover&0xfu)<<6)|
        ((uint32_t)(r->stage&0x7u)<<10)|(p->stop_requested?1u<<13:0u)|
        (p->deadline&&p->last_now>=p->deadline?1u<<14:0u);
    const uint32_t low=r->session.fail_line?
        ((r->session.fail_line&0xfffu)|((uint32_t)(r->session.fail_stage&0xfu)<<12)):
        (((uint32_t)p->host.state&0xfu)|
         (((uint32_t)p->host.prepare_fail&0xfu)<<4)|
         (((uint32_t)p->host.result.error&0xfu)<<8)|
         (0xfu<<12));
    const uint32_t value=low|
        (((uint32_t)r->session.transport.error&0xfu)<<16)|
        (((uint32_t)r->session.wifi.error&0x7u)<<20)|
        (((uint32_t)r->session.wifi.link&0x7u)<<23)|
        ((uint32_t)(p->abort_flags&0x1fu)<<26)|
        (atomic_load_explicit(&providers.shared.clocks.failed,memory_order_acquire)?1u<<31:0u);
    board_fail_note(SUNSTONE_CRUMB_FAIL_RADIO<<12|fail_line|aux<<16,value,here);
}
/* The board's own radio tasks are privileged by main.c; the network runs in the radio owner, so the service adds none. */
int os_radio_task_privileged(void (*entry)(void *),void *context){(void)entry;(void)context;return 0;}
int os_radio_pins(struct a733_pin_handoff *pins)
{
    const struct os_session *s=os_session_admitted();
    if(!pins||!s)return 0;
    if(!(s->granted&OS_GRANT_RADIO))return 1; /* no radio session: the pins and the profile stay unread */
    if(s->board.workload!=OS_RADIO_WORKLOAD||s->board.radio_profile_address!=UINT64_C(0x43000000)||
       s->board.radio_profile_bytes!=sizeof(profile))return 0;
    static const struct a733_mapping_rule wb={A733_MAPPING_READ,1,{{A733_MAIR_NORMAL_WB,A733_SH_INNER}},0,1};
    if(!a733_mapping_check_pages(aarch64_device_translate,0x43000000,0x43000000,sizeof(profile),&wb))return 0;
    /* The profile copy main.c authenticates later has the same owners. */
    const volatile uint8_t *source=(const void *)UINT64_C(0x43000000);
    for(size_t i=0;i<sizeof(profile);++i)((uint8_t *)&profile)[i]=source[i];
    uint8_t hash[32];storage_digest_bytes(&profile,sizeof(profile),hash);
    if(memcmp(hash,s->board.radio_profile_digest,32))return 0;
    /* Without the radio device the owner serves the module's other client, Bluetooth, and the station stays off: the
     * profile runs through the firmware's start confirmation and holds the module there (BOARD_RADIO_STAGE_FIRMWARE),
     * with no Wi-Fi start, scan or association. */
    if(!(os_session_devices()&SS_DEVICE_RADIO)&&board_radio_profile_stage_limit(&profile)!=BOARD_RADIO_STAGE_FIRMWARE)
        return 0;
    uint64_t owners[]={s->thermal_owner,(s->granted&OS_GRANT_AUDIO)?s->audio.dma.owner:0};
    for(unsigned i=0;i<sizeof(owners)/sizeof(owners[0]);++i)
        if(owners[i]&&(owners[i]==profile.platform.owner||owners[i]==profile.ce.owner))return 0;
    admitted=1;return 1;
}
const struct board_radio_profile *os_radio_profile(void){return admitted?&profile:NULL;}
/* main.c created both radio tasks and started the radio before this list. */
int os_radio_start(void)
{
    const struct os_session *s=os_session_admitted();
    if(s&&!(s->granted&OS_GRANT_RADIO))return 1;
    if(!s||s->board.workload!=OS_RADIO_WORKLOAD||!board.handles[5]||!board.handles[6])return 0;
    SS_STACK_TARGET(os_quiesce.step, radio_quiesce_step);
    SS_STACK_TARGET(os_quiesce.expired, radio_quiesce_expired);
    return !os_returning()||os_quiesce_register(&radio_quiesce);
}
