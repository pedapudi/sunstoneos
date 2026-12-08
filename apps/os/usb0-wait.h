/* The USB0 owner's waits (docs/designs/remaining-owner-waits.md, "USB0 device owner").
 *
 * The owner sleeps until one of its events:
 * - the controller interrupt. The MUSB raises one level interrupt, GIC SPI 156 (INTID 188), for every endpoint FIFO
 *   event and the bus reset, suspend, resume and disconnect events (vendor sun60iw2p1.dtsi, udc node). The handler only
 *   masks the line in the distributor and notifies the owner; the owner's next pass reads and clears the controller
 *   status (dcd_int_handler), and the owner rearms the line only after a pass that found nothing to do. An event that
 *   arrives after that pass keeps the level asserted, so the rearm delivers it. The start-of-frame interrupt stays off
 *   (patches/tinyusb-a733-dcd.patch), so a connected idle host raises nothing.
 * - a notification from another owner: the application's reply (ss_host_send), or a USB2 observation that renews the
 *   export lease (os_application_host_observed), both through os_usb0_notify; during startup, the PMIC owner after
 *   each of its service steps.
 * - a deadline: a register hold of the USB0 platform provider during startup, and the session's end.
 *
 * The owner and its handler run on core 0 (the route below and the board task affinity in apps/os/main.patch), so when
 * the owner runs the handler has returned and the kernel has ended the interrupt; the kernel critical section orders
 * the handler's mask against the owner's rearm. Include once, from apps/os/usb0.c, after the service header. */
#ifndef SUNSTONE_OS_USB0_WAIT_H
#define SUNSTONE_OS_USB0_WAIT_H
#include <stdatomic.h>
#include "gicv3_spi.h"
#include "sunstone_deadline.h"

/* After a burst that spent its budget with work still moving, the owner sleeps until this long after the burst began:
 * the 200 us budget per millisecond that the one-tick yield gave same-core work before. */
#define USB0_SHARE_US 1000u
/* A provider health check answers busy while another owner holds the clock, rail or PMIC metadata for one nonblocking
 * call, which publishes no release. The retry is a small multiple of such a call. */
#define USB0_RETRY_US 50u
/* During startup a busy rail ledger or PMIC request slot has no release notification either. Each PMIC service step
 * notifies the owner, so this bound serves only contention while the PMIC owner is idle. */
#define USB0_START_RETRY_US 1000u
/* GICD_CTLR.RWP after the handler's disable: the distributor finishes in bus cycles. A rearm still deferred after
 * USB0_REARM_LIMIT_US means a stalled distributor, which the owner reports. */
#define USB0_REARM_RETRY_US 10u
#define USB0_REARM_LIMIT_US 1000u

static const struct gicv3_spi usb0_line={0x03400000,188};
static struct {
    _Atomic(TaskHandle_t) owner;
    unsigned masked,fault; /* kernel critical section */
    uint64_t deferred_since;
} usb0_irq;

static uint64_t usb0_now_us(void){return a733_smp_counter()/24;}
void os_usb0_irq(void)
{
    UBaseType_t saved=taskENTER_CRITICAL_FROM_ISR();
    TaskHandle_t owner=atomic_load_explicit(&usb0_irq.owner,memory_order_acquire);
    usb0_irq.masked=1;
    if(!gicv3_spi_mask(&usb0_line)||!owner)usb0_irq.fault=1;
    BaseType_t woken=pdFALSE;
    if(owner)vTaskNotifyGiveFromISR(owner,&woken);
    taskEXIT_CRITICAL_FROM_ISR(saved);
    portYIELD_FROM_ISR(woken);
}
void os_usb0_notify(void)
{
    TaskHandle_t owner=atomic_load_explicit(&usb0_irq.owner,memory_order_acquire);
    if(owner)xTaskNotifyGive(owner);
}
/* Set while the owner's output waits on the export lease. The owner sets it before it reads the lease and the
 * publisher reads it after renewing the lease, both sequentially consistent, so one of them sees the other. */
static atomic_uint usb0_lease_wait;
void os_usb0_lease_renewed(void){if(atomic_load(&usb0_lease_wait))os_usb0_notify();}
static int usb0_export_live(void)
{
    atomic_store(&usb0_lease_wait,1);
    const int live=os_application_export_live();
    if(live)atomic_store(&usb0_lease_wait,0);
    return live;
}
/* The owner registers its deadline slot and service certificate before its first wait. The line stays masked, as the
 * route installer left it, until the first idle wait after the device stack starts. */
static int usb0_wait_bind(void)
{
    taskENTER_CRITICAL();usb0_irq.masked=1;taskEXIT_CRITICAL();
    if(!board_service_deadline_register(BOARD_SERVICE_USB0))return 0;
    atomic_store_explicit(&usb0_irq.owner,xTaskGetCurrentTaskHandle(),memory_order_release);
    return 1;
}
/* A stopped owner leaves the line masked, so a level it no longer serves cannot interrupt core 0 again. */
static void usb0_wait_retire(void)
{
    taskENTER_CRITICAL();usb0_irq.masked=1;(void)gicv3_spi_mask(&usb0_line);taskEXIT_CRITICAL();
}
/* Sleep until `until` or a notification. The certificate tells the supervisor the owner is blocked, not stalled, until
 * the session's end; every wake rechecks liveness in the next pass. */
static void usb0_wait_until(uint64_t until)
{
    const uint64_t limit=board.session.deadline_us;
    if(until>limit)until=limit;
    if(!board_service_blocked_until(BOARD_SERVICE_USB0,limit))USB0_STOP(USB0_STOP_WAIT,1);
    if(sunstone_deadline_wait_until(until)==SUNSTONE_DEADLINE_ERROR)USB0_STOP(USB0_STOP_WAIT,2);
}
static void usb0_wait_service(int busy,uint64_t start)
{
    if(busy){
        /* The line stays masked: the next burst reads the controller anyway. */
        const uint64_t until=start/24+USB0_SHARE_US;
        if(usb0_now_us()<until)usb0_wait_until(until);
        return;
    }
    int r=1;
    taskENTER_CRITICAL();
    if(usb0_irq.fault)r=-1;
    else if(usb0_irq.masked){r=gicv3_spi_rearm(&usb0_line);if(r==1)usb0_irq.masked=0;else if(r<0)usb0_irq.fault=1;}
    taskEXIT_CRITICAL();
    if(r<0)USB0_STOP(USB0_STOP_IRQ,r);
    const uint64_t now=usb0_now_us();
    if(r==0){
        if(!usb0_irq.deferred_since)usb0_irq.deferred_since=now;
        else if(now-usb0_irq.deferred_since>=USB0_REARM_LIMIT_US)USB0_STOP(USB0_STOP_IRQ,0);
        usb0_wait_until(now+USB0_REARM_RETRY_US);return;
    }
    usb0_irq.deferred_since=0;
    usb0_wait_until(board.session.deadline_us);
}
static void usb0_wait_start(void)
{
    const uint64_t now=usb0_now_us(),hold=providers.shared.usb.wait_until;
    usb0_wait_until(hold>now&&hold<now+USB0_START_RETRY_US?hold:now+USB0_START_RETRY_US);
}
static void usb0_wait_retry(void){usb0_wait_until(usb0_now_us()+USB0_RETRY_US);}
#endif
