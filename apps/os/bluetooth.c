/* Bluetooth controller service, linked into every radio station image and started when the session grants the bluetooth
 * device, which needs the radio device (docs/designs/bluetooth-bringup.md). The AIC8800D80's
 * Bluetooth controller is reached over UART1 with H4 framing at 1,500,000 baud and RTS/CTS; the radio's SDIO firmware
 * load already configured it (drivers/net/aic8800_firmware.c, mode record). The module has one owner, the radio owner
 * task: this service runs on that task as the module's second client, through os_bluetooth_poll and
 * os_bluetooth_next_deadline, which the patched main.c calls on every pass of the owner loop.
 *
 * Once the radio session reports its firmware started with the Bluetooth patch applied, the service takes the UART1
 * clock lease, the pins PG6..PG9 (UART1, function 2), PM3 (host wakes Bluetooth, output) and PM4 (Bluetooth wakes host,
 * input), brings UART1 out of reset at 8N1 with automatic RTS/CTS and empties its FIFOs, as hciattach does before its
 * first command. PM3 is held low for 20 ms and then high, as the vendor's sleep driver starts (aic8800_btlpm.c:600-606),
 * and stays high while the port is open. The existing H4 transport and HCI worker (drivers/bluetooth) then run in their
 * interrupt mode: INTID 35 masks itself and notifies the radio owner, the owner steps the worker until it stops making
 * progress and rearms the line. Nothing polls: the owner's wait includes the PM3 gap and the HCI command deadline.
 *
 * The worker sends Reset and five identification reads; the service then sets the event mask and reads the LE buffers
 * (drivers/bluetooth/bt_le.c), and publishes the result to the application through ss_bluetooth_status. Discovery
 * (ss_bluetooth_scan) then runs on the same owner: an inquiry or a passive LE scan whose responses go to the application
 * one report at a time (ss_bluetooth_report) through a single-producer ring. A full ring leaves the next event in the H4
 * record pool; once the pool is full the UART stops reading and automatic RTS holds the controller, so no response is
 * dropped. One LE link in the central role (ss_bluetooth_connect) carries ATT: the application is the ATT client, one
 * request at a time, and the service answers the peer's ATT requests, LE signalling and pairing requests. On return the service closes before the radio shuts the module down (os_bluetooth_closed, which
 * apps/os/radio.c waits for): the line masked, the FIFOs drained, UART1 in reset and gated, PM3 low, the pins and the
 * clock returned. A failure closes the port the same way and reports the first failed step. */
#include "os.h"
#include "application.h"
#include "quiesce.h"
#include "../board/application.h"
#include "a733_uart.h"
#include "a733_uart_bus.h"
#include "a733_clock_reference.h"
#include "a733_platform_locks.h"
#include "a733_mmio.h"
#include "a733_pins.h"
#include "gicv3_spi.h"
#include "bt_hci.h"
#include "bt_le.h"
#include "bt_unique.h"
#include "sunstone_crumb.h"
#include "sunstone_deadline.h"
#include <stdatomic.h>
#include <string.h>

#define GICD UINT32_C(0x03400000)
#define CCU UINT32_C(0x02002000)
#define OSC UINT32_C(0x07090160)
#define PORT 1u
#define CLOCK_HZ 24000000u
/* aic_bsp_driver.h:415 (AICBT_UART_BAUD_1_5M); 24 MHz / 16 with divisor 1, so the rate is exact. */
#define BAUD 1500000u
#define OWNER UINT64_C(0x4254554152543100)   /* "BTUART1" */
#define CALL_US 20000u                       /* one driver call under the critical section */
#define SETTLE_US 50000u                     /* open and close steps that settle in microseconds */
#define LSR_TEMT 0x40u
/* The vendor's sleep driver holds BT_WAKE deasserted for 20 ms before asserting it (aic8800_btlpm.c:600-606). */
#define WAKE_GAP_US 20000u
/* Linux's HCI_CMD_TIMEOUT (2 s) for each command and partial frame, and HCI_INIT_TIMEOUT (10 s) for the whole
 * identification (include/net/bluetooth/hci.h:442-443 of the pinned source). */
#define COMMAND_US 2000000u
#define IDENTIFY_US 10000000u
#define PM3 3u
#define PM4 4u

/* Discovery (docs/designs/bluetooth-bringup.md, stage 2). The event mask is the specification's default (bits 0 to 44)
 * with LE Meta (bit 61) added, which LE advertising reports need; Linux sets the same bit. Inquiry uses the General
 * Inquiry Access Code 0x9e8b33 and inquiry mode 1 (results with RSSI). The LE scan interval and window are Linux's
 * DISCOV_LE_SCAN_INT and DISCOV_LE_SCAN_WIN (0x0012, 11.25 ms; include/net/bluetooth/hci_core.h:2484-2485), chosen
 * there for the LE General Discovery Procedure: equal values scan continuously. */
/* Linux's HCI_DISCONN_TIMEOUT (2 s, include/net/bluetooth/hci.h): how long a close waits for the link's Disconnection
 * Complete before it closes the port anyway. */
#define DISCONNECT_US 2000000u
/* The ATT transaction timeout (Core 5.4 Vol 3 Part F 3.3.3): a request without its response by then ends ATT on the
 * link, which is then disconnected. */
#define ATT_TIMEOUT_US 30000000u
#define INQUIRY_UNIT_US 1280000u
#define INQUIRY_UNITS_MAX 0x30u
#define LE_SCAN_SLOTS 0x0012u
/* Reports between the owner and the application. It only buffers: when it is full the next event waits in the H4 pool
 * and the controller in flow control. */
#define REPORTS 64u

/* The first failed step, in ss_bluetooth_status.fault. */
enum fault { F_NONE, F_RADIO, F_PARENT, F_CLOCK, F_GATE, F_PINS, F_RESET, F_BEGIN, F_FLUSH, F_WAKE, F_HCI_INIT, F_IRQ_ENABLE,
    F_GIC, F_HCI, F_DEADLINE, F_RELEASE, F_CLOSE_GIC, F_CLOSE_LINE, F_CLOSE_GATE, F_CLOSE_PINS, F_CLOSE_CLOCK, F_SETUP,
    F_LINK };
/* CONFIGURING: identified; the event mask and the LE buffers follow. CLOSING: the link is disconnecting before the port
 * closes. */
enum phase { WAITING, WAKE_LOW, IDENTIFYING, CONFIGURING, OPEN, CLOSING, CLOSED, RETAINED };
/* How far an open got, and so how far a close must go back. */
enum stage { S_NONE, S_CLOCK, S_PINS, S_GATE, S_RESET, S_UART, S_IRQ };

static struct {
    enum phase phase;
    enum stage stage;
    struct a733_uart uart;
    struct a733_clock_token clock;
    struct a733_pin_lease_banked pins;
    struct a733_pin_request_banked requests[6];
    struct gicv3_spi gic;
    struct bt_hci hci;
    struct bt_h4_binding binding;
    struct bt_h4_storage slots[4];
    uint8_t packets[4][1024];
    uint64_t wake_at, identify_by, close_by;
    /* Set Event Mask during CONFIGURING: 0 to send, 1 sent, 2 done. */
    unsigned mask_step;
    uint64_t mask_tag;
    uint32_t inherited_parent;
    atomic_uint pending, masked, live, closed, close_wanted;
    _Atomic uint32_t state;
    struct ss_bluetooth_status status;
} bt={.gic={GICD,35}};

