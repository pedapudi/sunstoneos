/* The OS image's startup and the tasks of the board's own devices: the PMIC, USB0, the USB host (Type-C, port power,
 * USB2), the radio (owner and network client) and the supervisor. The PMIC, USB0 and the supervisor are core and run
 * from boot. The USB host and the radio are optional services: their tasks exist from boot and wait for the first open
 * (os_service_await) before they touch their hardware. Board facts come from include/a733_board.h and this boot's
 * identity from the boot record (os-boot.h). */
#include "board.h"
#include "os.h"
#include "os-task.h"
#include "supervisor-wait.h"
#include "cpu-return.h"
#include "radio-quiesce.h"
#include "quiesce.h"
#include "a733_smp_placement.h"
#include "a733_rt_partition.h"
extern int os_usb_quiesce_start(void) __attribute__((weak));
#ifdef SUNSTONE_A733_USB_FAILURE_TEST
extern void os_usb_failure_checkpoint(unsigned);
#endif
#include "host_irq.h"
#include "sunstone_crumb.h"
#include "sunstone_log.h"
#include "sunstone_task_stack.h"
#include "cached.h"
#include "a733_memory_uncached.h"
#include "platform.h"
#include "a733_storage_digest.h"
#include "a733_i2c_bus.h"
#include "a733_uart_bus.h"
#include "aarch64_device_memory.h"
#include <string.h>
struct board_application board;
struct board_provider providers;
static struct board_radio radio;
/* This radio, for the OS services that serve its module's clients (apps/os/radio.c, apps/os/bluetooth.c). */
struct board_radio *os_board_radio(void){return &radio;}
/* The Bluetooth controller service (apps/os/bluetooth.c) is this module's other client; absent outside the radio station. */
extern void os_bluetooth_poll(void) __attribute__((weak));
extern uint64_t os_bluetooth_next_deadline(uint64_t) __attribute__((weak));
extern int os_bluetooth_closed(void) __attribute__((weak));

/* One holder for each supplier that can keep a token in this composition. */
enum board_rail_holder {
    BOARD_RAIL_DOMAIN_VERIFY,
    BOARD_RAIL_USB0,
    BOARD_RAIL_TYPEC,
    BOARD_RAIL_USB2,
    BOARD_RAIL_RADIO,
    BOARD_RAIL_SD0,
    BOARD_RAIL_NPU,
    BOARD_RAIL_CPU_CLOCK,
    BOARD_RAIL_PERF_SNAPSHOT,
    BOARD_RAIL_G2D,
    BOARD_RAIL_VIDEO_DECODE,
    BOARD_RAIL_VIDEO_ENCODE,
    BOARD_RAIL_GPU_PMIC,
    BOARD_RAIL_GPU_VOLTAGE,
    BOARD_RAIL_DEINTERLACE,
    BOARD_RAIL_PCIE,
    BOARD_RAIL_CAMERA,
    BOARD_RAIL_DISPLAY_SUPPLY,
    BOARD_RAIL_DISPLAY_VO1,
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
    BOARD_CLOCK_GPU_PARENT,
    BOARD_CLOCK_BLUETOOTH,
    BOARD_CLOCK_DEINTERLACE,
    BOARD_CLOCK_DE_SYS,
    BOARD_CLOCK_DISPLAY_VO1,
    BOARD_CLOCK_DISPLAY_DE,
    BOARD_CLOCK_CAMERA,
    BOARD_CLOCK_PCIE,
    BOARD_CLOCK_ADC,
    BOARD_CLOCK_SPI3,
    BOARD_CLOCK_HOLDER_COUNT
};
static struct a733_clock_holder board_clock_holders[BOARD_CLOCK_HOLDER_COUNT
    + A733_I2C_BUS_COUNT + A733_UART_PORT_COUNT
    ];
/* The board is live until a fatal failure; the OS has no end time. */
int board_live(void *unused)
{(void)unused;return !atomic_load_explicit(&board.fatal,memory_order_acquire);}
static void fail_close(void)
{atomic_fetch_or_explicit(&board.watchdog_state,4,memory_order_release);
 atomic_store_explicit(&board.fatal,1,memory_order_release);}
