#include "application.h"
#ifdef SUNSTONE_BOARD_USB2_IRQ
#include "host_irq.h"
#endif
#include "session.h"
#include "sunstone_crumb.h"
#include "stop_note.h"
#include "fail_record.h"
#include "sunstone_wifi_credential.h"
#include "sunstone_task_stack.h"
#include "../os/cpu-return-el0.h"
#ifdef SUNSTONE_A733_OS
#include "../os/cpu-return.h"
extern int os_task_at_el1(void);
#endif
#include "cached.h"
#include "a733_memory_uncached.h"
#include "platform.h"
#include "a733_storage_digest.h"
#include "a733_i2c_bus.h"
#include "a733_uart_bus.h"
#include "aarch64_device_memory.h"
#include "a733_mmio.h"
#include <string.h>
#if defined(SUNSTONE_BOARD_SUPERVISED) && defined(SUNSTONE_BOARD_USB3)
/* Immutable capability, retained like existing application geometry records. */
__attribute__((used,retain)) const uint64_t board_usb3_hid_capability[4]={UINT64_C(0x4153373353484431),1,8,64};
__attribute__((used,retain)) const uint64_t board_usb3_topology_capability[4]={UINT64_C(0x4153373353545031),1,UINT64_C(0x1540),7};
#endif
struct board_application board;
struct board_provider providers;
static struct board_radio radio;
static struct board_radio_profile admitted_profile;
#ifdef SUNSTONE_BOARD_SUPERVISED
static struct board_radio_profile runtime_profile;
static uint8_t runtime_profile_digest[32];
#endif
#ifndef SUNSTONE_BOARD_SUPERVISED
static uint64_t seen_progress;
#endif

/* One holder for each supplier that can keep a token in this composition. */
enum board_rail_holder {
    BOARD_RAIL_DOMAIN_VERIFY,
    BOARD_RAIL_USB0,
    BOARD_RAIL_TYPEC,
    BOARD_RAIL_USB2,
    BOARD_RAIL_RADIO,
#ifdef SUNSTONE_A733_OS
    BOARD_RAIL_SD0,
    BOARD_RAIL_NPU,
    BOARD_RAIL_CPU_CLOCK,
    BOARD_RAIL_PERF_SNAPSHOT,
    BOARD_RAIL_G2D,
    BOARD_RAIL_VIDEO_DECODE,
    BOARD_RAIL_VIDEO_ENCODE,
#ifdef SUNSTONE_A733_OS_GPU
    BOARD_RAIL_GPU_PMIC,
    BOARD_RAIL_GPU_VOLTAGE,
#endif
#elif defined(SUNSTONE_BOARD_APPLICATION)
    /* The standalone kit can combine GPU and NPU with an application. */
    BOARD_RAIL_APP_DEVICE,
    BOARD_RAIL_APP_GPU_PMIC,
    BOARD_RAIL_APP_GPU_VOLTAGE,
    BOARD_RAIL_APP_NPU,
#endif
    BOARD_RAIL_HOLDER_COUNT
};
static struct a733_rail_holder board_rail_holders[BOARD_RAIL_HOLDER_COUNT];

enum board_clock_holder {
    BOARD_CLOCK_PMIC,
    BOARD_CLOCK_USB0,
    BOARD_CLOCK_TYPEC,
    BOARD_CLOCK_USB2,
    BOARD_CLOCK_RADIO,
    BOARD_CLOCK_RADIO_CE,
#ifdef SUNSTONE_A733_OS
    BOARD_CLOCK_SD0,
    BOARD_CLOCK_THERMAL,
    BOARD_CLOCK_NPU,
    BOARD_CLOCK_CPU,
    BOARD_CLOCK_DMA0,
    BOARD_CLOCK_AUDIO_REFERENCE,
    BOARD_CLOCK_AUDIO_PARENT,
    BOARD_CLOCK_AUDIO_CONTROLLER,
    BOARD_CLOCK_PWM,
    BOARD_CLOCK_RTC,
    BOARD_CLOCK_IOMMU,
    BOARD_CLOCK_G2D,
    BOARD_CLOCK_VIDEO_DECODE,
    BOARD_CLOCK_VIDEO_ENCODE,
#ifdef SUNSTONE_A733_OS_GPU
    BOARD_CLOCK_GPU_PARENT,
#endif
#ifdef SUNSTONE_A733_OS_RADIO_SCAN
    BOARD_CLOCK_BLUETOOTH,
#endif
#elif defined(SUNSTONE_BOARD_APPLICATION)
    BOARD_CLOCK_APP_DEVICE,
    BOARD_CLOCK_APP_IOMMU,
    BOARD_CLOCK_APP_SENSOR_BUS,
    BOARD_CLOCK_APP_THERMAL,
    BOARD_CLOCK_APP_GPU_PARENT,
    BOARD_CLOCK_APP_NPU,
#endif
    BOARD_CLOCK_HOLDER_COUNT
};
static struct a733_clock_holder board_clock_holders[BOARD_CLOCK_HOLDER_COUNT
#ifdef SUNSTONE_A733_OS
    + A733_I2C_BUS_COUNT + A733_UART_PORT_COUNT
#endif
    ];