/* The first failed discovery step, in ss_bluetooth_status.scan_fault. */
enum scan_fault { SF_NONE, SF_REQUEST, SF_REFUSED, SF_MALFORMED, SF_INQUIRY, SF_TIMEOUT, SF_CLOSED };
enum scan_step { SC_NONE, SC_MODE, SC_INQUIRY, SC_INQUIRING, SC_LE_PARAMS, SC_LE_ENABLE, SC_LE_SCANNING, SC_LE_DISABLE };
static struct {
    /* Owner only. */
    enum scan_step step;
    unsigned kind, awaiting;
    uint16_t op;
    uint64_t tag, end, duration_us;
    /* Owner writes head, the application tail. */
    struct ss_bluetooth_report ring[REPORTS];
    atomic_uint head, tail, blocked;
    /* The application's request, taken by the owner. */
    atomic_uint request_kind;
    _Atomic uint32_t request_ms, kind_requested, state, fault, status, reports;
    /* Application only: the duplicate filter of a scan started with ss_bluetooth_scan_unique, applied as the
     * application takes reports, and its counts of reports dropped as duplicates and delivered unfiltered. */
    struct bt_unique unique;
    unsigned unique_on;
    _Atomic uint32_t repeats, unfiltered;
} scan;

/* The LE link and its ATT client exchange. att_state: the application writes the request and sets REQUESTED; the owner
 * sends it (SENT), then stores the response (ANSWERED) or fails it (FAILED); the application's take returns it to
 * NONE. */
enum att_state { ATT_NONE, ATT_REQUESTED, ATT_SENT, ATT_ANSWERED, ATT_FAILED };
static struct {
    struct bt_le le;
    /* Owner only. */
    unsigned started;
    uint64_t att_by;
    /* The application's requests, taken by the owner. */
    atomic_uint connect_wanted, disconnect_wanted;
    uint8_t connect_type, connect_address[6];
    _Atomic uint32_t connect_ms, state, att_state;
    uint8_t request[BT_LE_MTU], response[BT_LE_MTU];
    _Atomic uint32_t request_length, response_length;
    uint32_t att_dropped;  /* responses with no matching request */
} link;

static uint64_t now_us(void){return sunstone_deadline_now_us();}
static uint64_t lease_now(void)
{
    uint64_t t=0;
    return a733_counter_clock_now(&providers.shared.counter,&t)==1?t:0;
}
static uint32_t rd(uintptr_t a){return a733_mmio_read32_dsb_sy_both(a);}
static void wr(uintptr_t a,uint32_t v){a733_mmio_write32_dsb_sy_both(a,v);}
static int uart_read(void *c,uintptr_t a,uint32_t *v){(void)c;*v=rd(a);return 1;}
static int uart_write(void *c,uintptr_t a,uint32_t v){(void)c;wr(a,v);return 1;}
static int uart_now(void *c,uint64_t *t){(void)c;*t=now_us();return 1;}
static const struct a733_uart_ops uart_ops={uart_read,uart_write,uart_now};
/* The image selects the service; the session's radio grant starts it. */
static int granted(void){const struct os_session *s=os_session_admitted();
    return s&&(s->granted&OS_GRANT_RADIO)&&(os_session_devices()&SS_DEVICE_BLUETOOTH);}
static int lock(uint64_t deadline)
{return a733_platform_lock_enter(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK,deadline)==1;}
static void unlock(void){a733_platform_lock_leave(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK);}
static int update(uintptr_t a,uint32_t mask,uint32_t value)
{
    wr(a,(rd(a)&~mask)|(value&mask));
    return (rd(a)&mask)==(value&mask);
}
/* Controller bits that settle within microseconds and raise no interrupt: short sleeps on the precise timer. The radio
 * owner's wait takes notification index 0, which also carries the radio's own wake hints, so a hint that ends one of
 * these sleeps is given back to the task for its next wait. */
static void delay_us(uint64_t d)
{
    const uint64_t until=now_us()+d;
    int notified=0;
    while(now_us()<until)notified|=sunstone_deadline_wait_until(until)==SUNSTONE_DEADLINE_NOTIFIED;
    if(notified)xTaskNotifyGive(xTaskGetCurrentTaskHandle());
}
static int settle(int (*condition)(void),uint64_t deadline)
{
    while(!condition()){if(now_us()>=deadline)return 0;delay_us(20);}
    return 1;
}
static int configured(void)
{
    if(a733_uart_poll(&bt.uart)<0||bt.uart.state==A733_UART_FAULT)return 1;
    return bt.uart.state==A733_UART_READY;
}
static int line_idle(void)
{
    uint32_t lsr=0;
    if(a733_uart_line_status(&bt.uart,now_us()+CALL_US,&lsr)!=A733_UART_READY)return 1;
    return (lsr&LSR_TEMT)!=0;
}
static int drained(void)
{
    const int s=a733_uart_poll(&bt.uart);
    return s==A733_UART_DRAINED||s==A733_UART_FAULT||s<0;
}
static int gic_masked(void)
{
    int r=gicv3_spi_mask(&bt.gic);
    for(unsigned tries=0;r==1&&tries<200;++tries){
        r=gicv3_spi_masked(&bt.gic);
        if(r==1)break;
        if(r==0)delay_us(10);
    }
    return r==1;
}
static void publish(uint32_t state)
{
    atomic_store_explicit(&bt.state,state,memory_order_release);
    os_application_wake_main();
}
static void note(enum fault f,uint32_t detail)
{
    if(!bt.status.fault){bt.status.fault=f;bt.status.fault_detail=detail;}
}

/* --- the module ---------------------------------------------------------------------------------------------------- */
extern struct board_radio *os_board_radio(void);
/* The radio is healthy and its firmware has started with the Bluetooth patch applied. */
static int module_ready(void)
{
    struct board_radio *r=os_board_radio();
    return r&&!atomic_load_explicit(&r->failed,memory_order_acquire)&&!r->platform.fault&&!r->session.fault&&
        r->session.firmware.state==AIC8800_FW_START_CONFIRMED&&r->session.firmware.bt_patch_applied;
}
/* H4's binding check, before every transport step: the module still runs and the port is still this lifetime's. */
static int binding_current(void *context,uint64_t firmware,uint64_t uart)
{
    (void)context;
    return firmware==1&&uart==bt.clock.id&&atomic_load_explicit(&bt.live,memory_order_acquire)&&module_ready();
}

/* --- close -------------------------------------------------------------------------------------------------------- */
/* Back to the leases from stage: the line masked, the FIFOs empty and the line idle, the controller reset and gated, PM3
 * low, the pins and the clock returned. A step that fails retains the port with its resources (RETAINED). */