#ifdef SUNSTONE_CRUMBS
static atomic_uint fail_recorded;
#endif
uint32_t board_live_refusal(void)
{
    const uint64_t now=a733_smp_counter()/24;
    return (atomic_load_explicit(&board.fatal,memory_order_acquire)?1u<<28:0)|(uint32_t)((now/1000)&0x0fffffff);
}
/* EL0 or EL1. The first caller on any core records its site in the breadcrumb words; what fails after it is most often its
 * consequence (an application's failure ends the boot, and the owners that see the closed board fail too). */
__attribute__((noinline)) void board_fail_note(uint32_t site,uint32_t value,const void *caller)
{
#ifdef SUNSTONE_CRUMBS
    if(!atomic_exchange_explicit(&fail_recorded,1,memory_order_acq_rel))sunstone_crumb_fail(site,value,caller);
#else
    (void)site;(void)value;(void)caller;
#endif
}
__attribute__((noinline)) void board_fail(void *context)
{
    board_fail_note(SUNSTONE_CRUMB_FAIL_SITE(BOARD)|SUNSTONE_CRUMB_FAIL_RETURN,(uint32_t)(uintptr_t)context,
        __builtin_return_address(0));
    fail_close();
}
/* A located failure closes the board without adding another failure note. */
__attribute__((noinline)) void board_fail_at(uint32_t site,uint32_t value,const void *caller)
{
    board_fail_note(site,value,caller);
    fail_close();
}
/* Every fatal path calls this with its status: a privileged exit at EL1 (apps/os/platform.c) and EL3 on any core
 * (apps/os/continue.S). It only closes the board, so no other core starts more work; the watchdog then resets it. It
 * leaves no record: EL3 records a fatal exit's status, detail, ELR and FAR itself, and keeps the first record only. */
void a733_storage_maintenance_stop(unsigned status)
{
    (void)status;
    fail_close();a733_typec_revoke(&board.typec.provider);
}
static _Noreturn void park(void){for(;;)vTaskSuspend(NULL);}
/* Every board task that stops for good parks here. Outside a stop, and before a failure closed the board, a park is
 * a failure: it is recorded at the caller's site with the owner's state as the value, so no task parks silently.
 * During a stop, or after a recorded failure, the stop or that failure carries the record. */
static __attribute__((noinline)) _Noreturn void board_park_at(uint32_t site,uint32_t value,const void *caller)
{
    if(!atomic_load_explicit(&board.fatal,memory_order_acquire)&&!os_stop_requested())
        board_fail_at(site,value,caller);
    park();
}
#define PARK(value) board_park_at(SUNSTONE_CRUMB_FAIL_SITE(BOARD),(value),SUNSTONE_CRUMB_HERE())
void vApplicationStackOverflowHook(TaskHandle_t task,char *name)
{
    (void)task;platform_panic(name,2);
}
/* The power service task: every PMIC transaction and domain transition. It
 * blocks until a submit or row request notifies it, or for the ticks the step
 * returns; faults park it with ownership held. */