static uint64_t service_deadline(void)
{return atomic_load_explicit(&board.live_until,memory_order_acquire)-10000;}
int board_live(void *unused)
{(void)unused;return !atomic_load_explicit(&board.fatal,memory_order_acquire)&&
    a733_smp_counter()/24<atomic_load_explicit(&board.live_until,memory_order_acquire)&&
    a733_smp_counter()/24<board.session.deadline_us;}
uint64_t board_runtime_deadline_us(void){return board.session.deadline_us;}
static void fail_close(void)
{atomic_fetch_or_explicit(&board.watchdog_state,4,memory_order_release);
 atomic_store_explicit(&board.fatal,1,memory_order_release);}
#ifdef SUNSTONE_CRUMBS
static atomic_uint fail_recorded,fail_first_site,fail_second_recorded;
#endif
uint32_t board_live_refusal(void)
{
    const uint64_t now=a733_smp_counter()/24;
    return (atomic_load_explicit(&board.fatal,memory_order_acquire)?1u<<28:0)|
        (now>=atomic_load_explicit(&board.live_until,memory_order_acquire)?1u<<29:0)|
        (now>=board.session.deadline_us?1u<<30:0)|(uint32_t)((now/1000)&0x0fffffff);
}
/* EL0 or EL1. The first caller records its site in the breadcrumb words. */
__attribute__((noinline)) void board_fail_note(uint32_t site,uint32_t value,const void *caller)
{
#ifdef SUNSTONE_CRUMBS
    if(board_fail_record_wanted(&fail_recorded,&fail_first_site,&fail_second_recorded,site))sunstone_crumb_fail(site,value,caller);
#else
    (void)site;(void)value;(void)caller;
#endif
}
#ifdef SUNSTONE_A733_OS
/* Set by an application failure (ss_fail), which runs at EL0, where the wipe's cache maintenance traps: the radio
 * owner then wipes at EL1 (os_wifi_credential_poll). */
_Atomic unsigned board_fail_from_el0;
#endif
static void fail_session(void)
{
#ifdef SUNSTONE_A733_OS
    /* A fault ends the session: the Wi-Fi credential leaves RAM first (EL1 callers only). Only a radio session receives
     * a credential (tools/board_images.py), and the session decode ties the radio grant to a radio workload. */
    if(a733_board_radio_workload(board.session.workload)&&os_task_at_el1()&&
       !atomic_load_explicit(&board_fail_from_el0,memory_order_acquire))
        os_wifi_credential_wipe();
#endif
    fail_close();
}
__attribute__((noinline)) void board_fail(void *context)
{
    board_fail_note(SUNSTONE_CRUMB_FAIL_SITE(BOARD)|SUNSTONE_CRUMB_FAIL_RETURN,(uint32_t)(uintptr_t)context,
        __builtin_return_address(0));
    fail_session();
}
/* A located failure closes the session without adding another failure note. */
__attribute__((noinline)) void board_fail_at(uint32_t site,uint32_t value,const void *caller)
{board_fail_note(site,value,caller);fail_session();}
/* This hook is used by the existing cached EL1/EL3 fatal paths. It only closes
 * atomic admission; those paths record their own fault, and EL3 cannot use
 * the breadcrumb SVC. The independent watchdog owns recovery from stopped CPUs. */