static void teardown(void)
{
    const uint64_t limit=lease_now()+SETTLE_US,wall=now_us()+SETTLE_US;
    struct a733_uart *u=&bt.uart;
    atomic_store_explicit(&bt.live,0,memory_order_release);
    if(bt.stage>=S_IRQ&&!gic_masked()){note(F_CLOSE_GIC,0);bt.phase=RETAINED;return;}
    atomic_store_explicit(&bt.masked,1,memory_order_release);
    if(bt.stage>=S_UART&&u->state==A733_UART_READY){
        int s;
        taskENTER_CRITICAL();
        s=a733_uart_tx_irq(u,0,now_us()+CALL_US);
        if(s==A733_UART_READY)s=a733_uart_flush(u,now_us()+CALL_US);
        taskEXIT_CRITICAL();
        if(s!=A733_UART_READY||!settle(line_idle,wall)){note(F_CLOSE_LINE,(uint32_t)s);bt.phase=RETAINED;return;}
        taskENTER_CRITICAL();
        s=a733_uart_flush(u,now_us()+CALL_US);
        if(s==A733_UART_READY)s=a733_uart_drain(u,now_us()+CALL_US);
        taskEXIT_CRITICAL();
        if(s<0||s==A733_UART_FAULT||(s==A733_UART_DRAINING&&!settle(drained,wall))||u->state!=A733_UART_DRAINED)
            {note(F_CLOSE_LINE,0x100u|(uint32_t)u->state);bt.phase=RETAINED;return;}
    }
    const struct a733_uart_port_data *d=a733_uart_port_data(PORT);
    if(bt.stage>=S_GATE){
        if(!lock(limit)){note(F_CLOSE_GATE,1);bt.phase=RETAINED;return;}
        int ok=update(d->bgr,d->reset,0);
        unlock();
        if(ok){delay_us(10);ok=lock(limit);if(ok){ok=update(d->bgr,d->gate|d->reset,0);unlock();}}
        if(!ok){note(F_CLOSE_GATE,2);bt.phase=RETAINED;return;}
    }
    if(bt.stage>=S_PINS){
        enum a733_pins_result r=a733_pins_write_outputs(&providers.shared.pins,&bt.pins,A733_PIN_M,1u<<PM3,0,limit);
        if(r==A733_PINS_OK)r=a733_pins_release_banked(&providers.shared.pins,&bt.pins,1,limit);
        if(r!=A733_PINS_OK){note(F_CLOSE_PINS,(uint32_t)r);bt.phase=RETAINED;return;}
    }
    if(bt.stage>=S_CLOCK){
        if(a733_clock_release(&providers.shared.clocks,&bt.clock,limit)!=A733_CLOCK_OK){note(F_CLOSE_CLOCK,0);bt.phase=RETAINED;return;}
    }
    bt.stage=S_NONE;bt.phase=CLOSED;
}
static void scan_finish(uint32_t state,enum scan_fault f,uint32_t status);
static void att_fail(void);
static void fail(enum fault f,uint32_t detail)
{
    note(f,detail);
    teardown();
    const uint32_t l=atomic_load_explicit(&link.state,memory_order_acquire);
    if(l==SS_BLUETOOTH_LINK_CONNECTING||l==SS_BLUETOOTH_LINK_CONNECTED||l==SS_BLUETOOTH_LINK_CLOSING){
        att_fail();atomic_store_explicit(&link.state,SS_BLUETOOTH_LINK_FAILED,memory_order_release);
    }
    if(atomic_load_explicit(&scan.state,memory_order_acquire)==SS_BLUETOOTH_SCAN_RUNNING)
        scan_finish(SS_BLUETOOTH_SCAN_FAILED,SF_CLOSED,f);
    publish(SS_BLUETOOTH_FAILED);
}

/* --- open ---------------------------------------------------------------------------------------------------------- */
static struct a733_pin_config inherited(unsigned bank,unsigned pin,int *ok)
{
    struct a733_pin_fields f;
    struct a733_pin_config c={0};
    if(!a733_pin_fields_banked(bank,pin,&f)){*ok=0;return c;}
    c.function=(rd(f.mux_address)>>f.mux_shift)&15;
    c.drive=(rd(f.drive_address)>>f.drive_shift)&15;
    c.pull=(rd(f.pull_address)>>f.pull_shift)&3;
    return c;
}
/* PM2 is bt_rst_n in the device tree; the AIC driver never drives it (design, "Power, reset and wake lines"). Its
 * function, pull and DATA bit as boot left them go into the result. The R_PIO banks' DATA word is at 0x10. */
static void record_pm2(void)
{
    struct a733_pin_fields f;
    int ok=1;
    const struct a733_pin_config c=inherited(A733_PIN_M,2,&ok);
    if(!ok||!a733_pin_fields_banked(A733_PIN_M,2,&f))return;
    bt.status.pm2_function=c.function;bt.status.pm2_pull=c.pull;
    bt.status.pm2_level=(uint8_t)((rd(f.mux_address+0x10)>>2)&1);
}
/* The parent must be what the divisor assumes: APB_UART on the normalized 24 MHz reference, no divider. */
static int parent_valid(const struct a733_uart_port_data *d)
{
    const uint32_t v=rd(d->parent_register);
    bt.inherited_parent=v;
    return !(v&UINT32_C(0x0300001f))&&(v>>24)==0&&a733_clock_ref24_valid(rd(OSC),rd(CCU));
}
#define ABANDON(step,detail) do{fail((step),(detail));return;}while(0)
static void open_port(void)
{
    const struct a733_uart_port_data *d=a733_uart_port_data(PORT);
    const uint64_t limit=lease_now()+SETTLE_US,wall=now_us()+SETTLE_US;
    bt.status.open_us=now_us();
    record_pm2();
    if(!d||!parent_valid(d))ABANDON(F_PARENT,bt.inherited_parent);
    enum a733_clock_result c=A733_CLOCK_BUSY;
    while(c==A733_CLOCK_BUSY&&lease_now()<limit){
        c=a733_clock_acquire(&providers.shared.clocks,OWNER,A733_CLOCK_APB_UART,A733_CLOCK_UART1,limit,&bt.clock);
        if(c==A733_CLOCK_BUSY)delay_us(50);
    }
    if(c!=A733_CLOCK_OK)ABANDON(F_CLOCK,(uint32_t)c);
    bt.stage=S_CLOCK;
    if(rd(d->parent_register)!=bt.inherited_parent)ABANDON(F_PARENT,rd(d->parent_register));
    /* UART1 must be unused: gate and reset closed. An enabled controller is refused, not reset. */
    if(!lock(limit))ABANDON(F_GATE,1);
    const uint32_t bgr=rd(d->bgr),both=d->gate|d->reset;
    unlock();
    if(bgr&both)ABANDON(F_GATE,bgr);
    if(!gic_masked())ABANDON(F_GIC,0);
    atomic_store_explicit(&bt.masked,1,memory_order_release);
    /* PG6 TX, PG7 RX, PG8 RTS, PG9 CTS on function 2 (pinctrl-sun60iw2.c:1573-1604) with the board's drive level 0
     * (10 mA) and no pull (sun60i-a733-orangepi-zero3w.dts:549-553), PM3 output low, PM4 input. */
    int valid=1;
    for(unsigned i=0;i<4;++i)
        bt.requests[i]=(struct a733_pin_request_banked){.bank=A733_PIN_G,.pin=6+i,.expected=inherited(A733_PIN_G,6+i,&valid),
            .desired={.function=2,.pull=0,.drive=0}};
    bt.requests[4]=(struct a733_pin_request_banked){.bank=A733_PIN_M,.pin=PM3,.expected=inherited(A733_PIN_M,PM3,&valid),
        .desired={.function=1,.pull=0,.drive=0},.output_value=0};
    bt.requests[5]=(struct a733_pin_request_banked){.bank=A733_PIN_M,.pin=PM4,.expected=inherited(A733_PIN_M,PM4,&valid),
        .desired={.function=0,.pull=0,.drive=0}};
    if(!valid)ABANDON(F_PINS,0xffff);
    enum a733_pins_result pr=A733_PINS_BUSY;
    while(pr==A733_PINS_BUSY&&lease_now()<limit){
        pr=a733_pins_acquire_banked(&providers.shared.pins,OWNER,bt.requests,6,&bt.pins,limit);
        if(pr==A733_PINS_BUSY)delay_us(50);
    }
    /* RECOVERY means a write may have happened: the pin manager retains the lease, and so does this service. */
    if(pr==A733_PINS_RECOVERY){note(F_PINS,(uint32_t)pr);bt.phase=RETAINED;publish(SS_BLUETOOTH_FAILED);return;}
    if(pr!=A733_PINS_OK)ABANDON(F_PINS,(uint32_t)pr);
    bt.stage=S_PINS;
    /* Gate on with reset asserted, a hold, then reset released. */
    if(!lock(limit))ABANDON(F_GATE,2);
    int ok=update(d->bgr,both,d->gate);
    unlock();
    bt.stage=S_GATE;
    if(!ok)ABANDON(F_GATE,3);
    delay_us(10);
    if(!lock(limit))ABANDON(F_RESET,0);
    ok=update(d->bgr,both,both);
    unlock();
    bt.stage=S_RESET;
    if(!ok)ABANDON(F_RESET,rd(d->bgr));
    const struct a733_uart_format wire={PORT,8,2,0,1,CLOCK_HZ,BAUD,5000};
    bt.uart=(struct a733_uart){0};
    int s=a733_uart_begin(&bt.uart,&uart_ops,NULL,&wire,now_us()+CALL_US*5);
    if(s<0||s==A733_UART_FAULT)ABANDON(F_BEGIN,(uint32_t)s&0xff);
    bt.stage=S_UART;
    while(bt.uart.state==A733_UART_CONFIGURING)if(!settle(configured,wall))ABANDON(F_BEGIN,0x100u);
    if(bt.uart.state!=A733_UART_READY||bt.uart.plan.actual_baud!=BAUD)ABANDON(F_BEGIN,0x200u|(uint32_t)bt.uart.state);
    /* Whatever the controller sent before the port existed is not a frame boundary: empty the FIFOs first, as hciattach
     * does (hciattach.c:1242). */
    taskENTER_CRITICAL();
    s=a733_uart_flush(&bt.uart,now_us()+CALL_US);
    taskEXIT_CRITICAL();
    if(s!=A733_UART_READY)ABANDON(F_FLUSH,(uint32_t)s&0xff);
    bt.wake_at=now_us()+WAKE_GAP_US;
    bt.phase=WAKE_LOW;
}
static void start_hci(void)
{
    enum a733_pins_result r=a733_pins_write_outputs(&providers.shared.pins,&bt.pins,A733_PIN_M,1u<<PM3,1u<<PM3,
        lease_now()+SETTLE_US);
    if(r!=A733_PINS_OK)ABANDON(F_WAKE,(uint32_t)r);
    for(unsigned i=0;i<4;++i)bt.slots[i]=(struct bt_h4_storage){bt.packets[i],sizeof(bt.packets[i])};
    bt.binding=(struct bt_h4_binding){.uart=&bt.uart,.firmware_generation=1,.uart_generation=bt.clock.id,
        .frame_timeout_us=COMMAND_US,.baud=BAUD,.current=binding_current,.context=NULL};
    atomic_store_explicit(&bt.live,1,memory_order_release);
    bt.identify_by=now_us()+IDENTIFY_US;
    if(bt_hci_init(&bt.hci,&bt.binding,bt.slots,4,bt.identify_by,COMMAND_US)!=1)ABANDON(F_HCI_INIT,bt.hci.state);
    if(bt_h4_irq_enable(&bt.hci.transport,bt.identify_by)!=1)ABANDON(F_IRQ_ENABLE,bt.hci.transport.state);
    bt.stage=S_IRQ;
    bt.phase=IDENTIFYING;
}

