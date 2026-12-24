/* The Type-C provider and GPIO power owners' waits (docs/designs/remaining-owner-waits.md, "Type-C and GPIO power").
 *
 * Both owners sleep until one of their events:
 * - the FUSB302 interrupt. INT_N is PL9, an EINT at level low (vendor sun60i-a733-orangepi-zero3w.dts, fusb302 node);
 *   bank L raises one level line, r_pio GIC SPI 198 (INTID 230, vendor sun60iw2p1.dtsi). The handler only masks the
 *   line in the distributor and notifies the provider, which turns VBUS off when the sink left. The provider asks for the interrupt (wait_irq) while it waits
 *   for a toggle result in LOOK and while it monitors an attachment; before such a wait it clears the pin's pending
 *   bit and rearms the line. A level still low latches the pin again at once, so the rearm delivers it.
 * - a notification from the other owner: a VBUS command and GPIO readiness from the provider, a VBUS answer from the
 *   power task (platform/a733/typec_native.c); PMIC readiness, once, before the provider starts; a stop request
 *   (apps/os/client.c).
 * - a deadline: the provider's wait_until (drivers/usb/a733_typec.c) and the power task's next lease expiry
 *   (a733_typec_native_power_next).
 *
 * The USB2 host task waits in its ATTACH phase for the provider's first publication (a733_usb2_host_deadline): the
 * provider notifies it when a publication appears and when the provider is revoked
 * (typec_host_notify).
 *
 * Neither owner pauses while a CPU return is requested and its deadline D is not yet published, as the host task does:
 * with VBUS on they monitor an energized output, and the provider's publication and the power task's lease last only
 * A733_TYPEC_FRESH_US (10 ms), shorter than the supervisor's 20 ms cadence that publishes D. A pause that long left the
 * publication stale, and the host's next liveness check revoked the attachment (entry 1796803745350026415-8c79fed7).
 * Their own operations carry their own deadlines; the USB quiesce stops them in order once D is published.
 *
 * The owners and the handler run on core 0 (the route in apps/os/image-tables.c and the board task affinity in
 * apps/os/main.c), so when an owner runs the handler has returned; the kernel critical section orders the
 * handler's mask against the provider's rearm. Include once, from apps/os/main.c, after the board state. */
#ifndef SUNSTONE_OS_TYPEC_WAIT_H
#define SUNSTONE_OS_TYPEC_WAIT_H
#include "gicv3_spi.h"
#include "sunstone_deadline.h"

/* GICD_CTLR.RWP after the handler's disable: the distributor finishes in bus cycles. TYPEC_REARM_READINGS readings in
 * a row that find it pending, each at least TYPEC_REARM_RETRY_US after the last, mean a stalled distributor; the
 * provider then revokes, and the power task drops VBUS. It is a count of readings because the time between two of them
 * includes whatever else core 0 ran. */
#define TYPEC_REARM_RETRY_US 10u
#define TYPEC_REARM_READINGS 100u
/* The pin manager, the clock and rail ledgers and their shared register lock answer busy while another task is inside
 * them, for as long as that task's operation lasts. That says nothing of the distributor: the provider asks again after
 * the interval that its own busy polls take (RETRY_US in drivers/usb/a733_typec.c). */
#define TYPEC_BUSY_RETRY_US 50u
/* The pin-manager operation bound, as for the provider's own PL9 read. */
#define TYPEC_PIN_US 1000u

static const struct gicv3_spi typec_line={0x03400000,230};
static struct {
    unsigned masked,fault; /* kernel critical section; the route installer leaves the line masked */
    unsigned deferred; /* distributor readings in a row that found the disable pending */
    unsigned precise[2]; /* BOARD_SERVICE_TYPEC, BOARD_SERVICE_POWER: registered, and every wait so far certified */
} typec_wait={.masked=1};

static uint64_t typec_now_us(void){return a733_smp_counter()/24;}
/* Where the provider task last was (1 entered its wait, 2 yielding with no wait, 3 sleeping in typec_owner_wait, 4 back
 * from the wait; in its stop loop 5 entered, 6 its pass done and about to sleep a tick or yield, 7 back) and when, in every build: two stores a pass. For a733_typec's
 * observation_revoke record and the USB stop's Type-C wait (apps/os/client.c): where in bits 27:24, the milliseconds
 * since in bits 23:18 (saturating at 63); in the diagnostic build also the return's state: the USB failure checkpoints
 * in bits 11:8 (8 a device mounted), a return requested (closing) in bit 12, its deadline published in bit 13. */
static volatile unsigned typec_where;
static volatile uint64_t typec_where_at;
#define TYPEC_WHERE(v) (typec_where_at=a733_smp_counter()/24,typec_where=(v))
uint32_t a733_typec_diagnostic(void)
{
    const uint64_t since=(a733_smp_counter()/24-typec_where_at)/1000;
    uint32_t state=0;
#ifdef SUNSTONE_A733_USB_FAILURE_TEST
    extern unsigned os_usb_failure_state(void);
    state=(os_usb_failure_state()&15u)<<8|!!os_stop_requested()<<12|!!os_stop_deadline_us()<<13;
#endif
    return (typec_where&15u)<<24|(uint32_t)(since>63?63:since)<<18|state;
}
#ifdef SUNSTONE_A733_USB_FAILURE_TEST
#include "owner-wakes.h"
#define TYPEC_COUNT_WAKE(service) atomic_fetch_add_explicit((service)==BOARD_SERVICE_TYPEC?&os_usb_owner_wakes.typec:\
    &os_usb_owner_wakes.power,1,memory_order_relaxed)
