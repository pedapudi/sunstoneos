/* Production board wait planning; source ownership and device MMIO have their
 * independent full-controller check in event-misc-sdio.c. */
#include "host_rtos.h"
#include "radio.h"
#include "sunstone_deadline.h"
#include "a733_radio_profile.h" /* the production event work's profile marks, which compile to nothing here */
#include <assert.h>
#include <stdio.h>
enum { STARTING,CONNECTING,SECURING,ONLINE,SCANNING,SCANNED,SHUTTING_DOWN,DOWN };
static struct board_radio radio;
static struct a733_native_usb shared;
static unsigned ready,certificates,late,prepares,ce_waiting;
static int ce_prepare_ret;
static uint64_t ce_deadline;
int os_radio_owner_blocked_until(uint64_t until) __attribute__((weak));
int os_ce_entropy_prepare(uint64_t *until) __attribute__((weak));
int os_ce_entropy_waiting(void) __attribute__((weak));
int os_ce_entropy_prepare(uint64_t *until)
{
    if(ce_prepare_ret)return ce_prepare_ret;
    if(ce_deadline&&(!*until||ce_deadline<*until))*until=ce_deadline;
    return 0;
}
int os_ce_entropy_waiting(void){return (int)ce_waiting;}
/* late: the owner's timer matures while it prepares the wait, and the OS certificate (board_service_blocked_until)
 * refuses a deadline that is no longer in the future. */