/* --- discovery ----------------------------------------------------------------------------------------------------- */
static void scan_finish(uint32_t state,enum scan_fault f,uint32_t status)
{
    if(f&&!atomic_load_explicit(&scan.fault,memory_order_relaxed)){
        atomic_store_explicit(&scan.fault,f,memory_order_relaxed);atomic_store_explicit(&scan.status,status,memory_order_relaxed);
    }
    scan.step=SC_NONE;scan.awaiting=0;
    atomic_store_explicit(&scan.state,state,memory_order_release);
    os_application_wake_main();
}
/* The command for the current step, when none is in flight. */
static void scan_issue(void)
{
    uint8_t p[7]={0};size_t n=0;uint16_t op;
    switch(scan.step){
    case SC_MODE:op=0x0c45;p[0]=1;n=1;break;
    case SC_INQUIRY:{
        const uint64_t units=(scan.duration_us+INQUIRY_UNIT_US-1)/INQUIRY_UNIT_US;
        op=0x0401;p[0]=0x33;p[1]=0x8b;p[2]=0x9e;p[3]=(uint8_t)units;p[4]=0;n=5;break;
    }
    case SC_LE_PARAMS:op=0x200b;p[0]=0;p[1]=LE_SCAN_SLOTS&0xff;p[2]=LE_SCAN_SLOTS>>8;p[3]=LE_SCAN_SLOTS&0xff;
        p[4]=LE_SCAN_SLOTS>>8;p[5]=0;p[6]=0;n=7;break;
    case SC_LE_ENABLE:op=0x200c;p[0]=1;p[1]=1;n=2;break;
    case SC_LE_DISABLE:op=0x200c;p[0]=0;p[1]=0;n=2;break;
    default:return;
    }
    if(scan.awaiting)return;
    uint64_t deadline=now_us()+COMMAND_US;
    const int r=bt_hci_request(&bt.hci,op,p,n,deadline);
    if(r<0){scan_finish(SS_BLUETOOTH_SCAN_FAILED,SF_REQUEST,op);return;}
    if(r==1){scan.awaiting=1;scan.op=op;scan.tag=bt.hci.command_tag;}
}
static enum scan_step after(enum scan_step step)
{
    switch(step){
    case SC_MODE:return SC_INQUIRY;
    case SC_INQUIRY:return SC_INQUIRING;
    case SC_LE_PARAMS:return SC_LE_ENABLE;
    case SC_LE_ENABLE:return SC_LE_SCANNING;
    default:return SC_NONE;
    }
}
/* The application's request, the end of an LE scan, and the next command. */
static void scan_advance(void)
{
    if(scan.step==SC_NONE){
        const unsigned kind=atomic_exchange_explicit(&scan.request_kind,0,memory_order_acq_rel);
        if(!kind)return;
        scan.kind=kind;scan.duration_us=(uint64_t)atomic_load_explicit(&scan.request_ms,memory_order_relaxed)*1000u;
        scan.step=kind==SS_BLUETOOTH_INQUIRY?SC_MODE:SC_LE_PARAMS;
    }
    if(scan.step==SC_LE_SCANNING&&now_us()>=scan.end)scan.step=SC_LE_DISABLE;
    if(scan.step==SC_INQUIRING&&now_us()>=scan.end){scan_finish(SS_BLUETOOTH_SCAN_FAILED,SF_TIMEOUT,0);return;}
    scan_issue();
}
static int push(const struct ss_bluetooth_report *r)
{
    const unsigned head=atomic_load_explicit(&scan.head,memory_order_relaxed);
    scan.ring[head%REPORTS]=*r;
    atomic_store_explicit(&scan.head,head+1,memory_order_release);
    atomic_fetch_add_explicit(&scan.reports,1,memory_order_relaxed);
    return 1;
}
static unsigned room(void)
{
    return REPORTS-(atomic_load_explicit(&scan.head,memory_order_relaxed)-atomic_load_explicit(&scan.tail,memory_order_acquire));
}
/* Room for count reports. Without it the owner asks the application's next take to wake it, then looks once more, so
 * a take between the two looks is not missed. */
static int fits(unsigned count)
{
    if(room()>=count)return 1;
    atomic_store_explicit(&scan.blocked,1,memory_order_seq_cst);
    if(room()<count)return 0;
    atomic_store_explicit(&scan.blocked,0,memory_order_relaxed);
    return 1;
}
/* Inquiry Result (0x02, no RSSI) and Inquiry Result with RSSI (0x22): Num_Responses entries of 14 bytes, or 15 where a
 * controller adds the page scan mode (Linux's inquiry_info_rssi_pscan); the address leads each, the RSSI ends it. */
