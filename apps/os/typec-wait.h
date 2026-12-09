/* The Type-C provider and GPIO power owners' waits (docs/designs/remaining-owner-waits.md, "Type-C and GPIO power").
 *
 * Both owners sleep until one of their events:
 * - the FUSB302 interrupt. INT_N is PL9, an EINT at level low (vendor sun60i-a733-orangepi-zero3w.dts, fusb302 node);
 *   bank L raises one level line, r_pio GIC SPI 198 (INTID 230, vendor sun60iw2p1.dtsi). The handler only masks the
 *   line in the distributor and notifies both owners. The provider asks for the interrupt (wait_irq) while it waits
 *   for a toggle result in LOOK and while it monitors an attachment; before such a wait it clears the pin's pending
 *   bit and rearms the line. A level still low latches the pin again at once, so the rearm delivers it.
 * - a notification from the other owner: a VBUS command and GPIO readiness from the provider, a VBUS answer from the
 *   power task (platform/a733/typec_native.c); PMIC readiness, once, before the provider starts; a stop request
 *   (apps/os/client.c).
 * - a deadline: the provider's wait_until (drivers/usb/a733_typec.c) and the power task's next lease expiry
 *   (a733_typec_native_power_next), each capped at the service deadline, where the loop revokes the provider.
 *
 * The USB2 host task waits in its ATTACH phase for the provider's first publication (a733_usb2_host_deadline): the
 * provider notifies it once when that publication appears and once when the provider is revoked
 * (typec_host_notify).
 *
 * Neither owner pauses while a CPU return is requested and its deadline D is not yet published, as the host task does:
 * with VBUS on they monitor an energized output, and the provider's publication and the power task's lease last only
 * A733_TYPEC_FRESH_US (10 ms), shorter than the supervisor's 20 ms cadence that publishes D. A pause that long left the
 * publication stale, and the host's next liveness check revoked the attachment (entry 1796803745350026415-8c79fed7).
 * Their own operations carry their own deadlines; the USB quiesce stops them in order once D is published.
 *
 * The owners and the handler run on core 0 (the route in tools/sunstone-manifest.py and the board task affinity in
 * apps/os/main.patch), so when an owner runs the handler has returned; the kernel critical section orders the
 * handler's mask against the provider's rearm. Include once, from apps/os/main.patch, after the board state. */
#ifndef SUNSTONE_OS_TYPEC_WAIT_H
#define SUNSTONE_OS_TYPEC_WAIT_H
#include "gicv3_spi.h"
#include "sunstone_deadline.h"

/* GICD_CTLR.RWP after the handler's disable: the distributor finishes in bus cycles. A rearm still deferred after
 * TYPEC_REARM_LIMIT_US means a stalled distributor; the provider then revokes, and the power task drops VBUS. */
#define TYPEC_REARM_RETRY_US 10u
#define TYPEC_REARM_LIMIT_US 1000u
/* The pin-manager operation bound, as for the provider's own PL9 read. */
#define TYPEC_PIN_US 1000u

static const struct gicv3_spi typec_line={0x03400000,230};
static struct {
    unsigned masked,fault; /* kernel critical section; the route installer leaves the line masked */
    uint64_t deferred_since;
    unsigned precise[2]; /* BOARD_SERVICE_TYPEC, BOARD_SERVICE_POWER: registered, and every wait so far certified */
} typec_wait={.masked=1};

static uint64_t typec_now_us(void){return a733_smp_counter()/24;}
#ifdef SUNSTONE_A733_USB_FAILURE_TEST
/* Where the provider task last was (1 entered its wait, 2 yielding with no wait, 3 sleeping in typec_owner_wait, 4 back
 * from the wait) and when, for a733_typec's observation_revoke record: where in bits 27:24, the milliseconds since in
 * bits 23:18 (saturating at 63); and the return's state: the USB failure checkpoints in bits 11:8 (8 a device mounted),
 * a return requested (closing) in bit 12, its deadline published in bit 13, a failure claimed in bit 14. */
static volatile unsigned typec_where;
static volatile uint64_t typec_where_at;
#define TYPEC_WHERE(v) (typec_where_at=a733_smp_counter()/24,typec_where=(v))
uint32_t a733_typec_diagnostic(void)
{
    const uint64_t since=(a733_smp_counter()/24-typec_where_at)/1000;
    extern unsigned os_usb_failure_state(void);extern int os_cpu_return_failing(void);
    return (typec_where&15u)<<24|(uint32_t)(since>63?63:since)<<18|(os_usb_failure_state()&15u)<<8|
        !!os_cpu_return_requested()<<12|!!os_cpu_return_deadline_us()<<13|!!os_cpu_return_failing()<<14;
}
#include "owner-wakes.h"
#define TYPEC_COUNT_WAKE(service) atomic_fetch_add_explicit((service)==BOARD_SERVICE_TYPEC?&os_usb_owner_wakes.typec:\
    &os_usb_owner_wakes.power,1,memory_order_relaxed)