int os_radio_owner_blocked_until(uint64_t until)
{
    if(late){host_advance_us(until-host_time_us());return 0;}
    assert(until>host_time_us());++certificates;return 1;
}
int a733_radio_events_begin(struct a733_radio_events *e){return e==&radio.events;}
int a733_radio_events_prepare(struct a733_radio_events *e,uint64_t *until)
{assert(e==&radio.events);(void)until;++prepares;return 0;}
int aic8800_transport_event_work(const struct aic8800_sdio_transport *t,uint64_t now)
{(void)t;(void)now;return ready;}
/* No network task runs in this plan: it has no work and no deadline. */
int aic8800_netdev_work(const struct aic8800_netdev *n,uint64_t now){(void)n;(void)now;return 0;}
uint64_t aic8800_netdev_deadline(const struct aic8800_netdev *n){(void)n;return UINT64_MAX;}
#include "radio-protocol-deadline.inc"
#include "radio-plan-events.inc"
static void owner(void *unused)
{
    (void)unused;radio.constructed=1;radio.config.shared=&shared;
    radio.platform.config.lifetime_deadline_us=5000000;radio.config.startup_deadline_us=2000000;
    assert(!event_work(&radio)&&radio.event_until==2000000&&certificates==1);
    atomic_store(&shared.pmic_ready,1);radio.stage=ONLINE;radio.platform.stage=RSTAGE_READY;
    radio.platform.host.state=SUNXI_SDIO_READY;radio.session.transport.initialized=1;
    radio.session.transport.state=AIC8800_TRANSPORT_RUNTIME;
    radio.session.deadline=4000000;radio.session.config.renew_margin_us=500000;radio.session.transport.deadline=3700000;
    assert(!event_work(&radio)&&radio.event_until==3500000); /* Renewal wins; startup bound is retired. */
    radio.event_caller_limit=3000000;assert(!event_work(&radio)&&radio.event_until==3000000);
    ready=1;unsigned claims=certificates;assert(event_work(&radio)==1&&certificates==claims);ready=0;
    host_advance_us(123);radio.event_caller_limit=120;
    assert(event_work(&radio)==1&&event_work(&radio)==-1); /* One pass for matured companion deadline. */
    radio.event_caller_limit=200;assert(!event_work(&radio)&&radio.event_until==200);
    host_advance_us(77);assert(event_work(&radio)==1);
    radio.event_caller_limit=0;radio.session.deadline=5000000;radio.session.config.renew_margin_us=0;
    radio.session.transport.deadline=199;assert(event_work(&radio)==1); /* Provider deadline matured after the service pass. */
    radio.session.transport.deadline=4000000;radio.session.transport.supplicant=&radio.session.supplicant;
    radio.session.supplicant.state=AIC8800_SUPPLICANT_NEW;radio.session.supplicant.sae=(void *)1;
    radio.session.supplicant.sae_accepted=1;radio.session.supplicant.sae_deadline=199;
    assert(!event_work(&radio)&&radio.event_until==4000000); /* Completed SAE has no active timer. */
    radio.session.supplicant.sae_accepted=0;radio.session.supplicant.sae_deadline=300;
    assert(!event_work(&radio)&&radio.event_until==300);
    radio.session.supplicant.sae=NULL;assert(!event_work(&radio)&&radio.event_until==4000000);
    /* A matured timer is work, not a refusal: -1 here parked the owner silently (runs 3d0af815 to 49022362). */
    radio.session.transport.deadline=host_time_us()+123;late=1;assert(event_work(&radio)==1);late=0;
    radio.session.transport.deadline=4000000;
    /* An in-flight CE TRNG refill uses INTID 200: event_work must bound until to the 2 s CE deadline
     * (with zero 50 us polling cadence), return 1 immediately when ready, and propagate faults. */
    radio.config.associate=1;ce_prepare_ret=0;ce_deadline=host_time_us()+2000000;
    assert(!event_work(&radio)&&radio.event_until==ce_deadline);
    ce_prepare_ret=1;assert(event_work(&radio)==1);
    ce_prepare_ret=-1;assert(event_work(&radio)==-1);
    ce_prepare_ret=0;ce_deadline=0;radio.config.associate=0;
    /* Standalone entropy_only stage waiting on CE INTID 200 skips the 50 us UNPREPARED cadence. */
    radio.config.entropy_only=1;radio.platform.host.state=SUNXI_SDIO_UNPREPARED;
    ce_waiting=1;ce_deadline=host_time_us()+2000000;
    assert(!event_work(&radio)&&radio.event_until==ce_deadline);
    ce_waiting=0;ce_deadline=0;radio.config.entropy_only=0;radio.platform.host.state=SUNXI_SDIO_READY;
    /* During link-loss recovery the owner must still wake for the operation deadline and recovery step deadline. */
    radio.stage=CONNECTING;radio.recover=1;radio.config.address=1;
    radio.operation_deadline=2500000;radio.recover_step_deadline=3000000;
    assert(!event_work(&radio)&&radio.event_until==2500000);
    radio.recover_step_deadline=1500000;
    assert(!event_work(&radio)&&radio.event_until==1500000);
    radio.stage=ONLINE;radio.recover=0;radio.config.address=0;radio.operation_deadline=0;radio.recover_step_deadline=0;
    radio.session.transport.state=AIC8800_TRANSPORT_START_CONFIRMED;
    assert(!aic8800_transport_event_deadline(&radio.session.transport,host_time_us()));
    radio.session.transport.initialized=0;radio.platform.host.state=SUNXI_SDIO_UNPREPARED;
    radio.platform.stage=RSTAGE_SUPPLY_WAIT;radio.platform.wait_since=0;
    assert(!event_work(&radio)&&radio.event_until==10001);
    radio.platform.stage=RSTAGE_MODULE_SETTLE;assert(!event_work(&radio)&&radio.event_until==50001);
    /* Orderly stop: idle host at RSTAGE_READY and any non-quiescing shutdown stage (including stopped host)
     * take the 50 us non-IRQ cadence without calling a733_radio_events_prepare; draining an active transfer
     * in stop_phase 0 and quiescing in RSTAGE_SHUTDOWN_CONTROLLER_WAIT still prepare controller events. */
    radio.stage=SCANNED;radio.platform.stop_requested=1;radio.platform.stop_deadline=4000000;radio.platform.deadline=4000000;
    radio.platform.stage=RSTAGE_READY;radio.platform.host.state=SUNXI_SDIO_READY;
    unsigned before_prep=prepares;
    assert(!event_work(&radio)&&radio.event_until==host_time_us()+50&&prepares==before_prep);
    radio.platform.stage=RSTAGE_SHUTDOWN_PM1;radio.platform.host.state=SUNXI_SDIO_FAULT;
    assert(!event_work(&radio)&&radio.event_until==host_time_us()+50&&prepares==before_prep);
    radio.platform.stage=RSTAGE_READY;radio.platform.host.state=SUNXI_SDIO_ACTIVE;
    assert(!event_work(&radio)&&prepares==before_prep+1);
    radio.platform.stage=RSTAGE_SHUTDOWN_CONTROLLER_WAIT;radio.platform.host.state=SUNXI_SDIO_QUIESCING;
    assert(!event_work(&radio)&&prepares==before_prep+2);
    puts("PASS radio planner keeps ready work live and combines exact source deadlines");
}
int main(void){host_rtos_run(owner,NULL,4,6000000);}