#define MALFORMED (-2)
static int inquiry_results(const uint8_t *p,unsigned n,int with_rssi)
{
    if(n<1||!p[2])return MALFORMED;
    const unsigned count=p[2],size=(n-1)/count;
    if((n-1)%count||(size!=14&&!(with_rssi&&size==15)))return MALFORMED;
    if(!fits(count))return 0;
    for(unsigned i=0;i<count;++i){
        const uint8_t *e=p+3+i*size;
        struct ss_bluetooth_report r={.kind=SS_BLUETOOTH_INQUIRY,.rssi=with_rssi?(int8_t)e[size-1]:127};
        memcpy(r.address,e,6);push(&r);
    }
    return 1;
}
/* LE Advertising Report (LE Meta 0x3e, subevent 0x02): Num_Reports reports of event type, address type, address,
 * data length, data and RSSI, in sequence. The data goes to the application with the report. */
static int le_reports(const uint8_t *p,unsigned n)
{
    if(n<2||!p[3])return MALFORMED;
    const unsigned count=p[3];
    unsigned at=4;
    for(unsigned i=0;i<count;++i){
        /* Data_Length is 0 to 31 (Vol 4 Part E 7.7.65.2). */
        if(at+9>n+2||p[at+8]>31)return MALFORMED;
        at+=9+p[at+8]+1;
        if(at>n+2)return MALFORMED;
    }
    if(at!=n+2)return MALFORMED;
    if(!fits(count))return 0;
    at=4;
    for(unsigned i=0;i<count;++i){
        struct ss_bluetooth_report r={.kind=SS_BLUETOOTH_LE_PASSIVE,.event_type=p[at],.address_type=p[at+1]};
        memcpy(r.address,p+at+2,6);
        const unsigned length=p[at+8];
        r.data_length=(uint8_t)length;memcpy(r.data,p+at+9,length);
        r.rssi=(int8_t)p[at+9+length];
        push(&r);at+=10+length;
    }
    return 1;
}
/* One owned event: 1 taken by discovery, 0 left for later (the ring is full), -1 not discovery's. */
static int scan_record(const struct bt_h4_record *rec)
{
    const uint8_t *p=rec->storage.bytes;
    if(rec->type!=4||rec->length<2)return -1;
    const unsigned event=p[0],n=p[1];
    if(n+2!=rec->length)return -1;
    if(scan.awaiting&&rec->tag==scan.tag&&((event==0x0e&&n>=4&&(p[3]|p[4]<<8)==scan.op)||
                                           (event==0x0f&&n==4&&(p[4]|p[5]<<8)==scan.op))){
        const unsigned status=event==0x0e?p[5]:p[2];
        scan.awaiting=0;
        if(status){scan_finish(SS_BLUETOOTH_SCAN_FAILED,SF_REFUSED,(uint32_t)scan.op<<8|status);return 1;}
        if(scan.step==SC_LE_DISABLE){scan_finish(SS_BLUETOOTH_SCAN_DONE,SF_NONE,0);return 1;}
        if(scan.step==SC_INQUIRY)scan.end=now_us()+scan.duration_us+INQUIRY_UNIT_US+COMMAND_US;
        if(scan.step==SC_LE_ENABLE)scan.end=now_us()+scan.duration_us;
        scan.step=after(scan.step);
        return 1;
    }
    int taken=-1;
    if(scan.kind==SS_BLUETOOTH_INQUIRY&&scan.step==SC_INQUIRING){
        if(event==0x22||event==0x02)taken=inquiry_results(p,n,event==0x22);
        else if(event==0x01){
            if(n!=1)taken=MALFORMED;
            else{scan_finish(p[2]?SS_BLUETOOTH_SCAN_FAILED:SS_BLUETOOTH_SCAN_DONE,p[2]?SF_INQUIRY:SF_NONE,p[2]);return 1;}
        }
    }else if(scan.kind==SS_BLUETOOTH_LE_PASSIVE&&(scan.step==SC_LE_SCANNING||scan.step==SC_LE_DISABLE)&&
             event==0x3e&&n>=1&&p[2]==0x02)
        taken=le_reports(p,n);
    if(taken==MALFORMED){scan_finish(SS_BLUETOOTH_SCAN_FAILED,SF_MALFORMED,event);return 1;}
    if(taken>0)os_application_wake_main();
    return taken;
}

/* --- configuration ------------------------------------------------------------------------------------------------- */
/* After identification: the event mask, then the LE buffers (bt_le_init). The mask is the specification's default (bits
 * 0 to 44) with LE Meta (bit 61) added, which LE advertising reports and LE connection events need; Linux sets the same
 * bit. */
static void configure(void)
{
    static const uint8_t mask[8]={0xff,0xff,0xff,0xff,0xff,0x1f,0x00,0x20};
    if(bt.mask_step==0){
        const int r=bt_hci_request(&bt.hci,0x0c01,mask,8,now_us()+COMMAND_US);
        if(r<0)ABANDON(F_SETUP,1);
        if(r==1){bt.mask_step=1;bt.mask_tag=bt.hci.command_tag;}
    }
    if(bt.mask_step==2&&!link.started){
        if(bt_le_init(&link.le,&bt.hci,COMMAND_US)!=1)ABANDON(F_SETUP,2);
        link.started=1;
    }
}
/* The event mask's acknowledgement: 1 taken, -1 not it. */
static int configure_record(const struct bt_h4_record *rec)
{
    const uint8_t *p=rec->storage.bytes;
    if(bt.mask_step!=1||rec->type!=4||rec->length!=6||p[0]!=0x0e||p[1]!=4||rec->tag!=bt.mask_tag||(p[3]|p[4]<<8)!=0x0c01)
        return -1;
    if(p[5]){fail(F_SETUP,0x100u|p[5]);return 1;}
    bt.mask_step=2;
    return 1;
}

/* --- link ---------------------------------------------------------------------------------------------------------- */
static uint32_t link_state(enum bt_le_state s)
{
    switch(s){
    case BT_LE_CONNECTING:case BT_LE_CANCELLING:return SS_BLUETOOTH_LINK_CONNECTING;
    case BT_LE_CONNECTED:return SS_BLUETOOTH_LINK_CONNECTED;
    case BT_LE_DISCONNECTING:return SS_BLUETOOTH_LINK_CLOSING;
    case BT_LE_CLOSED:return SS_BLUETOOTH_LINK_CLOSED;
    case BT_LE_FAULT:return SS_BLUETOOTH_LINK_FAILED;
    default:return SS_BLUETOOTH_LINK_IDLE;
    }
}
static void att_fail(void)
{
    const uint32_t a=atomic_load_explicit(&link.att_state,memory_order_acquire);
    if(a==ATT_REQUESTED||a==ATT_SENT){atomic_store_explicit(&link.att_state,ATT_FAILED,memory_order_release);os_application_wake_main();}
}
static unsigned le16(const uint8_t *p){return (unsigned)(p[0]|p[1]<<8);}
/* One ATT PDU from the peer: 1 handled, 0 its reply waits for room. The opcode's method bits classify it
 * (Vol 3 Part F 3.3.1): odd opcodes are responses, notifications (0x1b) and indications (0x1d); even ones without the
 * command bit (0x40) are requests, except the confirmation 0x1e. */