#else
#define TYPEC_WHERE(v) ((void)0)
#define TYPEC_COUNT_WAKE(service) ((void)0)
#endif
/* The provider task is the only writer of its publication, so it reads it here without the publication lock. */
static void typec_host_notify(void)
{
    static unsigned told;
    const struct a733_typec *s=&board.typec.provider;
    const unsigned now=(s->published.provider?1u:0u)|(atomic_load_explicit(&s->revoked,memory_order_acquire)?2u:0u);
    if(now&~told){told|=now;if(board.handles[4])xTaskNotifyGive(board.handles[4]);}
}
void os_typec_irq(void)
{
    UBaseType_t saved=taskENTER_CRITICAL_FROM_ISR();
    typec_wait.masked=1;
    if(!gicv3_spi_mask(&typec_line))typec_wait.fault=1;
    BaseType_t woken=pdFALSE;
    if(board.handles[2])vTaskNotifyGiveFromISR(board.handles[2],&woken);
    if(board.handles[3])vTaskNotifyGiveFromISR(board.handles[3],&woken);
    taskEXIT_CRITICAL_FROM_ISR(saved);
    portYIELD_FROM_ISR(woken);
}
/* A stopping provider leaves the line masked, so a level it no longer serves cannot interrupt core 0 again. */
static void typec_irq_retire(void)
{
    taskENTER_CRITICAL();typec_wait.masked=1;(void)gicv3_spi_mask(&typec_line);taskEXIT_CRITICAL();
}
/* Each owner registers its deadline slot before its first wait. An owner that cannot, or whose certificate or wait
 * fails, revokes the provider, so the power task drives PL8 low, and then polls each tick. */
static void typec_owner_bind(unsigned service)
{
    if(board_service_deadline_register(service))typec_wait.precise[service-BOARD_SERVICE_TYPEC]=1;
    else a733_typec_revoke(&board.typec.provider);
}
/* Sleep until `until` or a notification. The certificate tells the supervisor the owner is blocked, not stalled,
 * until the session's end; after it only a stop request follows. */
static void typec_owner_wait(unsigned service,uint64_t until)
{
    unsigned *precise=&typec_wait.precise[service-BOARD_SERVICE_TYPEC];
    TYPEC_COUNT_WAKE(service);
    if(!*precise){vTaskDelay(1);return;}
    const uint64_t now=typec_now_us(),revoke=service_deadline(),limit=board.session.deadline_us;
    if(now>=limit){(void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);return;}
    if(now<revoke&&until>revoke)until=revoke;
    if(until>limit)until=limit;
    if(until<=now)return;
    if(service==BOARD_SERVICE_TYPEC)TYPEC_WHERE(3);
    if(!board_service_blocked_until(service,limit)||sunstone_deadline_wait_until(until)==SUNSTONE_DEADLINE_ERROR){
        *precise=0;a733_typec_revoke(&board.typec.provider);
    }
}
/* Before a wait with wait_irq: clear PL9's pending bit, then rearm the line. 1 armed, 0 deferred, -1 fault. */
static int typec_irq_arm(void)
{
    const int pin=a733_typec_native_irq_arm(&board.typec,typec_now_us()+TYPEC_PIN_US);
    if(pin!=1)return pin;
    int r=1;
    taskENTER_CRITICAL();
    if(typec_wait.fault)r=-1;
    else if(typec_wait.masked){r=gicv3_spi_rearm(&typec_line);if(r==1)typec_wait.masked=0;else if(r<0)typec_wait.fault=1;}
    taskEXIT_CRITICAL();
    return r;
}
/* The provider's wait after a poll. Before it starts, it waits for the PMIC owner's readiness notification. */
static void typec_provider_wait(int started)
{
    const struct a733_typec *s=&board.typec.provider;
    TYPEC_WHERE(1);typec_host_notify();
    uint64_t until=started?s->wait_until:UINT64_MAX;
    if(!until){TYPEC_COUNT_WAKE(BOARD_SERVICE_TYPEC);TYPEC_WHERE(2);taskYIELD();TYPEC_WHERE(4);return;}
    if(started&&s->wait_irq){
        const int r=typec_irq_arm();
        const uint64_t now=typec_now_us();
        if(r<0||(!r&&typec_wait.deferred_since&&now-typec_wait.deferred_since>=TYPEC_REARM_LIMIT_US)){
            a733_typec_revoke(&board.typec.provider);return;
        }
        if(r)typec_wait.deferred_since=0;
        else{
            if(!typec_wait.deferred_since)typec_wait.deferred_since=now;
            if(until>now+TYPEC_REARM_RETRY_US)until=now+TYPEC_REARM_RETRY_US;
        }
    }
    typec_owner_wait(BOARD_SERVICE_TYPEC,until);
    TYPEC_WHERE(4);
}
#endif