static void pmic(void *unused)
{
    (void)unused;unsigned typec_ready_notified=0;
    unsigned radio_ready_notified=0;
    for(;;){
        /* A stop's PMIC class, once its supervisor requests it (apps/os/cpu-return.c). */
        os_cpu_return_pmic();
        if(!board_live(NULL))PARK(board_live_refusal());
        const uint32_t ticks=a733_power_service_step(&providers.domains);
        const int ready=a733_power_service_ready(&providers.domains);
        if(ready>0){
            atomic_store_explicit(&providers.shared.pmic_ready,1,memory_order_release);
            extern void os_sd_pmic_ready(void) __attribute__((weak));
            if(os_sd_pmic_ready)os_sd_pmic_ready();
            /* The USB0 owner's startup waits on PMIC readiness and on request results, which publish no completion
             * of their own (apps/os/usb0-wait.h). The handle exists before scheduling. */
            if(board.handles[BOARD_SLOT_USB0]&&!atomic_load_explicit(&providers.shared.usb_prepared,memory_order_acquire))
                xTaskNotifyGive(board.handles[BOARD_SLOT_USB0]);
            /* The Type-C provider starts on PMIC readiness (apps/os/typec-wait.h); its handle exists before scheduling,
             * and the notification survives a publication before the provider first waits. */
            if(!typec_ready_notified&&board.handles[BOARD_SLOT_TYPEC]){
                typec_ready_notified=1;xTaskNotifyGive(board.handles[BOARD_SLOT_TYPEC]);
            }
            /* The handle exists before scheduling; the notification survives
             * a readiness publication before the radio starts waiting. */
            if(!radio_ready_notified&&board.handles[BOARD_SLOT_RADIO]){
                radio_ready_notified=1;xTaskNotifyGive(board.handles[BOARD_SLOT_RADIO]);
            }
        }
        else if(ready<0){
            const struct a733_pmic *p=providers.domains.pmic;
            const uint32_t site=SUNSTONE_CRUMB_FAIL_SITE(PMIC),value=p&&p->rails?a733_power_authority_load(&p->rails->authority):~0u;
            if(!os_cpu_return_pmic_fault(site,value,SUNSTONE_CRUMB_HERE()))
                board_fail_at(site,value,SUNSTONE_CRUMB_HERE());
            PARK(value);
        }
        BOARD_PROGRESS(BOARD_SERVICE_PMIC);
        (void)ulTaskNotifyTake(pdTRUE,(TickType_t)ticks);
    }
}
#include "typec-wait.h"
static void typec(void *unused)
{
    (void)unused;int started=0;
    os_service_await(OS_SERVICE_USB_HOST);
    typec_owner_bind(BOARD_SERVICE_TYPEC);
    for(;;){
        if(a733_typec_native_stop_requested(&board.typec)){
            TYPEC_WHERE(5);typec_irq_retire();
            if(a733_typec_native_provider_stop_poll(&board.typec)){
                if(board.handles[BOARD_SLOT_USB2])xTaskNotifyGive(board.handles[BOARD_SLOT_USB2]);
                PARK((uint32_t)board.typec.provider.state);
            }
            BOARD_PROGRESS(BOARD_SERVICE_TYPEC);TYPEC_WHERE(6);
            if(board.typec.bus.state>=A733_TWI_BEGIN&&board.typec.bus.state<=A733_TWI_COMPLETE)taskYIELD();
            else vTaskDelay(1);
            TYPEC_WHERE(7);continue;
        }
        if(!board_live(NULL))a733_typec_revoke(&board.typec.provider);
        if(!started&&board_live(NULL)&&atomic_load_explicit(&providers.shared.pmic_ready,memory_order_acquire)){
            if(a733_typec_begin(&board.typec.provider)<0)a733_typec_revoke(&board.typec.provider);
            started=1;
        }
        if(started)(void)a733_typec_poll(&board.typec.provider);
        /* The first time only: a device that never takes VBUS is tried about twice a second. */
        static unsigned told;
        if(!told&&board.typec.provider.dropped[5]){told=1;os_log_milestone("USB-C power did not rise, retrying");}
#ifdef SUNSTONE_A733_USB_FAILURE_TEST
        /* Only the provider has a coherent view of both CC pins and the reasons
         * for returning to LOOK. Publish those together, without another I2C read. */
        const struct a733_typec *port=&board.typec.provider;
        if(port->state==A733_TYPEC_LOOK){
            unsigned drops=0;
            for(unsigned i=0;i<sizeof(port->dropped)/sizeof(port->dropped[0]);++i)
                if(port->dropped[i])drops|=1u<<i;
            if(port->wait_irq||drops){
                atomic_store_explicit(&os_usb_owner_wakes.look,port->cc[0]<<4|port->cc[1]<<6|drops<<8,memory_order_release);
                os_usb_failure_checkpoint(2);
            }
        }
#endif
        BOARD_PROGRESS(BOARD_SERVICE_TYPEC);
        typec_provider_wait(started);
    }
}
static void power(void *unused)
{
    (void)unused;os_service_await(OS_SERVICE_USB_HOST);
    typec_owner_bind(BOARD_SERVICE_POWER);
    for(;;){
        if(a733_typec_native_stop_requested(&board.typec)){
            if(a733_typec_native_power_stop_poll(&board.typec)){
                if(board.handles[BOARD_SLOT_USB2])xTaskNotifyGive(board.handles[BOARD_SLOT_USB2]);
                PARK((uint32_t)board.typec.provider.state);
            }
            BOARD_PROGRESS(BOARD_SERVICE_POWER);vTaskDelay(1);continue;
        }
        if(!board_live(NULL))a733_typec_revoke(&board.typec.provider);
        (void)a733_typec_native_power_poll(&board.typec);
        BOARD_PROGRESS(BOARD_SERVICE_POWER);
        /* Retained or failed USB work never suspends this task: it waits for the next lease expiry or event. */
        typec_owner_wait(BOARD_SERVICE_POWER,a733_typec_native_power_next(&board.typec,typec_now_us()));
    }
}
static void radio_owner(void *unused)
{
    (void)unused;
    /* The radio is an optional service: nothing of the module is touched before its first open (a socket, the Wi-Fi
     * station or the Bluetooth controller). The bring-up reads the module's profile and firmware from the volume
     * (apps/os/radio.c); without those files the open fails at once. The service runs once the module's firmware has
     * started; a module that fails before that (absent, or not answering on SDIO) fails the open the same way, so a
     * caller sees "no device" rather than a radio that never comes up. Either way the OS runs on. */
    os_service_await(OS_SERVICE_RADIO);
    if(os_radio_bring_up(&radio,board.handles[BOARD_SLOT_RADIO],board.handles[BOARD_SLOT_NETWORK],&board.watchdog_state)!=1){
        atomic_store_explicit(&board.radio_result,3,memory_order_release);
        os_service_absent(OS_SERVICE_RADIO);
        if(board.handles[BOARD_SLOT_NETWORK])xTaskNotifyGive(board.handles[BOARD_SLOT_NETWORK]);
        /* This task is also the controller service's: an open now or later fails, and a stop finds it closed. */
        for(;;){
            if(os_bluetooth_poll)os_bluetooth_poll();
            (void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
        }
    }
    atomic_store_explicit(&board.radio_result,1,memory_order_release);
    if(board.handles[BOARD_SLOT_NETWORK])xTaskNotifyGive(board.handles[BOARD_SLOT_NETWORK]);
    unsigned opened=0;
    for(;;){
        if(!opened){
            if(radio.station.firmware.state==AIC8800_FW_START_CONFIRMED){os_service_ready(OS_SERVICE_RADIO);opened=1;}
            else if(atomic_load_explicit(&board.radio_result,memory_order_acquire)==3){os_service_absent(OS_SERVICE_RADIO);opened=1;}
        }
        int parked=os_radio_quiesce_parked();
        if(parked)goto radio_return_wait;
        if(os_radio_quiesce_requested()){
            parked=os_radio_quiesce_poll(&radio,0)==2;
            goto radio_return_wait;
        }
        if(!board_live(NULL)){
            (void)board_radio_external_failure(&radio);
            atomic_store_explicit(&board.radio_result,3,memory_order_release);
        }else if(atomic_load_explicit(&providers.shared.pmic_ready,memory_order_acquire)){
            enum board_radio_result r=board_radio_poll(&radio);
            os_radio_scan_step(&radio,(int)r);
            if(r==BOARD_RADIO_RETAINED||r==BOARD_RADIO_INVALID){
                atomic_store_explicit(&board.radio_result,3,memory_order_release);
                /* A failure that left nothing powered (a guard refusal, or a completed failure shutdown) is not a
                 * board failure: the OS runs on with the record. */
                if(!a733_radio_platform_clean(&radio.platform)&&
                   !os_radio_quiesce_fault((uint32_t)r,SUNSTONE_CRUMB_HERE())){
                    board_fail_at(SUNSTONE_CRUMB_FAIL_BOARD<<12|0x90du,board_radio_trail(&radio),SUNSTONE_CRUMB_HERE());
                    atomic_fetch_or_explicit(&board.watchdog_state,4,memory_order_release);
                    a733_typec_revoke(&board.typec.provider);
                }
            }
        }
radio_return_wait:
        /* The same owner task serves the module's Bluetooth client, the controller service. */
        if(os_bluetooth_poll)os_bluetooth_poll();
        if(parked&&(!os_bluetooth_closed||os_bluetooth_closed()))PARK(board_radio_trail(&radio));
        /* A failed radio stops reporting; its fault made the radio service unavailable (apps/os/quiesce.c), so the
         * supervisor no longer watches it and the OS runs on. A failure that left nothing powered (a guard refusal or a
         * completed failure shutdown) keeps reporting, as the network client does. */
        if(atomic_load_explicit(&board.radio_result,memory_order_acquire)!=3||a733_radio_platform_clean(&radio.platform))BOARD_PROGRESS(OS_TASK_RADIO);
        uint64_t until=OS_NO_DEADLINE_US;
        if(os_bluetooth_next_deadline){
            uint64_t bluetooth_until=os_bluetooth_next_deadline(until);
            if(bluetooth_until<until)until=bluetooth_until;
        }
        int waited=board_radio_owner_wait(&radio,until);
        if(waited<0){
            atomic_store_explicit(&board.radio_result,3,memory_order_release);
            const uint32_t trail=board_radio_trail(&radio);
            /* Recorded: a stop holds it, or outside a stop the radio is a device that failed and the OS runs on.
             * Otherwise the failure is the board's, with the trail. */
            const int recorded=os_radio_quiesce_fault(0x909u,SUNSTONE_CRUMB_HERE());
            if(!recorded){
                board_fail_at(SUNSTONE_CRUMB_FAIL_BOARD<<12|0x909u,trail,SUNSTONE_CRUMB_HERE());
                atomic_fetch_or_explicit(&board.watchdog_state,4,memory_order_release);
                a733_typec_revoke(&board.typec.provider);
            }
            if(board.handles[BOARD_SLOT_NETWORK])xTaskNotifyGive(board.handles[BOARD_SLOT_NETWORK]);
            if(recorded)park();
            PARK(trail);
        }
        if(!waited)vTaskDelay(1); /* Unbound reference composition only. */
    }
}
static void radio_client(void *unused)
{
    (void)unused;
    /* The network client runs once the owner has brought the module up, and parks when the bring-up failed: the owner
     * notifies this task with either result. */
    while(!atomic_load_explicit(&board.radio_result,memory_order_acquire)){
        (void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
        if(atomic_load_explicit(&board.radio_result,memory_order_acquire)==3)park();
    }
    for(;;){
        if(board_live(NULL)&&!os_radio_quiesce_requested()){
            int r=board_radio_client_poll(&radio);
            if(r<0){
                atomic_store_explicit(&board.radio_result,3,memory_order_release);
                if(!os_radio_quiesce_fault((uint32_t)r,SUNSTONE_CRUMB_HERE())){
                    board_fail_at(SUNSTONE_CRUMB_FAIL_BOARD<<12|0x90eu,board_radio_trail(&radio),SUNSTONE_CRUMB_HERE());
                    atomic_fetch_or_explicit(&board.watchdog_state,4,memory_order_release);
                    a733_typec_revoke(&board.typec.provider);
                }
            }else if(r==1){
                unsigned verified=0;
                if(board_radio_client_result(&radio,&verified)!=1)goto radio_client_wait;
                atomic_store_explicit(&board.radio_bytes,verified,memory_order_relaxed);
                unsigned expected=1;
                (void)atomic_compare_exchange_strong_explicit(&board.radio_result,&expected,2,
                    memory_order_release,memory_order_relaxed);
            }
        }
radio_client_wait:
        if(os_radio_quiesce_requested())PARK(board_radio_trail(&radio));
        if(board_live(NULL)&&(atomic_load_explicit(&board.radio_result,memory_order_acquire)!=3||
           a733_radio_platform_clean(&radio.platform)))BOARD_PROGRESS(OS_TASK_NETWORK);
        int waited=board_radio_client_wait(&radio);
        if(waited<0){
            atomic_store_explicit(&board.radio_result,3,memory_order_release);
            const uint32_t trail=board_radio_trail(&radio);
            /* Recorded: a stop holds it, or outside a stop the radio is a device that failed and the OS runs on.
             * Otherwise the failure is the board's, with the trail. */
            const int recorded=os_radio_quiesce_fault(0x90au,SUNSTONE_CRUMB_HERE());
            if(!recorded){
                board_fail_at(SUNSTONE_CRUMB_FAIL_BOARD<<12|0x90au,trail,SUNSTONE_CRUMB_HERE());
                atomic_fetch_or_explicit(&board.watchdog_state,4,memory_order_release);
                a733_typec_revoke(&board.typec.provider);
            }
            if(board.handles[BOARD_SLOT_RADIO])xTaskNotifyGive(board.handles[BOARD_SLOT_RADIO]);
            if(recorded)park();
            PARK(trail);
        }
        if(!waited)vTaskDelay(1); /* Unbound reference composition only. */
    }
}
static void supervise(void *unused)
{
    (void)unused;
    struct os_supervisor_wait wait={0};
    if(!os_supervisor_wait_init(&wait)){
        board_fail_at(SUNSTONE_CRUMB_FAIL_SITE(BOARD),0x7d0u,SUNSTONE_CRUMB_HERE());
        PARK(0x7d0u);
    }
    for(;;){
        /* The watchdog armed before the OS bounds every hang. A failure, an expired service window, a core service
         * still silent at the first expiry after the handoff (os_boot_first_expiry) or a refused renewal closes the
         * board and stops renewal; the watchdog then resets it. A stop (apps/os/cpu-return.c) renews while it is inside
         * its bound and ends the OS itself. */
        /* Device faults recorded since the last pass, lowest number first (apps/os/quiesce.c); a fault whose cause has
         * not been recorded yet waits for it. */
        os_quiesce_note_recorded(board_fail_note,0);
        if(os_stop_requested()?!os_stop_supervise(board.handles[BOARD_SLOT_SUPERVISOR]):(!board_live(NULL)||
           board_resident_renew(board.handles[BOARD_SLOT_SUPERVISOR],os_boot_first_expiry())!=1)){
            /* The boot ends here: every recorded fault is noted, in number order, before the stop's own record. */
            os_quiesce_note_recorded(board_fail_note,1);
            const uint64_t w=board_resident_stop_record();
            board_fail_at(SUNSTONE_CRUMB_BOARD_STOP,(uint32_t)w,(const void *)(uintptr_t)(w>>32));
            a733_typec_revoke(&board.typec.provider);
            /* Status 5: renewal stopped. The reason reaches this core's retained slot, and on core 0 the result. */
            a733_smp_exit_privileged(5,board_resident_stop_detail());
        }
        if(os_supervisor_wait_next(&wait)<0){
            board_fail_at(SUNSTONE_CRUMB_FAIL_SITE(BOARD),0x7d1u,SUNSTONE_CRUMB_HERE());
            PARK(0x7d1u);
        }
    }
}
static const struct board_task {
    const char *name;
    void (*entry)(void *);
    uint32_t words;
    uint32_t priority;
} board_tasks[BOARD_SLOT_COUNT] = {
    [BOARD_SLOT_PMIC]       = {"board-pmic",     pmic,            4096, OS_PRIORITY_BOARD_PMIC},
    [BOARD_SLOT_USB0]       = {"board-usb0",     board_usb0_task, 2048, OS_PRIORITY_BOARD_USB0},
    [BOARD_SLOT_TYPEC]      = {"board-typec",    typec,           4096, OS_PRIORITY_BOARD_TYPEC},
    [BOARD_SLOT_POWER]      = {"board-power",    power,           2048, OS_PRIORITY_BOARD_POWER},
    [BOARD_SLOT_USB2]       = {"board-usb2",     board_host_task, 8192, OS_PRIORITY_BOARD_USB2},
    [BOARD_SLOT_RADIO]      = {"board-radio",    radio_owner,     8192, OS_PRIORITY_BOARD_RADIO},
    [BOARD_SLOT_NETWORK]    = {"board-net",      radio_client,    2048, OS_PRIORITY_BOARD_NET},
    [BOARD_SLOT_SUPERVISOR] = {"board-watchdog", supervise,       4096, OS_PRIORITY_BOARD_WATCHDOG},
};

int a733_storage_native_task_privileged(void (*entry)(void *),void *context)
{
    if(board_application_task_privileged(entry,context)==1)return 1;
    if(context)return 0;
    for(enum board_task_slot i=0;i<BOARD_SLOT_COUNT;++i)
        if(entry==board_tasks[i].entry)return 1;
    return 0;
}
void a733_smp_diagnostic_start(void)
{
    if(!a733_smp_device_preparation_admitted())platform_panic("board bootstrap",1);
    const struct os_boot *boot=os_boot();
    if(!boot->ready||boot->epoch!=a733_cached_runtime[0].epoch)platform_panic("boot record",2);
    atomic_init(&board.radio_result,0);
    atomic_init(&board.watchdog_state,1);
    atomic_init(&board.result,0);
    /* The providers' handoff identity is this boot's generation; their owners and pins are the board's
     * (include/a733_board.h). */
    static const uint8_t pmic_pins[2][3]=A733_BOARD_PMIC_PINS;
    static const uint32_t fabric[3]=A733_BOARD_FABRIC,fabric_hz[3]=A733_BOARD_FABRIC_HZ;
    struct a733_native_usb_config b={.identity=boot->generation};
    b.pmic.owner=A733_BOARD_PMIC_OWNER;b.pmic.identity=boot->generation;
    for(unsigned i=0;i<2;++i)b.pmic.pins[i]=(struct a733_pin_config){pmic_pins[i][0],pmic_pins[i][1],pmic_pins[i][2]};
    /* Bank L: PL0 and PL1 the PMIC's TWI; PL7 the status LED, which the halt flashes (apps/os/cpu-return.c halt_led);
     * PL8, PL9, PL12 and PL13 the Type-C port's. PL9, the FUSB302 INT_N, is an EINT (platform/a733/typec_native.c); no
     * other bank-L pin takes one. Banks G and M: the radio module's SDIO, UART and control pins. Declaring a pin here
     * only lets its owner lease it; nothing is written until that service is opened. */
    b.pins.authorized[A733_PIN_L]=UINT32_C(3)|UINT32_C(1)<<7|UINT32_C(1)<<8|UINT32_C(1)<<9|UINT32_C(1)<<12|UINT32_C(1)<<13;
    b.pins.irq_banks=UINT32_C(1)<<A733_PIN_L;
    /* Banks L and M start with no known latch bits: the pin manager keeps the outputs it finds and writes each other
     * pin's latch before it makes that pin an output. */
    b.pins.latch[0]=(struct a733_pin_latch_handoff){A733_BOARD_LATCH_L_IDENTITY,A733_BOARD_LATCH_L_OWNER,0,0};
    b.pins.authorized[A733_PIN_G]=0x3f;b.pins.authorized[A733_PIN_M]=3;
    b.pins.latch[1]=(struct a733_pin_latch_handoff){A733_BOARD_LATCH_M_IDENTITY,A733_BOARD_LATCH_M_OWNER,0,0};
    b.usb.owner=A733_BOARD_USB0_OWNER;b.usb.handoff=boot->generation;b.usb.deadline_us=OS_NO_DEADLINE_US;
    /* USB0 starts from whatever state it finds (drivers/usb/a733_usb_platform.c BLOCK_RESET): a card boot and a FEL
     * launch start alike. */
    for(unsigned i=0;i<3;++i){b.usb.fabric[i]=fabric[i];b.usb.rate_hz[i]=fabric_hz[i];}
#ifdef SUNSTONE_SMP_NEWLIB
    /* The board starts newlib's task locks once before admitting the first task. */
    extern void runtime_smp_init(void);
    runtime_smp_init();
#endif
    if(board_application_pins(&b.pins)!=1)platform_panic("board application pins",10);
    if(!os_scheduler_tasks_prepare())platform_panic("scheduler task capacity",4);
    if(!os_board_providers_init(&b,board_usb0_provider_fail,
         A733_RAIL_HOLDERS(board_rail_holders),A733_CLOCK_HOLDERS(board_clock_holders)))platform_panic("board shared providers",4);
    if(!os_usb_quiesce_start||!os_usb_quiesce_start())platform_panic("USB stop registration",5);
    for(enum board_task_slot i=0;i<BOARD_SLOT_COUNT;++i){
        const struct board_task *task=&board_tasks[i];
        board.stacks[i]=os_guarded_task_stack(task->words);
        if(!board.stacks[i])platform_panic("board stacks",5);
        board.handles[i]=xTaskCreateStatic(task->entry,task->name,task->words,NULL,task->priority,
                                           board.stacks[i],&board.tasks[i]);
        if(!board.handles[i])platform_panic("board tasks",5);
#if configNUMBER_OF_CORES > 1
        /* Core 0 keeps the supervisor for the EL3 stop record and the PMIC, USB0, Type-C and power owners
         * for their interrupt routes. USB2 and the elastic radio owner wake from interrupts on core 0. */
        switch(i){
        case BOARD_SLOT_RADIO:
#ifndef A733_SMP_ELASTIC_POOL
            vTaskCoreAffinitySet(board.handles[i],1u<<A733_SMP_NETWORK_CORE);
            break;
#endif
        case BOARD_SLOT_USB2:
            vTaskCoreAffinitySet(board.handles[i],os_elastic_affinity());
            os_elastic_track(board.handles[i]);
            break;
        case BOARD_SLOT_NETWORK:
            vTaskCoreAffinitySet(board.handles[i],a733_rt_effective_app_mask());
            break;
        default:
            vTaskCoreAffinitySet(board.handles[i],1u);
        }
#endif
    }
    /* The optional services' tasks wait for the first open. */
    os_service_owner(OS_SERVICE_USB_HOST,board.handles[BOARD_SLOT_TYPEC]);
    os_service_owner(OS_SERVICE_USB_HOST,board.handles[BOARD_SLOT_POWER]);
    os_service_owner(OS_SERVICE_USB_HOST,board.handles[BOARD_SLOT_USB2]);
    os_service_owner(OS_SERVICE_RADIO,board.handles[BOARD_SLOT_RADIO]);
    if(!a733_native_usb_bind(&providers.shared,board.handles[BOARD_SLOT_PMIC],board.handles[BOARD_SLOT_USB0]))
        platform_panic("board bind",6);
    /* The USB host's owners are constructed here and touch the port only once their tasks run, after the first open. */
    struct a733_typec_native_config tc={.clocks=&providers.shared.clocks,.pins=&providers.shared.pins,
        .rails=&providers.shared.rails,.pmic=&providers.shared.pmic,.locks=&providers.shared.locks,
        .provider_task=board.handles[BOARD_SLOT_TYPEC],.power_task=board.handles[BOARD_SLOT_POWER]};
    tc.electrical=(struct a733_typec_config){.usb2_only=1,.owner=A733_BOARD_TYPEC_OWNER,.generation=boot->generation,
        .source_min_mv=A733_BOARD_SOURCE_MIN_MV,
        .source_max_mv=A733_BOARD_SOURCE_MAX_MV,.source_ma=A733_BOARD_SOURCE_MA,
        .zero_threshold_max_mv=A733_BOARD_ZERO_THRESHOLD_MAX_MV,.device_id=A733_BOARD_FUSB_DEVICE_ID};
    if(!a733_typec_native_init(&board.typec,&tc))platform_panic("board typec",7);
    struct a733_usb2_platform_config *hc=&board.host_config;
    *hc=(struct a733_usb2_platform_config){.owner=A733_BOARD_USB2_OWNER,.identity=boot->generation,
        .pck_client=A733_BOARD_USB2_PCK_CLIENT,.revision=A733_BOARD_USB2_REVISION};
    memcpy(hc->fabric,fabric,sizeof(hc->fabric));memcpy(hc->fabric_hz,fabric_hz,sizeof(hc->fabric_hz));
    struct device_memory_pool *pool=a733_memory_uncached_init();
    if(!pool||!a733_usb2_native_init(&board.host,hc,&providers.shared.locks,board.handles[BOARD_SLOT_USB2],pool,
       &providers.shared.clocks,&providers.shared.rails,&providers.shared.pmic,&providers.shared.gpu,
       &board.typec.provider))platform_panic("board usb2",8);
    board.host.bus_powered_hubs=1;
#ifdef SUNSTONE_USB_HOST_HUB_TIERS
    board.host.hub_tiers=SUNSTONE_USB_HOST_HUB_TIERS;
#endif
    if(!board_host_irq_bind())platform_panic("board usb2 irq",8);
    /* The PMIC service reports progress to the supervisor (1 s window). */
    const struct a733_power_service_config service={A733_BOARD_PMIC_OWNER,1000000u/configTICK_RATE_HZ,500000u};
    if(!a733_power_domains_native_init(&providers.domains_native,board.handles[BOARD_SLOT_PMIC])||
       !a733_power_domains_init(&providers.domains,&providers.shared.pmic,&providers.domains_native.operations,
           &providers.domains_native,&service))platform_panic("board power domains",12);
    if(board_application_start()!=1)platform_panic("board application startup",11);
    vTaskStartScheduler();platform_panic("board scheduler returned",9);
}