static int att_frame(const uint8_t *p,size_t n)
{
    if(!n)return 1;
    const unsigned op=p[0];
    if(op==0x1b){++bt.status.att_unsolicited;return 1;}
    if(op==0x1d){
        const uint8_t confirm=0x1e;
        const int q=bt_le_send(&link.le,BT_LE_CID_ATT,&confirm,1);
        if(q==1)++bt.status.att_unsolicited;
        return q!=0;
    }
    if(op&1u){
        /* A response belongs to the outstanding request: the next opcode, or Error Response naming it. */
        const unsigned request=link.request[0];
        if(atomic_load_explicit(&link.att_state,memory_order_acquire)==ATT_SENT&&
           (op==request+1u||(op==0x01&&n==5&&p[1]==request))){
            memcpy(link.response,p,n);
            atomic_store_explicit(&link.response_length,(uint32_t)n,memory_order_relaxed);
            atomic_store_explicit(&link.att_state,ATT_ANSWERED,memory_order_release);
            os_application_wake_main();
        }else ++link.att_dropped;
        return 1;
    }
    if((op&0x40u)||op==0x1e)return 1; /* commands and confirmations take no response */
    /* A request to a server with no attributes. Exchange MTU keeps the default 23. The discovery requests find
     * nothing (Attribute Not Found at their starting handle); reads and writes name a handle that does not exist
     * (Invalid Handle); anything else is Request Not Supported (Vol 3 Part F 3.4). */
    uint8_t r[5];size_t m;
    if(op==0x02&&n==3){r[0]=0x03;r[1]=BT_LE_MTU;r[2]=0;m=3;}
    else{
        const unsigned handle=n>=3?le16(p+1):0;
        const unsigned code=(op==0x04||op==0x06||op==0x08||op==0x10)?0x0a:(op==0x0a||op==0x0c||op==0x12||op==0x16)?0x01:0x06;
        r[0]=0x01;r[1]=(uint8_t)op;r[2]=(uint8_t)handle;r[3]=(uint8_t)(handle>>8);r[4]=(uint8_t)code;m=5;
    }
    const int q=bt_le_send(&link.le,BT_LE_CID_ATT,r,m);
    if(q==1)++bt.status.att_served;
    return q!=0;
}
/* The application's requests, the received ATT frame, the ATT timeout and the link's next command or frame. */
static void link_advance(void)
{
    if(!link.started)return;
    struct bt_le *le=&link.le;
    const uint64_t now=now_us();
    if(atomic_exchange_explicit(&link.connect_wanted,0,memory_order_acq_rel)){
        const uint64_t ms=atomic_load_explicit(&link.connect_ms,memory_order_relaxed);
        bt.status.link_status=bt.status.link_reason=0;bt.status.connected_us=bt.status.closed_us=0;
        bt.status.connect_us=now;
        if(bt_le_connect(le,link.connect_type,link.connect_address,now+ms*1000u)!=1){
            bt.status.link_fault=1;
            atomic_store_explicit(&link.state,SS_BLUETOOTH_LINK_FAILED,memory_order_release);os_application_wake_main();
            return;
        }
    }
    if(atomic_exchange_explicit(&link.disconnect_wanted,0,memory_order_acq_rel))(void)bt_le_disconnect(le);
    if(le->state==BT_LE_CONNECTED&&atomic_load_explicit(&link.att_state,memory_order_acquire)==ATT_REQUESTED){
        const int q=bt_le_send(le,BT_LE_CID_ATT,link.request,atomic_load_explicit(&link.request_length,memory_order_relaxed));
        if(q<0)att_fail();
        if(q==1){link.att_by=now+ATT_TIMEOUT_US;atomic_store_explicit(&link.att_state,ATT_SENT,memory_order_release);}
    }
    if(atomic_load_explicit(&link.att_state,memory_order_acquire)==ATT_SENT&&now>=link.att_by){
        att_fail();(void)bt_le_disconnect(le);
    }
    size_t n=0;
    const uint8_t *p=bt_le_receive(le,&n);
    if(p&&att_frame(p,n))bt_le_receive_release(le);
    if(bt_le_advance(le,now)<0)ABANDON(F_LINK,2);
    const uint32_t before=atomic_load_explicit(&link.state,memory_order_relaxed),state=link_state(le->state);
    if(state!=before){
        if(state==SS_BLUETOOTH_LINK_CONNECTED)bt.status.connected_us=now;
        if(state==SS_BLUETOOTH_LINK_CLOSED||state==SS_BLUETOOTH_LINK_FAILED){bt.status.closed_us=now;att_fail();}
    }
    struct ss_bluetooth_status *s=&bt.status;
    s->link_status=le->status;s->link_reason=le->reason;
    s->le_acl_length=le->acl_length;s->le_acl_packets=(uint16_t)le->acl_capacity;
    s->link_interval=le->interval;s->link_latency=le->latency;s->link_supervision=le->supervision;
    s->link_updates=le->updates;s->link_connected_interval=le->connected_interval;
    s->link_connected_latency=le->connected_latency;s->link_connected_supervision=le->connected_supervision;
    s->frames_in=le->frames_in;s->frames_out=le->frames_out;s->frames_dropped=le->dropped+link.att_dropped;
    s->signal_replies=le->signal_replies;s->smp_replies=le->smp_replies;
    if(state!=before){atomic_store_explicit(&link.state,state,memory_order_release);os_application_wake_main();}
}

/* --- service ------------------------------------------------------------------------------------------------------- */
void os_bluetooth_irq(void)
{
    (void)gicv3_spi_mask(&bt.gic);
    atomic_store_explicit(&bt.masked,1,memory_order_release);
    atomic_store_explicit(&bt.pending,1,memory_order_release);
    BaseType_t woken=pdFALSE;
    if(board.handles[5])vTaskNotifyGiveFromISR(board.handles[5],&woken);
    portYIELD_FROM_ISR(woken);
}
/* What changes when a step makes progress: the received records, the transmitted bytes, the staged bytes and the
 * worker's command state. */