/* (a733_storage_maintenance_note, apps/board/stop_note.h) The hook that every EL3 stop and every privileged exit calls (platform/a733-storage-maintenance, continue.S and platform.c), from EL1 or from EL3 on any core, with the exit's status.
 * It closes admission for the whole board, so a stop with a non-zero status records the first failure itself when nothing has: a fatal stop with no record is a defect. A status of
 * zero is a clean exit and leaves no note. From EL1 the note goes through the SVC like board_fail's; EL3 cannot use the SVC and writes the words directly
 * (sunstone_crumb_el3_fail). The value is 0xfc00 | level. */
void a733_storage_maintenance_stop(unsigned status)
{
    uint64_t el;
    __asm__ volatile("mrs %0, CurrentEL":"=r"(el));
    a733_storage_maintenance_note(status,(unsigned)((el>>2)&3),__builtin_return_address(0));
    fail_close();a733_typec_revoke(&board.typec.provider);
}
static _Noreturn void park(void){for(;;)vTaskSuspend(NULL);}
void vApplicationStackOverflowHook(TaskHandle_t task,char *name)
{
    /* The EL0 fault vector abandons its task on a reserved stack, outside the task's own. */
    if(os_cpu_return_el0_stack_current())return;
    (void)task;platform_panic(name,2);
}
/* The power service task: every PMIC transaction and domain transition. It
 * blocks until a submit or row request notifies it, or for the ticks the step
 * returns; faults park it with ownership held. */