#else
#define TYPEC_COUNT_WAKE(service) ((void)0)
#endif
/* The provider task is the only writer of its publication, so it reads it here without the publication lock. */
static void typec_host_notify(void)
{
    static unsigned told,pd_ma;
    const struct a733_typec *s=&board.typec.provider;
    const unsigned now=(s->published.provider?1u:0u)|(atomic_load_explicit(&s->revoked,memory_order_acquire)?2u:0u);
    if(((now&~told)||s->published.pd_ma!=pd_ma)&&board.handles[BOARD_SLOT_USB2])
        xTaskNotifyGive(board.handles[BOARD_SLOT_USB2]);
    told=now;pd_ma=s->published.pd_ma;
}
void os_typec_irq(void)
{
    UBaseType_t saved=taskENTER_CRITICAL_FROM_ISR();
    typec_wait.masked=1;
    if(!gicv3_spi_mask(&typec_line))typec_wait.fault=1;
    BaseType_t woken=pdFALSE;
    if(board.handles[BOARD_SLOT_TYPEC])vTaskNotifyGiveFromISR(board.handles[BOARD_SLOT_TYPEC],&woken);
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
/* Sleep until `until` or a notification. The certificate tells the supervisor the owner is blocked, not stalled;
 * only a stop request ends the wait otherwise. */
static void typec_owner_wait(unsigned service,uint64_t until)
{
    unsigned *precise=&typec_wait.precise[service-BOARD_SERVICE_TYPEC];
    TYPEC_COUNT_WAKE(service);
    if(!*precise){vTaskDelay(1);return;}
    const uint64_t now=typec_now_us(),limit=OS_NO_DEADLINE_US;
    if(now>=limit){(void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);return;}
    if(until>limit)until=limit;
    if(until<=now)return;
    if(service==BOARD_SERVICE_TYPEC)TYPEC_WHERE(3);
    if(!board_service_blocked_until(service,limit)||sunstone_deadline_wait_until(until)==SUNSTONE_DEADLINE_ERROR){
        *precise=0;a733_typec_revoke(&board.typec.provider);
    }
}
/* Before a wait with wait_irq: clear PL9's pending bit, then rearm the line. 1 armed, -1 fault, 0 not armed yet: ask again
 * after *retry_us. */
static int typec_irq_arm(unsigned *retry_us)
{
    const int pin=a733_typec_native_irq_arm(&board.typec,typec_now_us()+TYPEC_PIN_US);
    if(pin!=1){*retry_us=TYPEC_BUSY_RETRY_US;return pin;}
    int r=1;
    taskENTER_CRITICAL();
    if(typec_wait.fault)r=-1;
    else if(typec_wait.masked){r=gicv3_spi_rearm(&typec_line);if(r==1)typec_wait.masked=0;else if(r<0)typec_wait.fault=1;}
    taskEXIT_CRITICAL();
    if(r)typec_wait.deferred=0;
    else{*retry_us=TYPEC_REARM_RETRY_US;if(++typec_wait.deferred>=TYPEC_REARM_READINGS)r=-1;}
    return r;
}
/* The provider's wait after a poll. Before it starts, it waits for the PMIC owner's readiness notification. */
static void typec_provider_wait(int started)
{
    const struct a733_typec *s=&board.typec.provider;
    TYPEC_WHERE(1);typec_host_notify();
    uint64_t until=started?s->wait_until:UINT64_MAX;
    /* A transfer in flight is polled again without a lease-length sleep (a733_typec_poll), so the stop never finds it
     * parked between bytes. While the controller shifts a byte, or the bus is not yet admitted, polling sooner than
     * one byte's nine SCL periods only spins, and at priority 5 the yield gives core 0 to no one below: at 100 kHz and
     * 400 status reads a second it held a quarter of core 0 (entry 1797289299816978834-a28e27f4). The provider sleeps
     * one byte time instead; a stop's notification still ends the sleep at once. A poll that leaves the next byte to
     * write (SEND) or the result to take (COMPLETE) has work, and runs again at once. */
    if(!until&&started&&typec_wait.precise[0]&&board.typec.rate_hz&&
       (board.typec.bus.state==A733_TWI_WAIT||board.typec.bus.state==A733_TWI_BEGIN))
        until=typec_now_us()+(UINT64_C(9000000)+board.typec.rate_hz-1)/board.typec.rate_hz;
    if(!until){TYPEC_COUNT_WAKE(BOARD_SERVICE_TYPEC);TYPEC_WHERE(2);taskYIELD();TYPEC_WHERE(4);return;}
    if(started&&s->wait_irq){
        unsigned retry_us=0;
        const int r=typec_irq_arm(&retry_us);
        if(r<0){a733_typec_revoke(&board.typec.provider);return;}
        if(!r){const uint64_t again=typec_now_us()+retry_us;if(until>again)until=again;}
    }
    typec_owner_wait(BOARD_SERVICE_TYPEC,until);
    TYPEC_WHERE(4);
}
#endif