static uint64_t progress(void)
{
    const struct bt_h4 *t=&bt.hci.transport;
    uint64_t h=t->next_serial;
    const struct bt_le *le=&link.le;
    const uint64_t words[]={t->tx_offset,t->tx_length,t->staged,t->stage_offset,t->assembling,bt.hci.state,bt.hci.command,
        bt.hci.stage,bt.hci.command_tag,bt.phase,bt.mask_step,le->state,le->want,le->awaiting,le->tx_head,le->tx_tail,
        le->sending,le->rx_ready,le->rx_length,atomic_load_explicit(&link.att_state,memory_order_relaxed)};
    for(unsigned i=0;i<sizeof(words)/sizeof(words[0]);++i)h=h*0x100000001b3u^words[i];
    return h;
}
static void capture_identity(void)
{
    const struct bt_hci_identity *id=&bt.hci.identity;
    struct ss_bluetooth_status *s=&bt.status;
    s->hci_version=id->version[0];s->hci_revision=(uint16_t)(id->version[1]|id->version[2]<<8);
    s->lmp_version=id->version[3];s->manufacturer=(uint16_t)(id->version[4]|id->version[5]<<8);
    s->lmp_subversion=(uint16_t)(id->version[6]|id->version[7]<<8);
    memcpy(s->features,id->features,8);memcpy(s->commands,id->supported_commands,64);
    s->acl_mtu=(uint16_t)(id->buffer_size[0]|id->buffer_size[1]<<8);s->sco_mtu=id->buffer_size[2];
    s->acl_packets=(uint16_t)(id->buffer_size[3]|id->buffer_size[4]<<8);
    s->sco_packets=(uint16_t)(id->buffer_size[5]|id->buffer_size[6]<<8);
    unsigned any=0;for(unsigned i=0;i<6;++i)any|=id->address[i];
    s->address_present=any!=0;
}
static int active(void){return bt.phase==IDENTIFYING||bt.phase==CONFIGURING||bt.phase==OPEN||bt.phase==CLOSING;}
/* Step the worker until a step changes nothing, releasing every event that no command asked for. */
static void serve(void)
{
    atomic_store_explicit(&bt.pending,0,memory_order_release);
    /* Identification and configuration together are bounded like Linux's whole initialization (IDENTIFY_US). */
    const uint64_t bound=bt.phase==IDENTIFYING||bt.phase==CONFIGURING?bt.identify_by:board.session.deadline_us;
    for(;;){
        if(now_us()>=bound)ABANDON(F_DEADLINE,bt.hci.stage);
        const uint64_t before=progress();
        if(bt_hci_step(&bt.hci,BT_H4_BUDGET,bound)!=1)ABANDON(F_HCI,(uint32_t)bt.hci.state<<8|bt.hci.stage);
        for(const struct bt_h4_record *r;(r=bt_hci_next(&bt.hci));){
            int taken=bt.phase==CONFIGURING?configure_record(r):-1;
            if(!active())return;
            if(taken<0&&(bt.phase==OPEN||bt.phase==CLOSING))taken=scan_record(r);
            if(taken<0&&link.started){
                taken=bt_le_record(&link.le,r);
                if(taken==-2)ABANDON(F_LINK,(uint32_t)r->type<<8|(r->type==4?r->storage.bytes[0]:0u));
            }
            if(!taken)break; /* the ring or the link's frame is full: the record waits for the application */
            if(taken<0)++bt.status.unsolicited;
            if(bt_hci_release(&bt.hci,r->serial)!=1)ABANDON(F_RELEASE,0);
        }
        if(bt.phase==IDENTIFYING&&bt.hci.state==BT_HCI_IDENTIFIED){capture_identity();bt.phase=CONFIGURING;}
        if(bt.phase==CONFIGURING){configure();if(!active())return;}
        if(link.started){link_advance();if(!active())return;}
        if(bt.phase==CONFIGURING&&link.le.state==BT_LE_IDLE){
            bt.status.ready_us=now_us();bt.phase=OPEN;publish(SS_BLUETOOTH_READY);
        }
        if(bt.phase==OPEN||bt.phase==CLOSING)scan_advance();
        if(progress()==before)break;
    }
    /* The interrupt masks itself; the line is rearmed once the transport can take bytes again. A full record pool keeps
     * it masked until a release. A level still asserted after the rearm interrupts again at once. */
    if(bt_h4_irq_ready(&bt.hci.transport)&&atomic_exchange_explicit(&bt.masked,0,memory_order_acq_rel)){
        /* Cleared first: an interrupt during the rearm masks the line again and records it. */
        int r=0;
        for(unsigned tries=0;tries<100&&!r;++tries){r=gicv3_spi_rearm(&bt.gic);if(!r)delay_us(10);}
        if(r<=0)ABANDON(F_GIC,(uint32_t)r|0x100u);
    }
}
void os_bluetooth_poll(void)
{
    if(!granted())return;
    const int closing=atomic_load_explicit(&bt.close_wanted,memory_order_acquire);
    switch(bt.phase){
    case WAITING:
        if(closing){bt.phase=CLOSED;break;}
        if(module_ready()){bt.status.firmware_us=now_us();open_port();}
        else{
            struct board_radio *r=os_board_radio();
            if(r&&(atomic_load_explicit(&r->failed,memory_order_acquire)||r->platform.fault||r->session.fault)){
                note(F_RADIO,0);bt.phase=CLOSED;publish(SS_BLUETOOTH_FAILED);
            }
        }
        break;
    case WAKE_LOW:
        if(closing)teardown();
        else if(now_us()>=bt.wake_at){
            start_hci();
            if(bt.phase==IDENTIFYING)serve(); /* sends Reset */
        }
        break;
    case IDENTIFYING:case CONFIGURING:
        if(closing)teardown();
        else serve();
        break;
    case OPEN:
        if(closing){
            /* A link is disconnected first, for at most DISCONNECT_US. */
            const enum bt_le_state s=link.le.state;
            if(link.started&&(s==BT_LE_CONNECTING||s==BT_LE_CANCELLING||s==BT_LE_CONNECTED||s==BT_LE_DISCONNECTING)){
                (void)bt_le_disconnect(&link.le);bt.close_by=now_us()+DISCONNECT_US;bt.phase=CLOSING;serve();
            }else teardown();
        }else serve();
        break;
    case CLOSING:{
        serve();
        const enum bt_le_state s=link.le.state;
        if(bt.phase==CLOSING&&(s==BT_LE_CLOSED||s==BT_LE_IDLE||now_us()>=bt.close_by))teardown();
        break;
    }
    default:break;
    }
    if(bt.phase==CLOSED||bt.phase==RETAINED){
        if(atomic_load_explicit(&bt.state,memory_order_acquire)==SS_BLUETOOTH_STARTING){
            if(!bt.status.fault)note(F_RADIO,1);
            publish(SS_BLUETOOTH_FAILED);
        }
        atomic_store_explicit(&bt.closed,bt.phase==CLOSED?1u:2u,memory_order_release);
    }
}
uint64_t os_bluetooth_next_deadline(uint64_t until)
{
    if(!granted())return until;
    uint64_t next=until;
    if(bt.phase==WAKE_LOW&&bt.wake_at<next)next=bt.wake_at;
    if(bt.phase==CLOSING&&bt.close_by<next)next=bt.close_by;
    if(active()){
        const uint64_t bound=bt.phase==IDENTIFYING||bt.phase==CONFIGURING?bt.identify_by:until;
        const uint64_t h4=bt_h4_deadline(&bt.hci.transport,bound<next?bound:next);
        if(h4&&h4<next)next=h4;
        if(bt.hci.command!=BT_HCI_IDLE&&bt.hci.command_deadline<next)next=bt.hci.command_deadline;
        if((scan.step==SC_LE_SCANNING||scan.step==SC_INQUIRING)&&scan.end<next)next=scan.end;
        if(link.started){
            next=bt_le_next_deadline(&link.le,next);
            if(atomic_load_explicit(&link.att_state,memory_order_acquire)==ATT_SENT&&link.att_by<next)next=link.att_by;
        }
    }
    return next;
}
/* 1 closed, 0 still open, -1 retained: the radio's shutdown waits for 1 (apps/os/radio.c). */
int os_bluetooth_closed(void)
{
    if(!granted())return 1;
    const unsigned c=atomic_load_explicit(&bt.closed,memory_order_acquire);
    return c==1?1:c==2?-1:0;
}

/* --- return -------------------------------------------------------------------------------------------------------- */
static enum os_quiesce_result quiesce_step(struct os_quiesce *q)
{
    atomic_store_explicit(&bt.close_wanted,1,memory_order_release);
    const int c=os_bluetooth_closed();
    if(c<0){(void)os_quiesce_fault(q,SUNSTONE_CRUMB_FAIL_SITE(BOARD),0x140u|bt.status.fault,SUNSTONE_CRUMB_HERE());
        return OS_QUIESCE_FAULT;}
    if(c>0){os_quiesce_complete(q);return OS_QUIESCE_DONE;}
    if(board.handles[5])xTaskNotifyGive(board.handles[5]);
    return OS_QUIESCE_PENDING;
}
static struct os_quiesce bluetooth_quiesce={.owner=OS_QUIESCE_BLUETOOTH,.order=OS_QUIESCE_DEVICES,.step=quiesce_step};
int os_bluetooth_task_privileged(void (*entry)(void *),void *context){(void)entry;(void)context;return 0;}
/* UART1 (PG6..PG9) and the wake pins PM3 and PM4 join the pin manager's authority beside the radio's PG0..PG5, PM0 and
 * PM1, under the same PM latch record. */