static void pmic(void *unused)
{
    (void)unused;for(;;){
        if(!board_live(NULL))park();
        const uint32_t ticks=a733_power_service_step(&providers.domains);
        const int ready=a733_power_service_ready(&providers.domains);
        if(ready>0)atomic_store_explicit(&providers.shared.pmic_ready,1,memory_order_release);
        else if(ready<0){
            const struct a733_pmic *p=providers.domains.pmic;
            const uint32_t site=SUNSTONE_CRUMB_FAIL_SITE(PMIC),value=p&&p->rails?a733_power_authority_load(&p->rails->authority):~0u;
#ifdef SUNSTONE_A733_OS
            if(!os_cpu_return_pmic_fault(site,value,SUNSTONE_CRUMB_HERE()))
#endif
                board_fail_at(site,value,SUNSTONE_CRUMB_HERE());
            park();
        }
        BOARD_PROGRESS(BOARD_SERVICE_PMIC);
        (void)ulTaskNotifyTake(pdTRUE,(TickType_t)ticks);
    }
}
static void typec(void *unused)
{
    (void)unused;int started=0;
    for(;;){
        if(!board_live(NULL)||a733_smp_counter()/24>=service_deadline())
            a733_typec_revoke(&board.typec.provider);
        if(!started&&board_live(NULL)&&atomic_load_explicit(&providers.shared.pmic_ready,memory_order_acquire)){
            if(a733_typec_begin(&board.typec.provider,board.session.deadline_us)<0)a733_typec_revoke(&board.typec.provider);
            started=1;
        }
        if(started)(void)a733_typec_poll(&board.typec.provider);
        BOARD_PROGRESS(BOARD_SERVICE_TYPEC);
        /* Advance an owned I2C transfer without sleeping after each state;
         * otherwise sleep one tick. The OS image waits on the provider's
         * wait_until and the PL9 interrupt instead (apps/os/typec-wait.h). */
        if(board.typec.bus.state>=A733_TWI_BEGIN&&
           board.typec.bus.state<=A733_TWI_COMPLETE)taskYIELD();
        else vTaskDelay(1);
    }
}
static void power(void *unused)
{
    (void)unused;for(;;){
        if(!board_live(NULL)||a733_smp_counter()/24>=service_deadline())
            a733_typec_revoke(&board.typec.provider);
        (void)a733_typec_native_power_poll(&board.typec);
        BOARD_PROGRESS(BOARD_SERVICE_POWER);
        /* Retained or failed USB work never suspends this task. */
        vTaskDelay(1);
    }
}
static void radio_owner(void *unused)
{
    (void)unused;for(;;){
#ifdef SUNSTONE_A733_OS
        os_wifi_credential_poll(); /* EL1: the credential leaves RAM once the application has finished */
#endif
        if(!board_live(NULL)){
            (void)board_radio_external_failure(&radio);
            atomic_store_explicit(&board.radio_result,3,memory_order_release);
        }else if(atomic_load_explicit(&providers.shared.pmic_ready,memory_order_acquire)){
            enum board_radio_result r=board_radio_poll(&radio);
#ifdef SUNSTONE_A733_OS_RADIO_SCAN
            os_radio_scan_step(&radio,(int)r);
#endif
            if(r==BOARD_RADIO_RETAINED||r==BOARD_RADIO_INVALID){
                atomic_store_explicit(&board.radio_result,3,memory_order_release);
                /* A failure that left nothing powered (a guard refusal, or a completed failure shutdown) is not a
                 * board failure: the session ends normally with the record. */
                if(!a733_radio_platform_clean(&radio.platform)){
                    atomic_fetch_or_explicit(&board.watchdog_state,4,memory_order_release);
                    a733_typec_revoke(&board.typec.provider);
                }
            }
        }
        vTaskDelay(1);
    }
}
static void radio_client(void *unused)
{
    (void)unused;for(;;){
        if(board_live(NULL)){
            int r=board_radio_client_poll(&radio);
            if(r<0){
                atomic_store_explicit(&board.radio_result,3,memory_order_release);
                atomic_fetch_or_explicit(&board.watchdog_state,4,memory_order_release);
                a733_typec_revoke(&board.typec.provider);
            }else if(r==1){
                unsigned verified=0;
                if(board_radio_client_result(&radio,&verified)!=1){vTaskDelay(1);continue;}
                atomic_store_explicit(&board.radio_bytes,verified,memory_order_relaxed);
                unsigned expected=1;
                (void)atomic_compare_exchange_strong_explicit(&board.radio_result,&expected,2,
                    memory_order_release,memory_order_relaxed);
            }
        }
        vTaskDelay(1);
    }
}
#ifndef SUNSTONE_BOARD_SUPERVISED
static void supervise(void *unused)
{
    (void)unused;for(;;){
        if(board_live(NULL)&&atomic_load_explicit(&board.watchdog_state,memory_order_acquire)==1){
            uint64_t progress,operation;
            int r=board_radio_watchdog(&radio,&progress,&operation);
            if(r<0){
                atomic_store_explicit(&board.radio_result,3,memory_order_release);
                atomic_fetch_or_explicit(&board.watchdog_state,4,memory_order_release);
                a733_typec_revoke(&board.typec.provider);
            }else if(r==1&&progress>seen_progress){
                uint64_t now=a733_smp_counter()/24;
                uint64_t until=atomic_load_explicit(&board.live_until,memory_order_acquire);
                if(operation<until)until=operation;
                uint64_t before,after;
                if(now>=until||!a733_watchdog_hw_reload(&board.window,&providers.shared.counter,
                   &providers.shared.locks,board.handles[7],&board.watchdog_state,until,&before,&after)){
                    atomic_fetch_or_explicit(&board.watchdog_state,4,memory_order_release);
                    a733_typec_revoke(&board.typec.provider);
                }else{
                    uint64_t next=before+board.session.minimum_reload_us-board.session.guard_us-1000;
                    if(next>board.session.deadline_us)next=board.session.deadline_us;
                    atomic_store_explicit(&board.live_until,next,memory_order_release);
                    seen_progress=progress;
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
#elif defined(SUNSTONE_A733_OS)
static void supervise(void *unused)
{
    (void)unused;const int resident=BOARD_RESIDENT();
    for(;;){
        if(resident){
            /* The armed watchdog bounds every hang. A failure, an expired
             * service window, a service still silent at the loader's first
             * expiry or a refused renewal closes admission and stops renewal;
             * the watchdog then resets the board into a cold boot.
             * session_start_ticks is the contract's armed_at, so the first
             * expiry is four seconds later. */
            if(!board_live(NULL)||board_resident_renew(board.handles[7],
               board.session.session_start_ticks+4*A733_SMP_COUNTER_HZ)!=1){
                board_fail(NULL);
                if(a733_board_host_workload(board.session.workload))a733_typec_revoke(&board.typec.provider);
                /* Status 5: renewal stopped. The reason reaches this core's
                 * retained slot, and on core 0 the resident result. */
                a733_smp_exit_privileged(5,board_resident_stop_detail());
            }
        }else if(!board_live(NULL)){
            /* Software observation only. A stopped CPU/interconnect can
             * prevent this task; confirmed whole-board power removal owns
             * recovery. */
            board_fail_at(SUNSTONE_CRUMB_FAIL_SITE(BOARD),board_live_refusal(),SUNSTONE_CRUMB_HERE());
            if(a733_board_host_workload(board.session.workload))a733_typec_revoke(&board.typec.provider);
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
#else
static void supervise(void *unused)
{
    (void)unused;for(;;){
        /* Software observation only. A stopped CPU/interconnect can prevent
         * this task; confirmed whole-board power removal owns recovery. */
        if(!board_live(NULL)){
            board_fail_at(SUNSTONE_CRUMB_FAIL_SITE(BOARD),board_live_refusal(),SUNSTONE_CRUMB_HERE());
            if(a733_board_host_workload(board.session.workload))a733_typec_revoke(&board.typec.provider);
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
#endif
static const struct board_radio_profile *radio_profile(void)
{
    const struct a733_board_session *s=&board.session;
    if(s->radio_profile_address!=0x43000000||s->radio_profile_bytes!=sizeof(struct board_radio_profile))return NULL;
    for(uintptr_t page=0x43000000;page<0x43100000;page+=4096){
        struct aarch64_translation t;
        if(!aarch64_device_translate(page,0,&t)||t.physical!=page||t.attributes!=0xff||t.shareability!=3)return NULL;
    }
    const volatile uint8_t *source=(const void *)(uintptr_t)s->radio_profile_address;
    for(size_t i=0;i<sizeof(admitted_profile);++i)((uint8_t *)&admitted_profile)[i]=source[i];
    const struct board_radio_profile *p=&admitted_profile;
    uint8_t hash[32];storage_digest_bytes(p,sizeof(*p),hash);
    if(memcmp(hash,s->radio_profile_digest,32))return NULL;
#ifdef SUNSTONE_BOARD_SUPERVISED
    if(!board_radio_profile_runtime(&runtime_profile,p,s,runtime_profile_digest))return NULL;
    p=&runtime_profile;
#endif
    /* A scan-only profile builds no crypto engine, so its CE facts are not checked. */
    unsigned scan=board_radio_profile_scan_only(p);
    if(p->platform.handoff!=s->generation||
       p->platform.topology.identity!=s->topology||p->platform.lifetime_deadline_us>s->deadline_us-10000||
       (!scan&&(p->ce.handoff!=s->generation||
       memcmp(p->ce.fabric,s->fabric,sizeof(s->fabric))||memcmp(p->ce.fabric_hz,s->fabric_hz,sizeof(s->fabric_hz))))||
       memcmp(p->platform.fabric,s->fabric,sizeof(s->fabric))||
       memcmp(p->platform.fabric_hz,s->fabric_hz,sizeof(s->fabric_hz)))return NULL;
    uint64_t owners[]={s->pmic_owner,s->usb0_owner,s->typec_owner,s->usb2_owner,p->platform.owner,p->ce.owner};
    for(unsigned i=0;i<(scan?5u:6u);++i){
        if(!owners[i]){if(i==2||i==3){if(!a733_board_host_workload(s->workload))continue;}return NULL;}
        for(unsigned j=0;j<i;++j)if(owners[i]==owners[j])return NULL;
    }
    const struct board_radio_chip_id *id=board_radio_chip_id();
    if(!id||id->secure_read_record!=s->sid_authority)return NULL;
    return p;
}
int a733_storage_native_task_privileged(void (*entry)(void *),void *context)
{
#ifdef SUNSTONE_BOARD_APPLICATION
    if(board_application_task_privileged(entry,context)==1)return 1;
#endif
return !context&&(entry==pmic||entry==typec||entry==power||entry==board_host_task||entry==board_usb0_task||entry==radio_owner||entry==radio_client||entry==supervise);}
static int host_admit(void *context,const struct a733_usb2_platform_config *c)
{
    struct board_application *b=context;
    return b==&board&&board_live(NULL)&&!memcmp(c,&b->host_config,sizeof(*c))&&
        a733_board_session_valid(
#ifdef SUNSTONE_BOARD_SUPERVISED
            &b->admitted_session,
#else
            &b->session,
#endif
            a733_smp_counter())?1:-1;
}
#ifdef SUNSTONE_A733_OS
/* A card-booted resident image inherits the fabric clocks boot0 programmed;
 * no runner observed them, so the session's FEL-run words are not evidence
 * for this boot. Adopt the live AHB, NSI and MBUS words when they decode to
 * a rate the USB platform accepts (the same decoding as apps/os/large_sd.c),
 * and keep the session's otherwise, so USB0's stable() check records the
 * live value it refuses. */
static void live_fabric(uint32_t fabric[3],uint32_t hz[3])
{
    static const uintptr_t address[3]={0x02002500,0x02002580,0x02002588};
    static const uint32_t mask[3]={0x0300001f,0x8700001f,0x8700001f};
    static const unsigned parent_mhz[3][8]={{24,0,0,600,0,0,0,0},{24,0,800,600,480,0,0,0},{24,600,0,480,400,0,0,0}};
    uint32_t word[3],rate[3];
    for(unsigned i=0;i<3;++i){
        uint32_t v=a733_mmio_read32_dsb_sy_both(address[i])&mask[i];
        unsigned mhz=parent_mhz[i][(v>>24)&7],div=(v&31)+1;
        if(!mhz||(mhz*1000000u)%div||(i&&!(v>>31)))return;
        word[i]=v;rate[i]=mhz*1000000u/div;
    }
    for(unsigned i=0;i<3;++i){fabric[i]=word[i];hz[i]=rate[i];}
}
#endif
void a733_smp_diagnostic_start(void)
{
    if(!a733_smp_device_preparation_admitted())platform_panic("board bootstrap",1);
    const struct a733_board_session *source=board_session_snapshot();
    if(!source)platform_panic("board sealed session",2);
    board.session=*source;
    if(!a733_board_session_valid(&board.session,a733_smp_counter())||
       board.session.epoch!=a733_cached_runtime[0].epoch||
#ifndef SUNSTONE_BOARD_SUPERVISED
       board.session.deadline_us*24!=a733_cached_runtime[0].diagnostic_deadline
#else
       a733_cached_runtime[0].startup_deadline<A733_BOARD_STARTUP_SECONDS*A733_SMP_COUNTER_HZ
#endif
       )platform_panic("board session",2);
#ifdef SUNSTONE_BOARD_SUPERVISED
    board.admitted_session=board.session;
    board.session.session_start_ticks=a733_cached_runtime[0].startup_deadline-A733_BOARD_STARTUP_SECONDS*A733_SMP_COUNTER_HZ;
    /* Resident: UINT64_MAX/24 us, beyond any counter value, so board_live and
     * the service deadlines derived from it never expire; drivers only
     * subtract from or compare with it. */
    board.session.deadline_us=a733_cached_runtime[0].diagnostic_deadline/24;
#endif
    struct a733_board_session *s=&board.session;
    atomic_init(&board.radio_result,a733_board_radio_workload(s->workload)?1:0);
#ifndef SUNSTONE_BOARD_SUPERVISED
    board.window=(struct a733_watchdog_window){s->deadline_us,s->guard_us,s->rtc_control,s->rtc_divider,s->rtc_source};
    atomic_init(&board.watchdog_state,1);
    uint64_t initial=s->reload_before_ticks/24+s->minimum_reload_us-s->guard_us-1000;
    if(initial>s->deadline_us)initial=s->deadline_us;
    atomic_init(&board.live_until,initial);
    if(!a733_watchdog_hw_admit(&board.window))platform_panic("board watchdog",3);
    /* USB-only admission uses one fixed arm window. Radio renewals require
     * completed nonempty transfers under fixed operation/session deadlines. */
#else
    atomic_init(&board.watchdog_state,1);
    atomic_init(&board.live_until,s->deadline_us);
    atomic_init(&board.result,a733_board_host_workload(s->workload)?0:3);
#endif
    struct a733_native_usb_config b={.identity=s->generation};
    b.pmic.owner=s->pmic_owner;b.pmic.identity=s->generation;b.pmic.startup_deadline=s->deadline_us;
    for(unsigned i=0;i<2;++i)b.pmic.pins[i]=(struct a733_pin_config){s->pmic_pins[i][0],s->pmic_pins[i][1],s->pmic_pins[i][2]};
    b.pins.authorized[A733_PIN_L]=UINT32_C(3);
    if(a733_board_host_workload(s->workload)){
        b.pins.authorized[A733_PIN_L]|=(UINT32_C(1)<<8)|(UINT32_C(1)<<9)|(UINT32_C(1)<<12)|(UINT32_C(1)<<13);
        /* PL9, the FUSB302 INT_N, is an EINT (platform/a733/typec_native.c); no other bank-L pin takes one. */
        b.pins.irq_banks=UINT32_C(1)<<A733_PIN_L;
    }
    b.pins.latch[0]=(struct a733_pin_latch_handoff){s->latch_identity,s->latch_owner,s->latch_known_mask,s->latch_value};
    if(a733_board_radio_workload(s->workload)){
        b.pins.authorized[A733_PIN_G]=0x3f;b.pins.authorized[A733_PIN_M]=3;
        b.pins.latch[1]=(struct a733_pin_latch_handoff){s->latch_m_identity,s->latch_m_owner,s->latch_m_known_mask,s->latch_m_value};
    }
    b.usb.owner=s->usb0_owner;b.usb.handoff=s->generation;b.usb.deadline_us=s->deadline_us;b.usb.cold_reference=s->usb0_cold_reference;
    for(unsigned i=0;i<4;++i)b.usb_supply_uv[i]=s->usb_supply_uv[i];
    for(unsigned i=0;i<3;++i){b.usb.fabric[i]=s->fabric[i];b.usb.rate_hz[i]=s->fabric_hz[i];}
#ifdef SUNSTONE_A733_OS
    /* The sealed copy: EL1 has no mapping of the monitor's lifetime word (apps/os/lifetime.c). */
    if(BOARD_RESIDENT())live_fabric(b.usb.fabric,b.usb.rate_hz);
#endif
#ifdef SUNSTONE_BOARD_APPLICATION
    if(board_application_pins(&b.pins)!=1)platform_panic("board application pins",10);
#endif
    static struct a733_gpu_resource_client pck_clients[1 /* USB2 */
#ifdef SUNSTONE_BOARD_APPLICATION
        +1 /* The linked device's sealed declaration. */
#endif
    ];
    size_t pck_count=0;
    if(a733_board_host_workload(s->workload))
        pck_clients[pck_count++].id=s->pck_client;
#ifdef SUNSTONE_BOARD_APPLICATION
    extern int board_application_pck_client(unsigned *) __attribute__((weak));
    if(board_application_pck_client){
        if(!board_application_pck_client(&pck_clients[pck_count].id))platform_panic("board shared providers",4);
        ++pck_count;
    }
#endif
    if(!a733_native_usb_init_clients(&providers.shared,&b,board_live,board_fail,NULL,A733_RAIL_HOLDERS(board_rail_holders),
        A733_CLOCK_HOLDERS(board_clock_holders),pck_clients,pck_count))platform_panic("board shared providers",4);
    static const struct os_task_stack_bound functions[] OS_TASK_STACK_SECTION = {
        OS_TASK_STACK_BOUND(pmic, 2048), OS_TASK_STACK_BOUND(board_usb0_task, 2048),
        OS_TASK_STACK_BOUND(typec, 2048), OS_TASK_STACK_BOUND(power, 2048),
        OS_TASK_STACK_BOUND(board_host_task, 2048), OS_TASK_STACK_BOUND(radio_owner, 2048),
        OS_TASK_STACK_BOUND(radio_client, 2048), OS_TASK_STACK_BOUND(supervise, 2048),
    };
    const char *names[]={"board-pmic","board-usb0","board-typec","board-power","board-usb2","board-radio","board-net","board-watchdog"};
    for(unsigned i=0;i<8;++i){
        if(i==1&&!board_usb0_enabled())continue;
        if(i>=2&&i<=4&&!a733_board_host_workload(s->workload))continue;
        if(i>=5&&!a733_board_radio_workload(s->workload)
#ifdef SUNSTONE_BOARD_SUPERVISED
           &&i!=7
#endif
           )continue;
        /* The power service runs below USB0, on A55 core 0. */
#ifdef SUNSTONE_A733_OS
        const uint32_t stack_words = os_task_stack_bound_words(&functions[i]);
        board.stacks[i]=os_guarded_task_stack(stack_words);
        if(!board.stacks[i])platform_panic("board stacks",5);
#else
        const uint32_t stack_words = functions[i].declared_words;
#endif
        board.handles[i]=xTaskCreateStatic(functions[i].entry,names[i],stack_words,NULL,!i?3:i==2||i==3?5:4,board.stacks[i],&board.tasks[i]);
        if(!board.handles[i])platform_panic("board tasks",5);
#if configNUMBER_OF_CORES > 1
        if(!i)vTaskCoreAffinitySet(board.handles[i],1);
#endif
#ifdef SUNSTONE_BOARD_USB2_IRQ
        if(i==4)vTaskCoreAffinitySet(board.handles[i],1);
#endif
    }
    if(!a733_native_usb_bind(&providers.shared,board.handles[0],board.handles[1]))platform_panic("board bind",6);
    if(a733_board_host_workload(s->workload)){
    struct a733_typec_native_config tc={.clocks=&providers.shared.clocks,.pins=&providers.shared.pins,
        .rails=&providers.shared.rails,.pmic=&providers.shared.pmic,.locks=&providers.shared.locks,
        .provider_task=board.handles[2],.power_task=board.handles[3]};
    tc.electrical=(struct a733_typec_config){.owner=s->typec_owner,.generation=s->generation,
        .qualification=s->topology,.recovery=s->recovery_authority,.source_min_mv=s->source_min_mv,
        .source_max_mv=s->source_max_mv,.source_ma=s->source_ma,
        .zero_threshold_max_mv=s->zero_threshold_max_mv,.device_id=(uint8_t)s->fusb_device_id};
    for(unsigned i=0;i<4;++i)tc.expected[i]=(struct a733_pin_config){s->typec_pins[i][0],s->typec_pins[i][1],s->typec_pins[i][2]};
    if(!a733_typec_native_init(&board.typec,&tc))platform_panic("board typec",7);
    struct a733_usb2_platform_config *hc=&board.host_config;
    *hc=(struct a733_usb2_platform_config){.owner=s->usb2_owner,.identity=s->generation,.topology=s->topology,
        .deadline=s->deadline_us-10000,.lifetime_deadline=s->deadline_us-10000,.pck_client=s->pck_client,.revision=s->usb2_revision,.superspeed=s->workload==6||s->workload==8||s->workload==10||s->workload==12,
        .companion_root=s->workload==10||s->workload==12,
        .topology_mode=(s->workload==6||s->workload==8||s->workload==10||s->workload==12)?s->usb_topology+1:0};
    memcpy(hc->fabric,s->fabric,sizeof(hc->fabric));memcpy(hc->fabric_hz,s->fabric_hz,sizeof(hc->fabric_hz));
    memcpy(hc->supply_uv,s->usb_supply_uv,sizeof(hc->supply_uv));
    struct device_memory_pool *pool=a733_memory_uncached_init();
    if(!pool||!a733_usb2_native_init(&board.host,hc,&providers.shared.locks,board.handles[4],pool,
       &providers.shared.clocks,&providers.shared.rails,&providers.shared.pmic,&providers.shared.gpu,
       &board.typec.provider,host_admit,&board))platform_panic("board usb2",8);
#ifdef SUNSTONE_BOARD_USB2_IRQ
    if(!board_host_irq_bind())platform_panic("board usb2 irq",8);
#endif
    }
    if(a733_board_radio_workload(s->workload)){
        const struct board_radio_profile *profile=radio_profile();
        if(!profile||!board_radio_startup(&radio,&providers.shared,&providers.ce,&providers,sizeof(providers),
           profile,
#ifdef SUNSTONE_BOARD_SUPERVISED
           runtime_profile_digest,
#else
           s->radio_profile_digest,
#endif
           board_radio_chip_id(),board.handles[5],board.handles[6],&board.watchdog_state))
            platform_panic("board radio",9);
        radio.config.lan_run=s->epoch;
    }
    /* The resident service reports progress to the watchdog (1 s window). */
    const struct a733_power_service_config service={s->pmic_owner,s->deadline_us,1000000u/configTICK_RATE_HZ,
        BOARD_RESIDENT()?500000u:0};
    if(!a733_power_domains_native_init(&providers.domains_native,board.handles[0])||
       !a733_power_domains_init(&providers.domains,&providers.shared.pmic,&providers.domains_native.operations,
           &providers.domains_native,&service))platform_panic("board power domains",12);
#ifdef SUNSTONE_BOARD_APPLICATION
    if(board_application_start()!=1)platform_panic("board application startup",11);
#endif
    vTaskStartScheduler();platform_panic("board scheduler returned",9);
}