int os_bluetooth_pins(struct a733_pin_handoff *pins)
{
    if(!pins)return 0;
    if(!granted())return 1;
    if((pins->authorized[A733_PIN_G]&0x3c0u)||(pins->authorized[A733_PIN_M]&0x18u))return 0;
    pins->authorized[A733_PIN_G]|=0x3c0u;pins->authorized[A733_PIN_M]|=(1u<<PM3)|(1u<<PM4);
    return 1;
}
int os_bluetooth_start(void)
{
    if(!granted())return 1;
    return os_quiesce_register(&bluetooth_quiesce);
}
int ss_bluetooth_status(struct ss_bluetooth_status *status)
{
    if(!status||!granted())return 0;
    const uint32_t state=atomic_load_explicit(&bt.state,memory_order_acquire);
    if(state==SS_BLUETOOTH_STARTING){*status=(struct ss_bluetooth_status){0};return 1;}
    *status=bt.status;status->state=state;
    status->scan_state=atomic_load_explicit(&scan.state,memory_order_acquire);
    status->scan_kind=atomic_load_explicit(&scan.kind_requested,memory_order_relaxed);
    status->scan_fault=atomic_load_explicit(&scan.fault,memory_order_relaxed);
    status->scan_status=atomic_load_explicit(&scan.status,memory_order_relaxed);
    status->scan_reports=atomic_load_explicit(&scan.reports,memory_order_relaxed);
    status->scan_repeats=atomic_load_explicit(&scan.repeats,memory_order_relaxed);
    status->scan_unfiltered=atomic_load_explicit(&scan.unfiltered,memory_order_relaxed);
    status->link_state=atomic_load_explicit(&link.state,memory_order_acquire);
    return 1;
}
static int scan_start(unsigned kind,uint32_t duration_ms,void *table,size_t bytes)
{
    if(!granted()||(kind!=SS_BLUETOOTH_INQUIRY&&kind!=SS_BLUETOOTH_LE_PASSIVE)||!duration_ms||
       (kind==SS_BLUETOOTH_INQUIRY&&duration_ms>INQUIRY_UNITS_MAX*(INQUIRY_UNIT_US/1000u)))return -1;
    const uint32_t state=atomic_load_explicit(&bt.state,memory_order_acquire);
    if(state==SS_BLUETOOTH_FAILED)return -1;
    if(state!=SS_BLUETOOTH_READY||atomic_load_explicit(&link.state,memory_order_acquire)==SS_BLUETOOTH_LINK_CONNECTING)
        return 0;
    uint32_t current=atomic_load_explicit(&scan.state,memory_order_acquire);
    if(current==SS_BLUETOOTH_SCAN_RUNNING||!atomic_compare_exchange_strong_explicit(&scan.state,&current,
           SS_BLUETOOTH_SCAN_RUNNING,memory_order_acq_rel,memory_order_acquire))return 0;
    atomic_store_explicit(&scan.fault,0,memory_order_relaxed);atomic_store_explicit(&scan.status,0,memory_order_relaxed);
    atomic_store_explicit(&scan.reports,0,memory_order_relaxed);
    atomic_store_explicit(&scan.repeats,0,memory_order_relaxed);atomic_store_explicit(&scan.unfiltered,0,memory_order_relaxed);
    scan.unique_on=table!=0;
    if(table)bt_unique_init(&scan.unique,table,bytes);
    atomic_store_explicit(&scan.request_ms,duration_ms,memory_order_relaxed);
    atomic_store_explicit(&scan.kind_requested,kind,memory_order_relaxed);
    atomic_store_explicit(&scan.request_kind,kind,memory_order_release);
    if(board.handles[5])xTaskNotifyGive(board.handles[5]);
    return 1;
}
int ss_bluetooth_scan(unsigned kind,uint32_t duration_ms){return scan_start(kind,duration_ms,0,0);}
int ss_bluetooth_scan_unique(unsigned kind,uint32_t duration_ms,void *table,size_t bytes)
{
    if(!table||bytes<8u+((8u-((uintptr_t)table&7u))&7u))return -1;
    return scan_start(kind,duration_ms,table,bytes);
}
int ss_bluetooth_report(struct ss_bluetooth_report *report)
{
    if(!report||!granted())return 0;
    for(;;){
        const unsigned tail=atomic_load_explicit(&scan.tail,memory_order_relaxed);
        if(tail==atomic_load_explicit(&scan.head,memory_order_acquire))return 0;
        *report=scan.ring[tail%REPORTS];
        atomic_store_explicit(&scan.tail,tail+1,memory_order_release);
        /* The owner left an event waiting for room: it continues now. */
        if(atomic_exchange_explicit(&scan.blocked,0,memory_order_acq_rel)&&board.handles[5])xTaskNotifyGive(board.handles[5]);
        if(!scan.unique_on)return 1;
        const int added=bt_unique_add(&scan.unique,report->address_type,report->address);
        if(added==1)return 1;
        if(added<0){atomic_fetch_add_explicit(&scan.unfiltered,1,memory_order_relaxed);return 1;}
        atomic_fetch_add_explicit(&scan.repeats,1,memory_order_relaxed);
    }
}
static void wake_owner(void){if(board.handles[5])xTaskNotifyGive(board.handles[5]);}
static int link_busy(uint32_t l)
{return l==SS_BLUETOOTH_LINK_CONNECTING||l==SS_BLUETOOTH_LINK_CONNECTED||l==SS_BLUETOOTH_LINK_CLOSING;}
int ss_bluetooth_connect(uint8_t address_type,const uint8_t address[6],uint32_t timeout_ms)
{
    if(!granted()||!address||address_type>1||!timeout_ms)return -1;
    const uint32_t state=atomic_load_explicit(&bt.state,memory_order_acquire);
    if(state==SS_BLUETOOTH_FAILED)return -1;
    if(state!=SS_BLUETOOTH_READY||atomic_load_explicit(&scan.state,memory_order_acquire)==SS_BLUETOOTH_SCAN_RUNNING)return 0;
    uint32_t l=atomic_load_explicit(&link.state,memory_order_acquire);
    if(link_busy(l)||atomic_load_explicit(&link.connect_wanted,memory_order_acquire))return 0;
    link.connect_type=address_type;memcpy(link.connect_address,address,6);
    atomic_store_explicit(&link.connect_ms,timeout_ms,memory_order_relaxed);
    atomic_store_explicit(&link.att_state,ATT_NONE,memory_order_relaxed);
    /* CONNECTING at once, so that the application's next status read does not see the previous link's end. */
    if(!atomic_compare_exchange_strong_explicit(&link.state,&l,SS_BLUETOOTH_LINK_CONNECTING,memory_order_acq_rel,
                                                memory_order_acquire))return 0;
    atomic_store_explicit(&link.connect_wanted,1,memory_order_release);
    wake_owner();
    return 1;
}
int ss_bluetooth_disconnect(void)
{
    if(!granted()||!link_busy(atomic_load_explicit(&link.state,memory_order_acquire)))return -1;
    atomic_store_explicit(&link.disconnect_wanted,1,memory_order_release);
    wake_owner();
    return 1;
}
int ss_bluetooth_att_request(const uint8_t *pdu,size_t n)
{
    if(!granted()||!pdu||!n||n>BT_LE_MTU||
       atomic_load_explicit(&link.state,memory_order_acquire)!=SS_BLUETOOTH_LINK_CONNECTED)return -1;
    const uint32_t a=atomic_load_explicit(&link.att_state,memory_order_acquire);
    if(a==ATT_REQUESTED||a==ATT_SENT)return 0;
    memcpy(link.request,pdu,n);
    atomic_store_explicit(&link.request_length,(uint32_t)n,memory_order_relaxed);
    atomic_store_explicit(&link.att_state,ATT_REQUESTED,memory_order_release);
    wake_owner();
    return 1;
}
int ss_bluetooth_att_response(uint8_t *pdu,size_t capacity)
{
    if(!granted()||!pdu)return -1;
    const uint32_t a=atomic_load_explicit(&link.att_state,memory_order_acquire);
    if(a==ATT_REQUESTED||a==ATT_SENT)return 0;
    if(a!=ATT_ANSWERED){atomic_store_explicit(&link.att_state,ATT_NONE,memory_order_relaxed);return -1;}
    const uint32_t n=atomic_load_explicit(&link.response_length,memory_order_relaxed);
    memcpy(pdu,link.response,n<capacity?n:capacity);
    atomic_store_explicit(&link.att_state,ATT_NONE,memory_order_release);
    return (int)n;
}
