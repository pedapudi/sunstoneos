/* Bluetooth controller service, in every image, started when the application declares or first calls Bluetooth; the
 * Wi-Fi station is not needed (docs/designs/bluetooth-bringup.md). The AIC8800D80's
 * Bluetooth controller is reached over UART1 with H4 framing and RTS/CTS. The UART rate comes from the radio's SDIO
 * firmware configuration (drivers/net/aic8800_firmware.c, mode record). The module has one owner, the radio owner
 * task: this service runs on that task as the module's second client, through os_bluetooth_poll and
 * os_bluetooth_next_deadline. In the open state, an IRQ, an application post or a due deadline starts a service pass.
 *
 * Once the radio session reports its firmware started with the Bluetooth patch applied, the service takes the UART1
 * clock lease, the pins PG6..PG9 (UART1, function 2), PM3 (host wakes Bluetooth, output) and PM4 (Bluetooth wakes host,
 * input), brings UART1 out of reset at 8N1 with automatic RTS/CTS and empties its FIFOs, as hciattach does before its
 * first command. PM3 is held low for 20 ms and then high, as the vendor's sleep driver starts (aic8800_btlpm.c:600-606),
 * and stays high while the port is open. The existing H4 transport and HCI worker (drivers/bluetooth) then run in their
 * interrupt mode: INTID 35 masks itself and notifies the radio owner, the owner steps the worker until it stops making
 * progress and rearms the line. Nothing polls: the owner's wait includes the PM3 gap and the HCI command deadline.
 *
 * The worker sends Reset and five identification reads; the service then sets the event mask and publishes the result
 * through ss_bluetooth_status. For an application that declares Bluetooth LE use (include/sunstone_ble.h,
 * docs/designs/bluetooth-le-api.md) it then reads the LE buffers and sets the LE event mask (drivers/bluetooth/bt_le.c)
 * and serves the application's requests on the same owner: scanning, advertising, central and peripheral connections,
 * and each link's GATT client and server. Results go to the application as events in
 * one ring, sized by the declaration. Every HCI record is taken at once, so a slow reader never stops the UART:
 * advertising reports without a free entry are dropped and counted; received data waits in the link's store, where
 * notifications and ATT commands that find it full are dropped and counted; and link events have entries reserved for
 * them. The service answers the peer's ATT requests against the declared table, its LE signalling and its pairing
 * requests. On return the service
 * closes before the radio shuts the module down (os_bluetooth_closed, which
 * apps/os/radio.c waits for): the links disconnected, the line masked, the FIFOs drained, UART1 in reset and gated,
 * PM3 low, the pins and the clock returned. A failure closes the port the same way and reports the first failed step. */
#include "os.h"
#include "os_priority_order.h"
#include "cpu-return.h"
#ifdef SUNSTONE_SYSINFO_NET
#include "net-observe.h"
#endif
#include "application.h"
#include "owner-memory.h"
#include "quiesce.h"
#include "board.h"
#include "aic8800_firmware.h"
#include "a733_uart.h"
#include "a733_uart_bus.h"
#include "a733_clock_reference.h"
#include "a733_platform_locks.h"
#include "a733_mmio.h"
#include "a733_pins.h"
#include "gicv3_spi.h"
#include "bt_hci.h"
#include "bluetooth-classic.h"
#include "bt_acl.h"
#include "bt_le.h"
#include "bt_le_security.h"
#include "bt_unique.h"
#include "bt_gatt.h"
#include "bt_gatts.h"
#include "sunstone_ble.h"
#include <stddef.h>
#include "sunstone_crumb.h"
#include "sunstone_deadline.h"
#include <stdatomic.h>
#include <string.h>

#define GICD UINT32_C(0x03400000)
#define CCU UINT32_C(0x02002000)
#define OSC UINT32_C(0x07090160)
#define PORT 1u
#define APB_UART_SELECT UINT32_C(0x0700001f)
#define APB_UART_MAX_HZ 160000000u  /* A733 User Manual 4.1.4.3. */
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

/* Linux's HCI_DISCONN_TIMEOUT (2 s, include/net/bluetooth/hci.h): how long a close waits for the links' Disconnection
 * Complete before it closes the port anyway. */
#define DISCONNECT_US 2000000u
/* Between a failure and the next start, so that a controller that keeps failing leaves the radio owner to Wi-Fi. */
#define RESTART_US 1000000u
/* The ATT transaction timeout (Core 5.4 Vol 3 Part F 3.3.3): a request without its response by then ends ATT on the
 * link, which is then disconnected. */
#define ATT_TIMEOUT_US 30000000u
/* Linux's LE connection parameters (hci_alloc_dev, net/bluetooth/hci_core.c:2480-2485): interval 0x0018 to 0x0028
 * (30 to 50 ms), latency 0, supervision timeout 0x002a (420 ms). */
static const struct bt_le_params DEFAULT_PARAMS={0x18,0x28,0,0x2a};

/* The first failed step, in ss_bluetooth_status.fault. */
enum fault { F_NONE, F_RADIO, F_PARENT, F_CLOCK, F_GATE, F_PINS, F_RESET, F_BEGIN, F_FLUSH, F_WAKE, F_HCI_INIT, F_IRQ_ENABLE,
    F_GIC, F_HCI, F_DEADLINE, F_RELEASE, F_CLOSE_GIC, F_CLOSE_LINE, F_CLOSE_GATE, F_CLOSE_PINS, F_CLOSE_CLOCK, F_SETUP,
    F_LINK, F_DECLARATION, F_QUEUE };
/* CONFIGURING: identified; the event mask and the LE setup follow. CLOSING: the links are disconnecting before the port
 * closes. ENDING: the controller failed and its port is closed; the application learns that its links ended, then the
 * port opens again. */
enum phase { WAITING, WAKE_LOW, IDENTIFYING, CONFIGURING, OPEN, CLOSING, CLOSED, RETAINED, ENDING };
/* How far an open got, and so how far a close must go back. */
enum stage { S_NONE, S_CLOCK, S_PINS, S_GATE, S_RESET, S_UART, S_IRQ };

enum { TASK_PENDING=1u, IRQ_PENDING=2u };
struct irq_wait_counts {
    _Atomic uint32_t bins[SS_BLUETOOTH_IRQ_WAIT_BINS],max_us;
};

/* Only the owner updates counters. Each is sampled independently while the
 * controller is running, without a lock or a read-modify-write instruction. */
#define BT_LINK_TOTALS(X) \
    X(frames_in) X(frames_out) X(frames_dropped) X(frames_overflow) X(signal_replies) X(smp_replies)
#define TOTAL(name) uint32_t name;
struct link_counts { BT_LINK_TOTALS(TOTAL) };
#undef TOTAL
#define BT_COUNTERS(X) \
    X(unsolicited) X(events_max) X(connections) X(encryption_changes) X(encryption_refreshes) \
    X(reports_received) X(reports_filtered) X(reports_dropped) X(reports_repeated) X(reports_unfiltered) X(reports_queued) \
    X(att_served) X(att_unexpected) X(notifications) X(indications) \
    BT_LINK_TOTALS(X)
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
    struct bt_h4_record boot_records[BT_HCI_BOOT_RX_RECORDS];
    uint8_t boot_packets[BT_HCI_BOOT_RX_RECORDS][BT_H4_EVENT_BYTES];
    struct bt_h4_record *receive_records;
    uint64_t wake_at, identify_by, close_by;
    /* Set Event Mask during CONFIGURING: 0 to send, 1 sent, 2 done. */
    unsigned mask_step;
    unsigned noted;                /* this start has recorded its first failed step */
    unsigned ended;                /* every link has ended towards the application: the start waits for restart_at alone */
    uint64_t restart_at;
    unsigned classic, classic_closing; /* the Classic host is set up; it is closing the controller */
    _Atomic uint64_t irq_us;       /* The latest interrupt's time; read by serve() once it has taken pending. */
    _Atomic uint64_t hfp_irq_at;   /* Interrupt time plus one. */
    unsigned hfp_irq_late;         /* The binding failed on an interrupt waiting past its bound. */
    _Atomic uint64_t hfp_irq_bound; /* Interrupt to service (configure_synchronous); nonzero once HFP is configured. */
    uint64_t hfp_latency_us;       /* The receive latency bt_hci admits with. */
    uint64_t mask_tag;
    uint32_t inherited_parent, selected_parent;
    unsigned rearm;               /* Owner only, set on open or when taking an interrupt. */
    atomic_uint pending, live, closed, close_wanted;
    atomic_uint callers;           /* LE requests and readers of the current controller identity */
    _Atomic uint32_t state;
    /* The owner prepares status. Once published, ready stays immutable
     * until the previous controller's callers have left. */
    struct ss_bluetooth_status status,ready;
#define COUNTER(name) _Atomic uint32_t name;
    struct { BT_COUNTERS(COUNTER) } counts;
#undef COUNTER
    struct irq_wait_counts irq_wait,hfp_wait;
} bt={.gic={GICD,35}};

/* --- the application's declaration and the event queue (include/sunstone_ble.h) ------------------------------------ */
extern const struct ss_ble ss_ble __attribute__((weak));
extern const unsigned ss_bluetooth_runtime_declaration __attribute__((weak));
static const struct ss_ble *ble_config = &ss_ble;
static atomic_bool declaration_ready;

static int declaration_pending(void)
{
    return &ss_bluetooth_runtime_declaration&&ss_bluetooth_runtime_declaration&&
           !atomic_load_explicit(&declaration_ready,memory_order_acquire);
}
/* Link event kinds, one bit each in a link's queued set, and the requests an application posts to a link. */
enum { K_CONNECTED = 1u, K_DISCONNECTED = 2u, K_PARAMS = 4u, K_REQUEST = 8u,
       K_PROMPT = 16u, K_ENCRYPTED = 32u, K_BONDED = 64u, K_TRANSPORT = 128u, K_UPDATE_DONE = 256u };
enum { W_CONNECT = 1u, W_DISCONNECT = 2u, W_REPLY = 4u, W_GATT = 8u, W_UPDATE = 16u };
/* A link as the application sees it: FREE; CONNECTING until CONNECTED is queued; OPEN; ENDED once its last event
 * (DISCONNECTED, or CONNECTED with a failure) is queued. Taking that event frees it. */
enum { L_FREE, L_CONNECTING, L_OPEN, L_ENDED };
enum server_tx { SERVER_IDLE, SERVER_FILLING, SERVER_REPLY, SERVER_NOTIFY, SERVER_INDICATE, SERVER_SET };
struct server_request {
    atomic_uint action;
    uint32_t token;
    uint16_t handle, length;
    uint8_t status, data[SS_BLE_VALUE_MAX];
};
struct link {
    /* Application to owner: each request's arguments are written before its bit in wanted. */
    atomic_uint wanted, queued;
    _Atomic uint32_t phase, gatt_busy, mtu, update_busy;
    uint8_t connect_type, connect_address[6];
    uint32_t reply_accept, reply_given;
    union { uint32_t connect_ms; uint64_t update_by; };
    struct bt_le_params connect_params, reply_params; /* Open links reuse connect_params for W_UPDATE. */
    struct ss_ble_gatt_op op;
    uint8_t op_data[SS_BLE_DATA_MAX];
    struct server_request server_tx;
    atomic_uint server_token, indicating;
    /* Owner only. */
    unsigned started, connected_queued, ended, request_reported, att_failed;
    uint32_t overflow_reported;   /* le.overflow when the link's last NOTIFICATION was queued */
    uint64_t att_by;
    uint64_t request_by, indication_by;
    uint16_t deferred_handle, indication_handle;
    uint8_t deferred_op;
    struct bt_gatt gatt;
    /* Last: the LE link's receive store and frames follow it in the declared storage. */
    _Alignas(16) struct bt_le_link le;
};
_Static_assert(sizeof(struct link)<=SS_BLE_LINK_STATE,"the per-link state include/sunstone_ble.h sizes the storage for");
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
_Static_assert(SS_BLE_RX_TIMESTAMP_BYTES==BT_LE_RX_TIMESTAMP_BYTES,"BLE timestamp storage");
#endif
/* Event kinds that carry data or scan reports and use the declaration's `events` entries; the rest use the entries
 * reserved per link and for SCAN_DONE. */
static int data_kind(unsigned type)
{
    return type==SS_BLE_EVENT_SCAN_REPORT||
        (type>=SS_BLE_EVENT_GATT_SERVICE&&type<SS_BLE_EVENT_PASSKEY_DISPLAY&&
         type!=SS_BLE_EVENT_ADV_STARTED&&type!=SS_BLE_EVENT_ADV_DONE);
}
static struct {
    unsigned open_links;
    unsigned declared;            /* the declaration is valid and the LE setup has started */
    struct bt_le le;
    struct bt_le_security security;
    /* The ring: the owner writes head, the reader tail. data_pushed counts data events queued, data_taken those taken. */
    struct ss_ble_event *ring;
    unsigned capacity, data_limit, data_pushed;
    atomic_uint head, tail, data_taken, blocked, reader_wake;
    _Atomic(TaskHandle_t) reader;
    /* Owner only: advertising reports dropped since the last queued event; something waits for the reader; an event
     * was queued this pass. */
    uint32_t dropped;
    unsigned deferred, pushed;
    /* Owner only: counts of links already freed. */
    struct link_counts totals;
    struct bt_gatts_result response;
    struct server_request set;
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    uint32_t slot_stalls;
    _Atomic uint32_t pacing_nocp_events, pacing_nocp_packets, pacing_credit_stalls, pacing_slot_stalls;
#endif
    uint32_t next_token;
} ble;
static struct link *link_at(unsigned i)
{return (struct link *)(void *)((uint8_t *)ble_config->link_storage+(size_t)i*ble_config->link_bytes);}

/* The application publishes request with wanted. It cannot replace request until it takes SCAN_DONE. */
enum scan_step { SC_NONE, SC_PARAMS, SC_ENABLE, SC_SCANNING, SC_DISABLE };
static struct {
    _Atomic uint32_t running, wanted, stop;
    struct ss_ble_scan request;
    /* Owner only. */
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    unsigned measurement;
#endif
    enum scan_step step;
    unsigned awaiting;
    uint16_t op;
    uint64_t tag, end;
    struct bt_unique unique;
} scan;

enum adv_step { ADV_IDLE, ADV_PARAMS, ADV_DATA, ADV_SCAN_RESPONSE, ADV_ENABLE, ADV_ACTIVE, ADV_DISABLE };
static struct {
    atomic_uint running, wanted, stop;
    struct ss_ble_advertising request;
    enum adv_step step;
    unsigned link, awaiting, connected, stopping;
    uint16_t op;
    uint64_t tag;
} adv;
#define ADV_NO_LINK UINT32_MAX

static uint64_t now_us(void){return sunstone_deadline_now_us();}
static unsigned le16(const uint8_t *p){return (unsigned)(p[0]|p[1]<<8);}
static uint64_t lease_now(void)
{
    uint64_t t=0;
    return a733_counter_clock_now(&providers.shared.counter,&t)==1?t:0;
}
static uint32_t rd(uintptr_t a){return a733_mmio_read32_dsb_sy_both(a);}
static void wr(uintptr_t a,uint32_t v){a733_mmio_write32_dsb_sy_both(a,v);}
/* UART1 is mapped Device-nGnRnE; accesses to its single register page stay in
 * program order without per-byte barriers. Callers fence at setup, teardown
 * and serve() / GIC boundaries with a733_mmio_dsb_sy(). */
static int uart_read(void *c,uintptr_t a,uint32_t *v){(void)c;*v=a733_mmio_read32(a);return 1;}
static int uart_write(void *c,uintptr_t a,uint32_t v){(void)c;a733_mmio_write32(a,v);return 1;}
static int uart_now(void *c,uint64_t *t){(void)c;*t=now_us();return 1;}
static const struct a733_uart_ops uart_ops={uart_read,uart_write,uart_now};
/* The controller is an optional service on the radio owner's task. It is wanted once the application has declared
 * Bluetooth (a linked ss_ble or ss_bluetooth_classic, or a runtime declaration: os_bluetooth_start) or has made its
 * first Bluetooth call (bluetooth_open). Wanting it opens the radio service, whose bring-up loads the module's firmware;
 * the controller starts on UART1 once that firmware runs. Until then nothing of UART1 or its pins is touched. */
static atomic_uint wanted_flag;
static int wanted(void){return (int)atomic_load_explicit(&wanted_flag,memory_order_acquire);}
static void wake_owner(void)
{
    atomic_fetch_or_explicit(&bt.pending,TASK_PENDING,memory_order_release);
    if(board.handles[BOARD_SLOT_RADIO]){os_owner_priority_check(OS_PRIORITY_BOARD_RADIO);xTaskNotifyGive(board.handles[BOARD_SLOT_RADIO]);}
}
static void bluetooth_open(void)
{
    if(atomic_exchange_explicit(&wanted_flag,1,memory_order_acq_rel))return;
    (void)os_service_open(OS_SERVICE_BLUETOOTH);
    (void)os_service_open(OS_SERVICE_RADIO);
    wake_owner();
}
/* Read during radio construction, before the firmware mode record is written. The record is written whether or not the
 * controller is wanted yet: the module's firmware takes its UART rate once, when it starts, and an application may
 * open Bluetooth after the radio is up. */
#ifndef SUNSTONE_A733_BLUETOOTH_UART_BAUD
#define SUNSTONE_A733_BLUETOOTH_UART_BAUD AIC8800_BT_UART_DEFAULT_BAUD
#endif
uint32_t os_bluetooth_boot_baud(void)
{
    return SUNSTONE_A733_BLUETOOTH_UART_BAUD;
}
static int lock(uint64_t deadline)
{return a733_platform_lock_enter(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK,deadline)==1;}
static void unlock(void){a733_platform_lock_leave(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK);}
static int update(uintptr_t a,uint32_t mask,uint32_t value)
{
    wr(a,(rd(a)&~mask)|(value&mask));
    return (rd(a)&mask)==(value&mask);
}
static int restore_parent(const struct a733_uart_port_data *d,uint64_t limit)
{
    if(!bt.selected_parent)return 1;
    if(!lock(limit))return 0;
    const uint32_t current=rd(d->parent_register)&APB_UART_SELECT;
    const uint32_t original=bt.inherited_parent&APB_UART_SELECT;
    const int ok=current==original ||
        (current==bt.selected_parent&&update(d->parent_register,APB_UART_SELECT,original));
    unlock();
    if(ok)bt.selected_parent=0;
    return ok;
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
/* The controller has stopped sending: with RTS de-asserted (a733_uart_hold_rx), whatever it had started lands within a
 * character time, so after a flush the FIFO staying empty for two character times (10 bits each at the planned rate)
 * shows the line has stopped. */
static int rx_stopped(void)
{
    if(a733_uart_flush(&bt.uart,now_us()+CALL_US)!=A733_UART_READY)return 1; /* the later steps report the state */
    delay_us((uint32_t)((20u*1000000u+bt.uart.plan.actual_baud-1u)/bt.uart.plan.actual_baud));
    return a733_uart_rx_empty(&bt.uart,now_us()+CALL_US)!=0;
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
/* Wait for the handler on core 0 before tearing down UART1 or discarding
 * its pending interrupt. delay_us preserves the radio task's wake hints. */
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
static void count(_Atomic uint32_t *counter)
{
    atomic_store_explicit(counter,atomic_load_explicit(counter,memory_order_relaxed)+1,memory_order_relaxed);
}
/* A terminal controller state must wake main as well as any worker reading LE events. */
static void wake_reader(int terminal)
{
    TaskHandle_t r=atomic_load_explicit(&ble.reader,memory_order_seq_cst);
    if(!r||terminal)os_application_wake_main();
    if(r&&(!terminal||r!=os_application_main_task()))os_application_wake_task(r);
}
static void publish(uint32_t state)
{
    if(state==SS_BLUETOOTH_READY){
        bt.status.le_acl_length=ble.le.acl_length;
        bt.status.le_acl_packets=(uint16_t)ble.le.acl_capacity;
        bt.ready=bt.status;
    }
    if(state==SS_BLUETOOTH_FAILED)os_classic_failed();
    atomic_store_explicit(&bt.state,state,memory_order_seq_cst);
    if(state==SS_BLUETOOTH_READY)os_service_ready(OS_SERVICE_BLUETOOTH);
    else if(state==SS_BLUETOOTH_FAILED)os_service_absent(OS_SERVICE_BLUETOOTH);
    if(state==SS_BLUETOOTH_FAILED)wake_reader(1);
    else os_application_wake_main();
}
static void note(enum fault f,uint32_t detail)
{
    if(!bt.noted){bt.noted=1;bt.status.fault=f;bt.status.fault_detail=detail;}
}

/* --- the module ---------------------------------------------------------------------------------------------------- */
extern struct board_radio *os_board_radio(void);
/* The radio is healthy and its firmware has started with the Bluetooth patch applied. */
static int module_ready(void)
{
    struct board_radio *r=os_board_radio();
    return r&&!atomic_load_explicit(&r->failed,memory_order_acquire)&&!r->platform.fault&&!r->station.fault&&
        r->station.firmware.state==AIC8800_FW_START_CONFIRMED&&r->station.firmware.bt_patch_applied;
}
/* H4's binding check, before every transport step: the module still runs and the port is still this lifetime's. */
static int binding_current(void *context,uint64_t firmware,uint64_t uart)
{
    (void)context;
    return firmware==1&&uart==bt.clock.id&&atomic_load_explicit(&bt.live,memory_order_acquire)&&module_ready();
}

static int synchronous_current(void *context, const struct bt_h4_binding *binding,
                               uint64_t generation, uint64_t latency)
{
    const uint64_t irq = atomic_load_explicit(&bt.hfp_irq_at, memory_order_acquire);
    const uint64_t bound = atomic_load_explicit(&bt.hfp_irq_bound, memory_order_relaxed);
    if (!(context == &bt && binding == &bt.hci.transport.binding &&
          bt.hci.transport.deferred_irq && bt.uart.plan.mcr == 0x22u &&
          generation == binding->uart_generation && bound && latency == bt.hfp_latency_us &&
          binding_current(NULL, binding->firmware_generation, binding->uart_generation))) return 0;
    if (irq && now_us() - (irq - 1) > bound) {
        bt.hfp_irq_late = 1;
        return 0;
    }
    return 1;
}
unsigned os_bluetooth_irq_late(void) { return bt.hfp_irq_late; }

static int configure_synchronous(void)
{
    if (bt.uart.plan.fcr != A733_UART_FCR_HALF || !bt.uart.plan.actual_baud) return -1;
    /* Receive latency, from a controller event to its classification, has two parts.
     * Trigger: a 256-byte 8N1 FIFO with the half trigger and a four-character receive timeout interrupts within four
     * half-FIFO wire times (1280 bits each) of an event's first byte, even for a burst arriving just before successive
     * timeouts.
     * Service: the interrupt notifies the radio owner, which serves Bluetooth after its Wi-Fi pass. The bound is the
     * radio owner's supervision window (apps/os/os-services.h, task RADIO: 1 s), the time the supervisor allows the
     * owner between progress reports, which it makes after every pass; synchronous_current holds each interrupt to it.
     * The service may take that long:
     * automatic RTS/CTS (MCR 0x22, checked in synchronous_current) de-asserts rts_n while the FIFO is above its
     * trigger (A733 manual 18.10.9.9), so a late service holds the controller's bytes and loses none, and an overrun
     * would still be a line error. One half-FIFO wire time (410 us at 3.125 Mbaud) is not a bound the shared owner
     * keeps: an upload's Wi-Fi pass is longer (card boot 1797213785325101494-3bc74fdc).
     * bt_hci admits an incoming request only when the response timeout plus this latency is under the controller's
     * accept timeout (docs/bluetooth-config.md): 2 s plus about 1 s, under the 5 s default (Core 5.4 Vol 4 Part E
     * 7.3.14). */
    const uint64_t baud = bt.uart.plan.actual_baud;
    const uint64_t bits = 10u * (bt.uart.plan.fifo_bytes / 2u);
    const uint64_t trigger = 4u * ((bits * 1000000u + baud - 1) / baud);
    const uint64_t service = os_task_rows[OS_TASK_RADIO].window_us;
    bt.hfp_latency_us = trigger + service;
    atomic_store_explicit(&bt.hfp_irq_bound, service, memory_order_relaxed);
    const struct bt_hci_incoming_config configuration = {
        .service_generation = bt.hci.transport.binding.uart_generation,
        .receive_latency_us = bt.hfp_latency_us,
        .synchronous_audio = 1, .low_energy = ble_config != NULL,
        .current = synchronous_current, .context = &bt,
    };
    return bt_hci_configure_outgoing_audio(&bt.hci, &configuration, bt.identify_by);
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
    bt.rearm=0;
    if(bt.stage>=S_UART&&u->state==A733_UART_READY){
        int s;
        /* A controller left with open links after a stack fault keeps sending (an eSCO link every 7.5 ms), so the
         * receiver never drains. De-asserting RTS stops it at a character boundary; whatever it held is the module's
         * to discard when the radio powers it off. */
        s=a733_uart_hold_rx(u,1,now_us()+CALL_US);
        if(s!=A733_UART_READY||!settle(rx_stopped,wall)){note(F_CLOSE_LINE,0x200u|(uint32_t)s);bt.phase=RETAINED;return;}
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
        a733_mmio_dsb_sy();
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
        if(!restore_parent(d,limit)){note(F_CLOSE_CLOCK,1);bt.phase=RETAINED;return;}
        if(a733_clock_release(&providers.shared.clocks,&bt.clock,limit)!=A733_CLOCK_OK){note(F_CLOSE_CLOCK,0);bt.phase=RETAINED;return;}
    }
    bt.stage=S_NONE;bt.phase=CLOSED;
}
/* A controller that has served is started again: its Reset ends whatever state the fault left. One that never started, or
 * whose port cannot be closed, ends the service: the application sees SS_BLUETOOTH_FAILED and takes what is queued. */
static void fail(enum fault f,uint32_t detail)
{
    note(f,detail);
    teardown();
    if(bt.phase==CLOSED)ble.le.sending=0; /* the closed port reads no packet: each link can be freed */
    if(bt.phase==CLOSED&&bt.ready.ready_us&&!atomic_load_explicit(&bt.close_wanted,memory_order_acquire)){
        bt.phase=ENDING;bt.restart_at=now_us()+RESTART_US;
        /* A restart may fail before identification, or end during the delay.
         * Keep the reason for retrying but no identity or timing from the last start. */
        bt.status=(struct ss_bluetooth_status){.fault=bt.status.fault,.fault_detail=bt.status.fault_detail,
            .restarts=bt.status.restarts<UINT8_MAX?bt.status.restarts+1:UINT8_MAX};
    }
    /* Close admission even for terminal failure. A caller that saw READY
     * can still post a request and wakes the owner on leaving. */
    publish(SS_BLUETOOTH_STARTING);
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
/* PLL_PERI0 leaves and gate bits are from A733 UM 4.1.6.6, 4.1.6.249 and 4.1.6.258.
 * APB_UART uses the integer divider M in 4.1.6.69. The UART then divides by 16. */
static uint32_t faster_parent(uint32_t clock_hz)
{
    if(!clock_hz||clock_hz>APB_UART_MAX_HZ)return 0;
    const uint32_t pll=rd(CCU+0xa0);
    if(!a733_clock_peri0_valid(pll)||(rd(CCU+0xa8)&(1u<<31))||
       (rd(CCU+0xac)&((1u<<31)|(1u<<27)|(1u<<20))))return 0;
    const uint32_t gates=rd(CCU+0x1908),active=rd(CCU+0x1988);
    const unsigned n=((pll>>8)&255)+1,p2=((pll>>2)&7)+1;
    const uint32_t gates480=(1u<<8)|(1u<<7),gates600=(1u<<11)|(1u<<9);
    const uint32_t div480=480000000u/clock_hz,div600=600000000u/clock_hz;
    if(24u*n==480u*p2&&(gates&(gates480|(gates480<<16)))==(gates480|(gates480<<16))&&
       (active&(gates480<<16))==(gates480<<16)&&div480&&div480<=32&&div480*clock_hz==480000000u)
        return (4u<<24)|(div480-1u);
    if((gates&(gates600|(gates600<<16)))==(gates600|(gates600<<16))&&
       (active&(gates600<<16))==(gates600<<16)&&div600&&div600<=32&&div600*clock_hz==600000000u)
        return (3u<<24)|(div600-1u);
    return 0;
}
/* The local and parent claims exclude other native clients. Hardware may
 * still have an inherited console or other main UART with its clock enabled. */
static unsigned parent_setup(const struct a733_uart_port_data *d,uint32_t clock_hz)
{
    bt.inherited_parent=rd(d->parent_register);
    if((bt.inherited_parent&APB_UART_SELECT)||!a733_clock_ref24_valid(rd(OSC),rd(CCU)))return 1;
    if(clock_hz==24000000u)return 0;
    const uint32_t selection=faster_parent(clock_hz);
    if(!selection)return 2;
    for(unsigned i=0;i<A733_UART_PORT_COUNT;++i){
        const struct a733_uart_port_data *port=a733_uart_port_data(i);
        if(port->parent==A733_UART_PARENT_APB_UART&&(rd(port->bgr)&(port->gate|port->reset)))return 0x10u+i;
    }
    bt.selected_parent=selection;
    return update(d->parent_register,APB_UART_SELECT,selection)?0:3;
}
#define ABANDON(step,detail) do{fail((step),(detail));return;}while(0)
static void open_port(void)
{
    const struct a733_uart_port_data *d=a733_uart_port_data(PORT);
    const uint64_t limit=lease_now()+SETTLE_US,wall=now_us()+SETTLE_US;
    const uint32_t baud=os_board_radio()->station.firmware.config.bluetooth_baud;
    const int faster=baud!=AIC8800_BT_UART_VENDOR_BAUD;
    const uint32_t clock_hz=16u*baud;
    bt.status.open_us=now_us();
    record_pm2();
    if(!d||baud<AIC8800_BT_UART_VENDOR_BAUD||baud>AIC8800_BT_UART_MAX_VENDOR_BAUD)ABANDON(F_PARENT,baud);
    const a733_clock_mask_t shared=faster?A733_CLOCK_PERI0:A733_CLOCK_APB_UART;
    const a733_clock_mask_t exclusive=A733_CLOCK_UART1|(faster?A733_CLOCK_APB_UART:0);
    enum a733_clock_result c=A733_CLOCK_BUSY;
    while(c==A733_CLOCK_BUSY&&lease_now()<limit){
        c=a733_clock_acquire(&providers.shared.clocks,OWNER,shared,exclusive,limit,&bt.clock);
        if(c==A733_CLOCK_BUSY)delay_us(50);
    }
    if(c!=A733_CLOCK_OK)ABANDON(F_CLOCK,(uint32_t)c);
    bt.stage=S_CLOCK;
    /* The exclusive UART1 clock lease makes the port this owner's: whatever a boot stage left running in it is stopped,
     * gate closed and reset asserted, so the bring-up below starts it from its reset state. */
    if(!lock(limit))ABANDON(F_GATE,1);
    const uint32_t bgr=rd(d->bgr),both=d->gate|d->reset;
    const int closed=update(d->bgr,both,0);
    unlock();
    if(!closed)ABANDON(F_GATE,bgr);
    if(!gic_masked())ABANDON(F_GIC,0);
    bt.rearm=1;
    /* PG6 TX, PG7 RX, PG8 RTS, PG9 CTS on function 2 (pinctrl-sun60iw2.c:1573-1604) with the board's drive level 0
     * (10 mA) and no pull (sun60i-a733-orangepi-zero3w.dts:549-553), PM3 output low, PM4 input. */
    for(unsigned i=0;i<4;++i)
        bt.requests[i]=(struct a733_pin_request_banked){.bank=A733_PIN_G,.pin=6+i,.desired={.function=2,.pull=0,.drive=0}};
    bt.requests[4]=(struct a733_pin_request_banked){.bank=A733_PIN_M,.pin=PM3,
        .desired={.function=1,.pull=0,.drive=0},.output_value=0};
    bt.requests[5]=(struct a733_pin_request_banked){.bank=A733_PIN_M,.pin=PM4,.desired={.function=0,.pull=0,.drive=0}};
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
    const unsigned parent_error=parent_setup(d,clock_hz);
    int ok=!parent_error&&update(d->bgr,both,d->gate);
    unlock();
    if(parent_error)ABANDON(F_PARENT,parent_error);
    bt.stage=S_GATE;
    if(!ok)ABANDON(F_GATE,3);
    delay_us(10);
    if(!lock(limit))ABANDON(F_RESET,0);
    ok=update(d->bgr,both,both);
    unlock();
    bt.stage=S_RESET;
    if(!ok)ABANDON(F_RESET,rd(d->bgr));
    const struct a733_uart_format wire={PORT,8,2,0,1,clock_hz,baud,5000};
    bt.uart=(struct a733_uart){0};
    int s=a733_uart_begin(&bt.uart,&uart_ops,NULL,&wire,now_us()+CALL_US*5);
    if(s<0||s==A733_UART_FAULT)ABANDON(F_BEGIN,(uint32_t)s&0xff);
    bt.stage=S_UART;
    while(bt.uart.state==A733_UART_CONFIGURING)if(!settle(configured,wall))ABANDON(F_BEGIN,0x100u);
    if(bt.uart.state!=A733_UART_READY||bt.uart.plan.actual_baud!=baud)ABANDON(F_BEGIN,0x200u|(uint32_t)bt.uart.state);
    /* Whatever the controller sent before the port existed is not a frame boundary: empty the FIFOs first, as hciattach
     * does (hciattach.c:1242). */
    taskENTER_CRITICAL();
    s=a733_uart_flush(&bt.uart,now_us()+CALL_US);
    a733_mmio_dsb_sy();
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
    for(unsigned i=0;i<BT_HCI_BOOT_RX_RECORDS;++i)
        bt.boot_records[i].storage=(struct bt_h4_storage){bt.boot_packets[i],sizeof(bt.boot_packets[i])};
    bt.binding=(struct bt_h4_binding){.uart=&bt.uart,.firmware_generation=1,.uart_generation=bt.clock.id,
        .frame_timeout_us=COMMAND_US,.baud=bt.uart.plan.actual_baud,.current=binding_current,.context=NULL};
    atomic_store_explicit(&bt.live,1,memory_order_release);
    bt.identify_by=now_us()+IDENTIFY_US;
    if(bt_hci_init(&bt.hci,&bt.binding,bt.boot_records,BT_HCI_BOOT_RX_RECORDS,bt.identify_by,COMMAND_US)!=1)
        ABANDON(F_HCI_INIT,bt.hci.state);
    if(bt_h4_irq_enable(&bt.hci.transport,bt.identify_by)!=1)ABANDON(F_IRQ_ENABLE,bt.hci.transport.state);
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    bt_measure_setup(portGET_CORE_ID(),bt.uart.plan.actual_baud);
#endif
    bt.stage=S_IRQ;
    bt.phase=IDENTIFYING;
}

/* --- event queue --------------------------------------------------------------------------------------------------- */
/* A free entry for a data event. The reader's take advances tail before it counts the event as taken, so the count
 * never shows an entry free that the ring still holds. */
static int data_free(void){return ble.data_pushed-atomic_load_explicit(&ble.data_taken,memory_order_acquire)<ble.data_limit;}
/* The same, and when there is none, the reader's next take wakes the owner. */
static int data_room(void)
{
    if(data_free())return 1;
    ble.deferred=1;
    return 0;
}
/* The next entry, for the owner to fill before push. */
static struct ss_ble_event *slot(unsigned type,unsigned link)
{
    struct ss_ble_event *e=&ble.ring[atomic_load_explicit(&ble.head,memory_order_relaxed)%ble.capacity];
    memset(e,0,offsetof(struct ss_ble_event,data));
    e->offset=0;e->token=0;e->passkey=0;
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    e->received_ticks=0;
#endif
    e->type=(uint8_t)type;e->link=(uint8_t)link;
    return e;
}
/* Publish the filled entry. Data events have a free entry by data_room; link events and SCAN_DONE have their
 * reserved entries, each kind at most once at a time, so the ring never overflows. */
static void push(void)
{
    const unsigned head=atomic_load_explicit(&ble.head,memory_order_relaxed);
    struct ss_ble_event *e=&ble.ring[head%ble.capacity];
    const unsigned used=head-atomic_load_explicit(&ble.tail,memory_order_acquire);
    if(used>=ble.capacity){note(F_QUEUE,e->type);return;}
    if(e->type==SS_BLE_EVENT_SCAN_REPORT||e->type==SS_BLE_EVENT_SCAN_DONE){e->dropped=ble.dropped;ble.dropped=0;}
    if(data_kind(e->type))++ble.data_pushed;
    atomic_store_explicit(&ble.head,head+1,memory_order_seq_cst);
    if(used+1>atomic_load_explicit(&bt.counts.events_max,memory_order_relaxed))
        atomic_store_explicit(&bt.counts.events_max,used+1,memory_order_relaxed);
    ble.pushed=1;
}
/* A link event, once its kind is not already queued. */
static int link_event(unsigned i,unsigned kind,unsigned type,struct ss_ble_event **e)
{
    struct link *k=link_at(i);
    if(atomic_load_explicit(&k->queued,memory_order_acquire)&kind){ble.deferred=1;return 0;}
    atomic_fetch_or_explicit(&k->queued,kind,memory_order_acq_rel);
    *e=slot(type,i);
    return 1;
}

static int security_event(unsigned link,const struct bt_le_security_event *event)
{
    if(!link_at(link)->connected_queued)return 0;
    const unsigned kind=event->type==SS_BLE_EVENT_ENCRYPTED?K_ENCRYPTED:
                        event->type==SS_BLE_EVENT_BONDED?K_BONDED:K_PROMPT;
    struct ss_ble_event *e;
    if(!link_event(link,kind,event->type,&e))return 0;
    e->status=(uint16_t)event->status;e->security=(uint8_t)event->level;e->restored=(uint8_t)event->restored;
    e->token=event->token;e->passkey=event->passkey;
    e->address_type=event->saved?event->saved->address_type:0;
    if(event->saved)memcpy(e->address,event->saved->address,6);
    else memset(e->address,0,6);
    if(event->record){e->length=sizeof(*event->record);memcpy(e->data,event->record,e->length);}
    push();
    return 1;
}

/* --- scan ---------------------------------------------------------------------------------------------------------- */
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
enum { SC_FILTERED=1, SC_WITHHOLD };
static atomic_uint next_scan_measurement;
static atomic_bool scan_credit_hidden;
int ss_ble_measure_filtered_scan(unsigned withhold_enable_credit)
{
    atomic_store_explicit(&next_scan_measurement,withhold_enable_credit?SC_WITHHOLD:SC_FILTERED,memory_order_relaxed);
    return atomic_exchange_explicit(&scan_credit_hidden,false,memory_order_relaxed);
}
static atomic_bool fail_scan_disable;
void ss_ble_fail_scan_disable_once(void)
{
    atomic_store_explicit(&fail_scan_disable,true,memory_order_relaxed);
}
#endif
static void scan_done(unsigned status)
{
    struct ss_ble_event *e=slot(SS_BLE_EVENT_SCAN_DONE,0);
    e->status=(uint16_t)status;push();
    scan.step=SC_NONE;scan.awaiting=0;scan.end=0;
}
static void end_scan(void)
{
    if(atomic_exchange_explicit(&scan.wanted,0,memory_order_acq_rel)||scan.step!=SC_NONE)scan_done(0x1f);
}
static void scan_issue(void)
{
    uint8_t p[7]={0};size_t n=0;uint16_t op;
    const struct ss_ble_scan *s=&scan.request;
    switch(scan.step){
    case SC_PARAMS:
        op=0x200b;p[0]=s->active?1:0;
        p[1]=(uint8_t)s->interval;p[2]=(uint8_t)(s->interval>>8);p[3]=(uint8_t)s->window;
        p[4]=(uint8_t)(s->window>>8);n=7;
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
        /* Basic filtered scanning (Core Vol 4 Part E 7.8.10). Reset empties
         * the Filter Accept List and the fixture never adds a peer. */
        if(scan.measurement)p[6]=1;
#endif
        break;
    /* The controller's own duplicate filter thins a unique scan's reports; the host filter catches what it forgets. */
    case SC_ENABLE:op=0x200c;p[0]=1;p[1]=s->unique?1:0;n=2;break;
    case SC_DISABLE:op=0x200c;p[0]=0;p[1]=0;n=2;break;
    default:return;
    }
    /* The command budget includes waiting for a credit. On acceptance
     * HCI takes over the same deadline. Until then only disable can
     * leave the controller scanning, so it requires recovery on failure. */
    const uint64_t now=now_us();
    if(!scan.end)scan.end=now+COMMAND_US;
    const int expired=now>=scan.end;
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    /* Only the owner touches credits. Hide them for this synchronous
     * admission check alone. Never withhold a disable command. */
    const unsigned credits=bt.hci.credits;
    const int withhold=!expired&&scan.measurement==SC_WITHHOLD&&scan.step==SC_ENABLE;
    if(withhold)bt.hci.credits=0;
#endif
    const int r=expired?-1:bt_hci_request(&bt.hci,op,p,n,scan.end);
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    if(withhold){
        bt.hci.credits=credits;
        if(credits&&!r)atomic_store_explicit(&scan_credit_hidden,true,memory_order_relaxed);
    }
#endif
    if(r<0){
        if(scan.step==SC_DISABLE)ABANDON(expired?F_DEADLINE:F_LINK,op);
        scan_done(0x1f);
    }else if(r==1){scan.end=0;scan.awaiting=1;scan.op=op;scan.tag=bt.hci.command_tag;}
}
static void scan_advance(void)
{
    if(scan.step==SC_NONE){
        if(!atomic_exchange_explicit(&scan.wanted,0,memory_order_acq_rel))return;
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
        scan.measurement=atomic_exchange_explicit(&next_scan_measurement,0,memory_order_relaxed);
#endif
        if(scan.request.unique)bt_unique_init(&scan.unique,ble_config->unique_storage,(size_t)ble_config->scan_unique*8u);
        scan.step=SC_PARAMS;
    }
    if(scan.awaiting)return;
    const unsigned stop=atomic_load_explicit(&scan.stop,memory_order_acquire);
    if(stop&&scan.step<=SC_ENABLE){scan_done(0);return;}
    if(scan.step==SC_SCANNING){
        if(!stop&&now_us()<scan.end)return;
        scan.step=SC_DISABLE;scan.end=0;
    }
    scan_issue();
}
/* Whether advertising data lists the UUID: AD structures of length, type and data; types 0x02 and 0x03 list 16-bit
 * UUIDs, 0x06 and 0x07 128-bit ones (Core Specification Supplement Part A 1.1). */
static int lists_uuid(const uint8_t *d,unsigned n,const uint8_t *uuid,unsigned length)
{
    for(unsigned at=0;at+1<n&&d[at];at+=1u+d[at]){
        const unsigned size=d[at],type=d[at+1];
        if(at+1+size>n)return 0;
        const int match=length==2?(type==0x02||type==0x03):(type==0x06||type==0x07);
        if(!match)continue;
        for(unsigned u=at+2;u+length<=at+1+size;u+=length)if(!memcmp(d+u,uuid,length))return 1;
    }
    return 0;
}
/* One advertising report: the scan's filters, then a free entry, then the unique filter. */
static void report(const struct bt_h4_record *rec,unsigned event_type,unsigned address_type,const uint8_t *address,
                   const uint8_t *data,unsigned length,int8_t rssi)
{
    (void)rec;
    const struct ss_ble_scan *s=&scan.request;
    count(&bt.counts.reports_received);
    if((s->min_rssi!=-128&&rssi<s->min_rssi)||(s->match_address&&(address_type!=s->address_type||memcmp(address,s->address,6)))||
       (s->uuid_length&&!lists_uuid(data,length,s->uuid,s->uuid_length))){count(&bt.counts.reports_filtered);return;}
    if(!data_free()){++ble.dropped;count(&bt.counts.reports_dropped);return;}
    if(s->unique){
        /* A scan response is keyed apart from its advertiser's advertisement: address type bit 2. */
        const int added=bt_unique_add(&scan.unique,(uint8_t)(address_type|(event_type==4?4u:0u)),address);
        if(!added){count(&bt.counts.reports_repeated);return;}
        if(added<0)count(&bt.counts.reports_unfiltered);
    }
    struct ss_ble_event *e=slot(SS_BLE_EVENT_SCAN_REPORT,0);
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    e->received_ticks=rec->received_ticks;
#endif
    e->event_type=(uint8_t)event_type;e->address_type=(uint8_t)address_type;memcpy(e->address,address,6);
    e->rssi=rssi;e->length=(uint16_t)length;memcpy(e->data,data,length);
    push();count(&bt.counts.reports_queued);
}
/* LE Advertising Report (LE Meta 0x3e, subevent 0x02): Num_Reports reports of event type, address type, address, data
 * length, data and RSSI, in sequence; data is 0 to 31 bytes (Vol 4 Part E 7.7.65.2). Malformed: -1. */
static int le_reports(const struct bt_h4_record *rec,unsigned n)
{
    const uint8_t *p=rec->storage.bytes;
    if(n<2||!p[3])return -1;
    const unsigned count=p[3];
    unsigned at=4;
    for(unsigned i=0;i<count;++i){
        if(at+9>n+2||p[at+8]>31)return -1;
        at+=10+p[at+8];
        if(at>n+2)return -1;
    }
    if(at!=n+2)return -1;
    at=4;
    for(unsigned i=0;i<count;++i){
        const unsigned length=p[at+8];
        report(rec,p[at],p[at+1],p+at+2,p+at+9,length,(int8_t)p[at+9+length]);
        at+=10+length;
    }
    return 1;
}
/* One owned event: 1 taken by the scan, -1 not the scan's. */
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
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
        /* Once the controller has stopped scanning, simulate a host dispatch
         * failure. No advertising reports are needed to wake the owner. */
        if(!status&&event==0x0e&&scan.step==SC_DISABLE&&
           atomic_exchange_explicit(&fail_scan_disable,false,memory_order_relaxed)){
            note(F_LINK,scan.op);
            return -2;
        }
#endif
        if(status&&scan.step==SC_DISABLE){
            note(F_LINK,(uint32_t)scan.op<<16|event<<8|status);
            scan_done(status);
            return -2;
        }
        if(status||scan.step==SC_DISABLE){scan_done(status);return 1;}
        if(scan.step==SC_PARAMS)scan.step=SC_ENABLE;
        else if(scan.step==SC_ENABLE){scan.end=now_us()+(uint64_t)scan.request.duration_ms*1000u;scan.step=SC_SCANNING;}
        return 1;
    }
    if(scan.step!=SC_NONE&&event==0x3e&&n>=1&&p[2]==0x02)return le_reports(rec,n);
    return -1;
}

/* Legacy advertising uses one controller set (Vol 4 Part E 7.8.5–7.8.9). */
static void adv_event(unsigned type,unsigned status)
{
    struct ss_ble_event *e=slot(type,ADV_NO_LINK);
    e->status=(uint16_t)status;
    push();
}
static void link_totals(const struct bt_le_link *l,struct link_counts *s);
static int link_prepare(unsigned i)
{
    struct link *k=link_at(i);
    struct bt_le_link *l=&k->le;
    if(l->state==BT_LE_CLOSED){
        const struct bt_le_link before=*l;
        bt_le_link_free(&ble.le,i);
        if(l->state==BT_LE_FREE)link_totals(&before,&ble.totals);
    }
    if(l->state!=BT_LE_FREE)return 0;
    k->started=k->connected_queued=k->ended=k->request_reported=k->att_failed=k->overflow_reported=0;
    k->request_by=k->indication_by=0;k->deferred_op=0;
    atomic_store_explicit(&k->server_token,0,memory_order_release);
    atomic_store_explicit(&k->server_tx.action,SERVER_IDLE,memory_order_release);
    atomic_store_explicit(&k->indicating,0,memory_order_release);
    return 1;
}
static void adv_finish(unsigned status)
{
    if(adv.step<=ADV_ENABLE)adv_event(SS_BLE_EVENT_ADV_STARTED,status);
    if(adv.link!=ADV_NO_LINK){
        bt_le_accept_cancel(&ble.le);
        atomic_store_explicit(&link_at(adv.link)->phase,L_FREE,memory_order_release);
        adv.link=ADV_NO_LINK;
    }
    adv.step=ADV_IDLE;adv.awaiting=0;
    adv_event(SS_BLE_EVENT_ADV_DONE,status);
}
static void adv_advance(void)
{
    if(adv.step==ADV_IDLE){
        if(!atomic_exchange_explicit(&adv.wanted,0,memory_order_acq_rel))return;
        adv.step=ADV_PARAMS;adv.connected=0;adv.stopping=0;
    }
    if(atomic_exchange_explicit(&adv.stop,0,memory_order_acq_rel)||bt.phase==CLOSING)adv.stopping=1;
    if(adv.awaiting)return;
    if(adv.stopping&&adv.step<=ADV_ENABLE){adv_finish(0x44);return;}
    if(adv.step==ADV_ACTIVE){
        if(!adv.stopping)return;
        adv.step=ADV_DISABLE;
    }
    if(adv.step==ADV_ENABLE&&adv.link!=ADV_NO_LINK&&ble.le.accepting!=adv.link){
        if(!link_prepare(adv.link))return;
        const int reserved=bt_le_accept(&ble.le,adv.link);
        if(reserved<0){adv_finish(0x0c);return;}
        if(!reserved)return;
    }
    const struct ss_ble_advertising *a=&adv.request;
    uint8_t p[1+SS_BLE_ADV_DATA_MAX]={0};
    uint16_t op;size_t n;
    switch(adv.step){
    case ADV_PARAMS:
        op=0x2006;n=15;
        p[0]=(uint8_t)a->interval_min;p[1]=(uint8_t)(a->interval_min>>8);
        p[2]=(uint8_t)a->interval_max;p[3]=(uint8_t)(a->interval_max>>8);
        p[4]=a->connectable?0:(a->scan_length?2:3); /* ADV_IND, ADV_SCAN_IND, ADV_NONCONN_IND */
        p[13]=7; /* all primary advertising channels, public address and no filter accept list */
        break;
    case ADV_DATA:
        op=0x2008;n=sizeof(p);p[0]=a->length;memcpy(p+1,a->data,a->length);break;
    case ADV_SCAN_RESPONSE:
        op=0x2009;n=sizeof(p);p[0]=a->scan_length;memcpy(p+1,a->scan_response,a->scan_length);break;
    case ADV_ENABLE:case ADV_DISABLE:
        op=0x200a;n=1;p[0]=adv.step==ADV_ENABLE;break;
    default:return;
    }
    const int sent=bt_hci_request(&bt.hci,op,p,n,now_us()+COMMAND_US);
    if(sent<0){
        if(adv.step==ADV_DISABLE)ABANDON(F_LINK,(uint32_t)op<<16|0x1fu);
        adv_finish(0x1f);
    }
    if(sent==1){adv.awaiting=1;adv.op=op;adv.tag=bt.hci.command_tag;}
}
static int adv_record(const struct bt_h4_record *rec)
{
    const uint8_t *p=rec->storage.bytes;
    if(!adv.awaiting||rec->type!=4||rec->length<6||rec->tag!=adv.tag)return -1;
    unsigned status;
    if(p[0]==0x0e&&le16(p+3)==adv.op)status=rec->length==6?p[5]:0x1f;
    else if(p[0]==0x0f&&le16(p+4)==adv.op)status=p[2]?p[2]:0x1f;
    else return -1;
    adv.awaiting=0;
    if(adv.step==ADV_DISABLE){
        /* 0x0c (Command Disallowed): a racing connection already disabled advertising. */
        if(status&&status!=0x0c){note(F_LINK,(uint32_t)adv.op<<16|(uint32_t)p[0]<<8|status);return -2;}
        adv_finish(0);
    }else if(status)adv_finish(status);
    else if(adv.step==ADV_ENABLE){
        adv.step=ADV_ACTIVE;
        adv_event(SS_BLE_EVENT_ADV_STARTED,0);
        if(adv.connected)adv.step=ADV_DISABLE;
    }else ++adv.step;
    return 1;
}
static void adv_connected(void)
{
    adv.link=ADV_NO_LINK;adv.connected=1;
    /* Legacy completion has no advertising set identifier. Disable also when it may belong to a
     * procedure whose stop completed before the event arrived. Disabling an inactive set is valid. */
    if(adv.step==ADV_ACTIVE)adv.step=ADV_DISABLE;
}

/* --- configuration ------------------------------------------------------------------------------------------------- */
/* The application's declaration: at least one role, link and event, an ATT_MTU of 23 to 517, and
 * storage of the sizes the declaration macro gives. */
static int declaration_valid(void)
{
    const struct ss_ble *d=ble_config;
    if(!d)return 0;
    const size_t need=offsetof(struct link,le)+sizeof(struct bt_le_link)+BT_LE_LINK_BUFFERS(d->links,d->att_mtu);
    return d->roles&&!(d->roles&~(SS_BLE_CENTRAL|SS_BLE_PERIPHERAL))&&d->links&&d->links<=0xffu&&d->events&&
        d->security<=1u&&d->events<=UINT32_MAX-(SS_BLE_LINK_EVENTS+SS_BLE_SECURITY_EVENTS*d->security)*d->links-3u&&
        d->att_mtu>=23&&d->att_mtu<=SS_BLE_ATT_MTU_MAX&&
        d->link_bytes>=need&&!(d->link_bytes&15u)&&d->link_storage&&!((uintptr_t)d->link_storage&15u)&&
        d->event_storage&&(!d->scan_unique||d->unique_storage)&&
        (!(d->roles&SS_BLE_PERIPHERAL)||(d->attribute_count&&d->ccc_storage))&&
        (!d->security||(d->io<=SS_BLE_KEYBOARD_DISPLAY&&d->security_storage&&
                        !((uintptr_t)d->security_storage&15u)&&(!d->bonds||(d->bond_storage&&
                        (!d->attribute_count||d->bond_ccc)))))&&
        (!d->attribute_count||d->ccc_storage)&&bt_gatts_validate(d->attributes,d->attribute_count);
}
/* LE's part of a received record, before the Classic host's: 1 taken, 0 not LE's, -1 fault. The fault is noted here, and
 * the port closes once the record's dispatcher has returned. */
static int le_take(void *context,const struct bt_h4_record *r)
{
    (void)context;
    if(!ble.declared)return 0;
    int taken=scan_record(r);
    if(taken==-1)taken=adv_record(r);
    if(taken==-2)return -1;
    if(taken==-1){
        if(ble_config->security&&bt_le_security_record(&ble.security,r,now_us()))taken=1;
        else taken=bt_le_record(&ble.le,r);
        /* The refused command and its status when there is one, else the record's type and event code. */
        if(taken==-2){
            note(F_LINK,ble.le.fault_detail?ble.le.fault_detail
                       :(uint32_t)r->type<<8|(r->type==4?r->storage.bytes[0]:0u));
            return -1;
        }
        if(ble_config->security&&taken==1&&r->type==4&&r->length==21&&
           r->storage.bytes[0]==0x3e&&r->storage.bytes[2]==1)
            for(unsigned i=0;i<ble.le.count;++i)
                if(link_at(i)->le.state==BT_LE_CONNECTED)bt_le_security_connect(&ble.security,i);
        if(adv.step!=ADV_IDLE&&adv.link!=ADV_NO_LINK&&link_at(adv.link)->le.state==BT_LE_CONNECTED){
            if(bt.phase==CLOSING)(void)bt_le_disconnect(&ble.le,adv.link);
            adv_connected();
        }
    }
    return taken==1;
}
static void le_prepare(void *context){(void)context;if(ble.declared)bt_le_sent(&ble.le);}
static int le_owns(void *context,uint16_t handle){(void)context;return ble.declared&&bt_le_owns(&ble.le,handle);}
static const struct bt_acl_le_ops le_host={le_prepare,le_take,le_owns};
/* After identification: the event mask, then, for an application that declares Bluetooth LE use, the LE setup
 * (bt_le_init). The mask is the specification's default (bits 0 to 44) with LE Meta (bit 61) added, which LE events
 * need; Linux sets the same bit. */
static int install_receive_records(void);
static void configure(void)
{
    if(bt.mask_step==0){
        uint8_t mask[8]={0xff,0xff,0xff,0xff,0xff,0x1f,0x00,0x20};
        if(os_classic_selected()){
            if(bt.hci.state==BT_HCI_CONFIGURING)return;
            if(!bt.classic){
                if(!bt.hci.synchronous_ready){
                    const int installed=install_receive_records();
                    if(installed<0)ABANDON(F_SETUP,3);
                    if(!installed)return;
                    if(os_classic_hfp_selected()){
                        if(configure_synchronous()!=1)ABANDON(F_SETUP,4);
                        return;
                    }
                }
                if(os_classic_init(&bt.hci,OS_NO_DEADLINE_US)!=1)ABANDON(F_DECLARATION,2);
                if(ble_config&&os_classic_share(&le_host,ble_config->links)!=1)ABANDON(F_DECLARATION,1);
                bt.classic=1;
            }
            if(bt.hci.synchronous_ready){bt.mask_step=2;return;}
            os_classic_event_mask(mask);
        }
        if(ble_config&&ble_config->security)mask[5]|=0x80u; /* Encryption Key Refresh Complete */
        const int r=bt_hci_request(&bt.hci,0x0c01,mask,8,now_us()+COMMAND_US);
        if(r<0)ABANDON(F_SETUP,1);
        if(r==1){bt.mask_step=1;bt.mask_tag=bt.hci.command_tag;}
    }
    if(bt.mask_step==2&&!ble.declared&&ble_config){
        if(!declaration_valid())ABANDON(F_DECLARATION,0);
        /* The reader can still be draining events from the previous controller. */
        if(!ble.ring){
            for(unsigned i=0;i<ble_config->links;++i)memset(link_at(i),0,offsetof(struct link,le));
            ble.ring=ble_config->event_storage;ble.data_limit=ble_config->events;
            ble.capacity=ble_config->events+(SS_BLE_LINK_EVENTS+ble_config->security*SS_BLE_SECURITY_EVENTS)*ble_config->links+1u+
                         ((ble_config->roles&SS_BLE_PERIPHERAL)?2u:0u);
        }
        if(bt_le_init(&ble.le,&bt.hci,COMMAND_US,&link_at(0)->le,ble_config->link_bytes,ble_config->links,ble_config->att_mtu)!=1)
            ABANDON(F_SETUP,2);
        if(ble_config->security){
            ble.le.security=1;
            bt_le_security_init(&ble.security,&ble.le,ble_config,security_event);
        }
        ble.declared=1;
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
static int configured_done(void){return bt.mask_step==2&&(!ble_config||(ble.declared&&ble.le.state==BT_LE_IDLE));}
/* One receive batch can finish a partial frame in one byte, then hold a
 * three-byte H4 event for every three remaining bytes. UART1 uses 8N1 at the
 * configured controller rate (3.125 Mbaud by default, 205 us per 64 bytes and
 * 410 us per 128-byte FIFO trigger). The owner drains this batch before taking
 * more bytes. RTS protects the hardware FIFO during a service delay
 * independently of HCI packet credits. */
#define RECEIVE_RECORDS (1u+(BT_H4_BUDGET-1u)/3u)
static int install_receive_records(void)
{
    const unsigned count=RECEIVE_RECORDS;
    if(!bt.receive_records){
        /* Controller buffer lengths describe host TX. Include the entire
         * largest supported incoming L2CAP PDU even if the controller could
         * accept only smaller fragments in the other direction. */
        unsigned incoming=ble_config?BT_LE_PDU_MAX(ble_config->att_mtu)+4u:0;
        if(os_classic_selected()&&incoming<os_classic_receive_bytes())incoming=os_classic_receive_bytes();
        const size_t capacity=bt_hci_receive_capacity(&bt.hci,ble.le.acl_length,incoming);
        if(!capacity)return -1;
        bt.receive_records=os_owner_memory(count*(sizeof(*bt.receive_records)+capacity),0,OS_MEMORY_CACHED);
        if(!bt.receive_records)return -1;
        uint8_t *bytes=(uint8_t *)(bt.receive_records+count);
        for(unsigned i=0;i<count;++i)
            bt.receive_records[i].storage=(struct bt_h4_storage){bytes+i*capacity,capacity};
    }
    return bt_hci_use_receive(&bt.hci,bt.receive_records,count);
}

/* --- links --------------------------------------------------------------------------------------------------------- */
static void set_params(struct ss_ble_params *to,const struct bt_le_params *from)
{*to=(struct ss_ble_params){from->interval_min,from->interval_max,from->latency,from->supervision};}
static uint8_t *link_ccc(unsigned i)
{
    return ble_config->ccc_storage?ble_config->ccc_storage+(size_t)i*ble_config->attribute_count:NULL;
}
static void put16(uint8_t *p,unsigned value)
{
    p[0]=(uint8_t)value;p[1]=(uint8_t)(value>>8);
}
static void store_value(const struct ss_ble_attribute *a,const uint8_t *data,uint16_t length)
{
    if(length)memcpy(a->data,data,length);
    *a->length=length;
}
static int server_response(unsigned i,const uint8_t *p,size_t n)
{
    if(!n)return 1;
    const int sent=bt_le_send(&ble.le,i,BT_LE_CID_ATT,1,p,n);
    if(sent==1)count(&bt.counts.att_served);
    return sent==1;
}
/* Pipeline ATT client commands and server notifications across slots 0, 2 and
 * 3 while leaving slot 1 reserved for ATT responses and confirmations. */
static int send_att_client(unsigned i,const uint8_t *p,size_t n)
{
    static const unsigned slots[]={0,2,3};
    for(unsigned k=0;k<sizeof(slots)/sizeof(slots[0]);++k){
        const int sent=bt_le_send(&ble.le,i,BT_LE_CID_ATT,slots[k],p,n);
        if(sent)return sent;
    }
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    ++ble.slot_stalls;
#endif
    return 0;
}
static void server_confirmation(unsigned i,struct link *k)
{
    if(k->le.confirmed){
        k->le.confirmed=0;
        if(k->indication_by)k->indication_by=UINT64_MAX;
    }
    if(k->indication_by!=UINT64_MAX||!data_room())return;
    struct ss_ble_event *e=slot(SS_BLE_EVENT_INDICATED,i);
    e->handle=k->indication_handle;
    k->indication_by=0;
    atomic_store_explicit(&k->indicating,0,memory_order_release);
    push();
}
static int att_server(unsigned i,const uint8_t *p,size_t n)
{
    struct link *k=link_at(i);
    const unsigned op=p[0];
    if(op==0x1e)return 1; /* only the complete one-byte confirmation closes the transaction */
    const int request=!(op&0x40u);
    if(request){
        if(k->deferred_op)return 1; /* The peer may have only one request outstanding on this bearer. */
        if(!k->request_by)k->request_by=now_us()+ATT_TIMEOUT_US;
    }
    if(op==0x02&&n==3){
        uint8_t reply[3]={0x03};
        put16(reply+1,ble.le.att_mtu);
        if(!server_response(i,reply,sizeof(reply)))return 0;
        bt_gatt_peer_mtu(&k->gatt,le16(p+1));
        atomic_store_explicit(&k->mtu,k->gatt.mtu,memory_order_release);
        k->request_by=0;
        return 1;
    }
    struct bt_gatts_result *r=&ble.response;
    uint8_t *ccc=link_ccc(i);
    const unsigned security=bt_le_receive_security(&ble.le,i);
    bt_gatts_request(ble_config->attributes,ble_config->attribute_count,ccc,k->gatt.mtu,security,p,n,r);
    unsigned type;
    switch(r->action){
    case BT_GATTS_WRITE:type=SS_BLE_EVENT_WRITTEN;break;
    case BT_GATTS_CCC:type=SS_BLE_EVENT_SUBSCRIBED;break;
    case BT_GATTS_READ_DEFERRED:type=SS_BLE_EVENT_READ_REQUEST;break;
    case BT_GATTS_WRITE_DEFERRED:type=SS_BLE_EVENT_WRITE_REQUEST;break;
    default:
        if(!server_response(i,r->pdu,r->length))return 0;
        if(request)k->request_by=0;
        return 1;
    }
    if(!data_room())return 0;
    if(r->action==BT_GATTS_CCC&&ble_config->security&&
       ((k->le.large_used&2u)||!bt_le_security_ccc(&ble.security,i,r->handle,p[3],security)))return 0;
    if(!server_response(i,r->pdu,r->length))return 0;
    struct ss_ble_event *e=slot(type,i);
    e->handle=(uint16_t)r->handle;e->security=(uint8_t)security;
    if(type==SS_BLE_EVENT_WRITTEN||type==SS_BLE_EVENT_WRITE_REQUEST){
        e->length=(uint16_t)(n-3);
        if(e->length)memcpy(e->data,p+3,e->length);
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
        e->received_ticks=bt_le_receive_ticks(&ble.le,i);
#endif
    }
    if(type==SS_BLE_EVENT_WRITTEN){
        store_value(&ble_config->attributes[r->handle-1],p+3,e->length);
    }else if(type==SS_BLE_EVENT_SUBSCRIBED){
        ccc[r->handle-1]=p[3];
        e->handle=(uint16_t)(r->handle-1);e->status=p[3];
    }else{
        e->offset=(uint16_t)r->offset;
        if(!++ble.next_token)++ble.next_token;
        e->token=ble.next_token;k->deferred_op=(uint8_t)op;k->deferred_handle=e->handle;
        atomic_store_explicit(&k->server_token,e->token,memory_order_release);
        push();
        return 1;
    }
    if(request)k->request_by=0;
    push();
    return 1;
}
static void server_reply(unsigned i,struct link *k,struct server_request *w)
{
    if(!k->deferred_op||w->token!=atomic_load_explicit(&k->server_token,memory_order_relaxed)){
        atomic_store_explicit(&w->action,SERVER_IDLE,memory_order_release);
        return;
    }
    uint8_t *p=ble.response.pdu;
    const unsigned op=k->deferred_op;
    unsigned n=1;
    if(w->status){
        p[0]=1;p[1]=(uint8_t)op;
        put16(p+2,k->deferred_handle);p[4]=w->status;n=5;
    }else if(op==0x12)p[0]=0x13;
    else{
        p[0]=(uint8_t)(op+1);
        unsigned limit=k->gatt.mtu-1u;
        if(op==0x08){
            limit=k->gatt.mtu-4u;
            if(limit>253)limit=253;
            n=4;
            put16(p+2,k->deferred_handle);
        }
        const unsigned length=w->length<limit?w->length:limit;
        if(op==0x08)p[1]=(uint8_t)(length+2);
        if(length)memcpy(p+n,w->data,length);
        n+=length;
    }
    if(!data_room()||!server_response(i,p,n))return;
    struct ss_ble_event *e=slot(SS_BLE_EVENT_REPLIED,i);
    e->handle=k->deferred_handle;e->token=w->token;e->status=w->status;
    k->deferred_op=0;k->request_by=0;
    atomic_store_explicit(&k->server_token,0,memory_order_release);
    atomic_store_explicit(&w->action,SERVER_IDLE,memory_order_release);
    push();
}
static void server_update(unsigned i,struct link *k,struct server_request *w,unsigned action,uint64_t now)
{
    const int indicate=action==SERVER_INDICATE;
    const uint8_t bit=indicate?2:1;
    unsigned status=0;
    /* The value handle indexes the immediately following CCC in zero-based storage. */
    if(ble_config->attributes[w->handle-1].read_security>k->le.security)
        status=ble_config->attributes[w->handle-1].read_security==SS_BLE_AUTHENTICATED?0x05u:0x0fu;
    else if(!(link_ccc(i)[w->handle]&bit))status=0xfd; /* CCC improperly configured */
    else if(w->length>k->gatt.mtu-3u)status=0x0d;
    if((status||!indicate)&&!data_room())return;
    if(!status){
        uint8_t *p=ble.response.pdu;
        p[0]=indicate?0x1d:0x1b;
        put16(p+1,w->handle);
        if(w->length)memcpy(p+3,w->data,w->length);
        if(send_att_client(i,p,w->length+3u)!=1)return;
    }
    if(indicate&&!status){
        k->indication_handle=w->handle;k->indication_by=now+ATT_TIMEOUT_US;
    }else{
        struct ss_ble_event *e=slot(indicate?SS_BLE_EVENT_INDICATED:SS_BLE_EVENT_NOTIFIED,i);
        e->handle=w->handle;e->status=(uint16_t)status;
        if(indicate)atomic_store_explicit(&k->indicating,0,memory_order_release);
        push();
    }
    atomic_store_explicit(&w->action,SERVER_IDLE,memory_order_release);
}
/* One ATT PDU from the peer: 1 handled (release it), 0 it waits for a free entry or frame. The opcode's method bits
 * classify it (Vol 3 Part F 3.3.1): odd opcodes are responses, except notifications (0x1b) and indications (0x1d). */
static int att_in(unsigned i,const uint8_t *p,size_t n)
{
    struct link *k=link_at(i);
    if(!n)return 1;
    const unsigned op=p[0];
    if(op==0x1b||op==0x1d){
        if(n<3){count(&bt.counts.att_unexpected);return 1;}
        if(!data_room())return 0;
        if(op==0x1d){
            const uint8_t confirm=0x1e;
            const int q=bt_le_send(&ble.le,i,BT_LE_CID_ATT,1,&confirm,1);
            if(!q)return 0;
        }
        struct ss_ble_event *e=slot(op==0x1b?SS_BLE_EVENT_NOTIFICATION:SS_BLE_EVENT_INDICATION,i);
        e->handle=(uint16_t)le16(p+1);e->length=(uint16_t)(n-3);memcpy(e->data,p+3,n-3);
        e->security=(uint8_t)bt_le_receive_security(&ble.le,i);
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
        e->received_ticks=bt_le_receive_ticks(&ble.le,i);
#endif
        if(op==0x1b){e->dropped=k->le.overflow-k->overflow_reported;k->overflow_reported=k->le.overflow;}
        push();
        if(op==0x1b)count(&bt.counts.notifications);else count(&bt.counts.indications);
        return 1;
    }
    if(!(op&1u))return att_server(i,p,n);
    /* A response: the GATT client's, one event at a time while entries are free. */
    if(k->gatt.state!=BT_GATT_WAIT&&k->gatt.state!=BT_GATT_PARSE){count(&bt.counts.att_unexpected);return 1;}
    for(;;){
        if(!data_room())return 0;
        struct ss_ble_event *e=slot(0,i);
        const int r=bt_gatt_response(&k->gatt,p,n,e);
        if(r<0){count(&bt.counts.att_unexpected);return 1;}
        if(!r)break;
        e->link=(uint8_t)i;push();
    }
    if(k->gatt.state==BT_GATT_IDLE&&!k->connected_queued)
        atomic_store_explicit(&k->mtu,k->gatt.mtu,memory_order_release); /* the exchange has ended */
    return 1;
}
/* The link's last event: DISCONNECTED after CONNECTED, or CONNECTED with the failure. */
static void link_end(unsigned i)
{
    struct link *k=link_at(i);
    struct ss_ble_event *e;
    const unsigned kind=k->connected_queued?K_DISCONNECTED:K_CONNECTED;
    if(!link_event(i,kind,k->connected_queued?SS_BLE_EVENT_DISCONNECTED:SS_BLE_EVENT_CONNECTED,&e))return;
    unsigned status=k->le.reason?k->le.reason:k->le.status;
    if(!status)status=0x1f; /* Unspecified Error: never 0, which means success */
    e->status=(uint16_t)status;
    if(!k->connected_queued){e->address_type=k->le.peer_type;memcpy(e->address,k->le.peer,6);}
    else{set_params(&e->params,&k->le.current);e->token=k->le.timing_generation;}
    atomic_store_explicit(&k->server_token,0,memory_order_release);
    atomic_store_explicit(&k->gatt_busy,0,memory_order_release);
    atomic_store_explicit(&k->update_busy,0,memory_order_release);
    atomic_store_explicit(&k->phase,L_ENDED,memory_order_release);
    if(ble_config->security)bt_le_security_end(&ble.security,i);
    push();k->ended=1;
    if(k->connected_queued)--ble.open_links;
}
/* Add a freed link's counts to the totals. */
static void link_totals(const struct bt_le_link *l,struct link_counts *s)
{
    s->frames_in+=l->frames_in;s->frames_out+=l->frames_out;s->frames_dropped+=l->dropped;
    s->frames_overflow+=l->overflow;s->signal_replies+=l->signal_replies;s->smp_replies+=l->smp_replies;
}
static void link_connected(unsigned i)
{
    struct link *k=link_at(i);
    struct bt_le_link *l=&k->le;
    struct ss_ble_event *e;
    if(!link_event(i,K_CONNECTED,SS_BLE_EVENT_CONNECTED,&e))return;
    e->address_type=l->peer_type;memcpy(e->address,l->peer,6);set_params(&e->params,&l->current);
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    e->initial_interval=l->connected.interval_min;e->initial_latency=l->connected.latency;
#endif
    e->event_type=l->peripheral?SS_BLE_PERIPHERAL:SS_BLE_CENTRAL;
    e->token=l->timing_generation;
    e->mtu=(uint16_t)k->gatt.mtu;
    atomic_store_explicit(&k->mtu,k->gatt.mtu,memory_order_release);
    atomic_store_explicit(&k->phase,L_OPEN,memory_order_release);
    push();k->connected_queued=1;l->params_changed=0;count(&bt.counts.connections);++ble.open_links;
}
static int link_update_event(unsigned i,const struct bt_le_params *params,unsigned status,unsigned command,
                             unsigned method,uint32_t generation)
{
    struct ss_ble_event *e;
    if(!link_event(i,K_UPDATE_DONE,SS_BLE_EVENT_PARAM_UPDATE_DONE,&e))return 0;
    set_params(&e->params,params);e->status=(uint16_t)status;e->event_type=(uint8_t)command;
    e->offset=(uint16_t)method;e->token=generation;
    push();
    return 1;
}
/* The link's requests, received PDUs, GATT client, events and timers. */
static void link_service(unsigned i,uint64_t now)
{
    struct link *k=link_at(i);
    struct bt_le_link *l=&k->le;
    struct ss_ble_event *e;
    const unsigned want=atomic_load_explicit(&k->wanted,memory_order_acquire);
    if((want&W_CONNECT)&&link_prepare(i)){
        const int r=bt_le_connect(&ble.le,i,k->connect_type,k->connect_address,&k->connect_params,
                                  now+(uint64_t)k->connect_ms*1000u);
        if(r)atomic_fetch_and_explicit(&k->wanted,~W_CONNECT,memory_order_acq_rel);
        if(r<0){l->status=0x12;l->state=BT_LE_CLOSED;} /* Invalid HCI Command Parameters */
    }
    if(want&W_DISCONNECT){
        atomic_fetch_and_explicit(&k->wanted,~W_DISCONNECT,memory_order_acq_rel);
        if(l->state!=BT_LE_FREE&&l->state!=BT_LE_CLOSED)(void)bt_le_disconnect(&ble.le,i);
    }
    if(want&W_REPLY){
        const int r=l->state==BT_LE_CONNECTED?bt_le_param_reply(&ble.le,i,(int)k->reply_accept,
                                                                k->reply_given?&k->reply_params:0):-1;
        if(r){atomic_fetch_and_explicit(&k->wanted,~W_REPLY,memory_order_acq_rel);k->request_reported=0;}
    }
    if(want&W_UPDATE){
        const int expired=now>=k->update_by;
        const int r=expired?-1:bt_le_update_params(&ble.le,i,&k->connect_params,k->update_by);
        if(r){
            atomic_fetch_and_explicit(&k->wanted,~W_UPDATE,memory_order_acq_rel);
            if(r<0&&l->state==BT_LE_CONNECTED)
                (void)link_update_event(i,&l->current,expired?SS_BLE_PARAM_UPDATE_TIMEOUT:0x12,0xff,0,l->timing_generation);
        }
    }
    if(want&W_GATT){
        struct ss_ble_gatt_op op=k->op;op.data=k->op_data;
        /* A link that is ending reports DISCONNECTED instead. The one check that can fail here after the call's own is
         * a write longer than ATT_MTU - 3 after the peer lowered the ATT_MTU: Invalid Attribute Value Length. */
        const int r=l->state==BT_LE_CONNECTED?bt_gatt_start(&k->gatt,&op):-2;
        if(r)atomic_fetch_and_explicit(&k->wanted,~W_GATT,memory_order_acq_rel);
        if(r==-2)atomic_store_explicit(&k->gatt_busy,0,memory_order_release);
        if(r==-1){k->gatt.status=0x0d;k->gatt.state=BT_GATT_DONE;}
    }
    if(l->state==BT_LE_CONNECTED){
        if(!k->started){
            bt_gatt_init(&k->gatt,l->peripheral?BT_LE_ATT_MTU_DEFAULT:ble.le.att_mtu);
            k->gatt.own_mtu=ble.le.att_mtu;k->started=1;
            if(ble_config->attribute_count&&!ble_config->security)memset(link_ccc(i),0,ble_config->attribute_count);
        }
        if(l->peripheral&&!k->connected_queued)link_connected(i);
        if(ble_config->security)bt_le_security_step(&ble.security,i,now);
        if(l->state!=BT_LE_CONNECTED)return;
        server_confirmation(i,k);
        const unsigned tx=atomic_load_explicit(&k->server_tx.action,memory_order_acquire);
        if(tx==SERVER_REPLY)server_reply(i,k,&k->server_tx);
        /* Received PDUs, in order, while each finds what it needs. */
        for(size_t n;;){
            const uint8_t *p=bt_le_receive(&ble.le,i,&n);
            if(!p||!att_in(i,p,n))break;
            bt_le_receive_release(&ble.le,i);
        }
        size_t n;
        const uint8_t *request=bt_gatt_request(&k->gatt,&n);
        if(request&&send_att_client(i,request,n)==1){
            bt_gatt_sent(&k->gatt);k->att_by=now+ATT_TIMEOUT_US;
        }
        /* A read's value and the end of an operation (including Write Command
         * just queued above), which need no incoming PDU. */
        while((k->gatt.state==BT_GATT_VALUE||k->gatt.state==BT_GATT_DONE)&&data_room()){
            e=slot(0,i);
            if(bt_gatt_response(&k->gatt,0,0,e)!=1)break;
            if(e->type==SS_BLE_EVENT_GATT_DONE)atomic_store_explicit(&k->gatt_busy,0,memory_order_release);
            e->link=(uint8_t)i;push();
        }
        if((bt_gatt_waiting(&k->gatt)&&now>=k->att_by)||(k->request_by&&now>=k->request_by)||
           (k->indication_by&&now>=k->indication_by)){
            k->att_failed=1;(void)bt_le_disconnect(&ble.le,i);
            return;
        }
        if(tx==SERVER_NOTIFY||tx==SERVER_INDICATE)server_update(i,k,&k->server_tx,tx,now);
        if(!k->connected_queued&&k->gatt.state==BT_GATT_IDLE&&!k->gatt.exchanging)link_connected(i);
        if(k->connected_queued&&l->params_changed&&link_event(i,K_PARAMS,SS_BLE_EVENT_PARAMS_UPDATED,&e)){
            set_params(&e->params,&l->current);e->token=l->timing_generation;push();l->params_changed=0;
        }
        if(k->connected_queued&&l->transport_changed&&link_event(i,K_TRANSPORT,SS_BLE_EVENT_TRANSPORT,&e)){
            e->length=sizeof(l->transport);memcpy(e->data,&l->transport,e->length);
            e->token=l->timing_generation;push();l->transport_changed=0;
        }
        if(k->connected_queued&&l->request!=BT_LE_REQUEST_NONE&&!k->request_reported&&
           link_event(i,K_REQUEST,SS_BLE_EVENT_PARAM_REQUEST,&e)){
            set_params(&e->params,&l->request_params);push();k->request_reported=1;
        }
    }
    if(k->connected_queued&&l->update==BT_LE_UPDATE_DONE&&
       link_update_event(i,&l->update_result,l->update_status,l->update_command_status,l->update_method,l->update_generation))
        l->update=BT_LE_UPDATE_IDLE;
    if(l->state==BT_LE_CLOSED&&!k->ended&&l->update!=BT_LE_UPDATE_DONE)link_end(i);
}
static void links_advance(void)
{
    if(!ble.declared)return;
    if(atomic_load_explicit(&ble.set.action,memory_order_acquire)==SERVER_SET&&data_room()){
        store_value(&ble_config->attributes[ble.set.handle-1],ble.set.data,ble.set.length);
        struct ss_ble_event *e=slot(SS_BLE_EVENT_VALUE_SET,ADV_NO_LINK);
        e->handle=ble.set.handle;
        atomic_store_explicit(&ble.set.action,SERVER_IDLE,memory_order_release);
        push();
    }
    const uint64_t now=now_us();
    if(ble_config->security){
        bt_le_security_expire(&ble.security,now);
        void *const waiter=bt_le_security_serve(&ble.security);
        if(waiter)os_application_wake_task(waiter);
    }
    for(unsigned i=0;i<ble.le.count;++i)link_service(i,now);
    if(bt_le_advance(&ble.le,now)<0)ABANDON(F_LINK,2);
}
static void publish_counts(void)
{
    struct link_counts totals=ble.totals;
    for(unsigned i=0;i<ble.le.count;++i)link_totals(&link_at(i)->le,&totals);
#define TOTAL(name) atomic_store_explicit(&bt.counts.name,totals.name,memory_order_relaxed);
    BT_LINK_TOTALS(TOTAL)
#undef TOTAL
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    atomic_store_explicit(&ble.pacing_nocp_events,ble.le.nocp_events,memory_order_relaxed);
    atomic_store_explicit(&ble.pacing_nocp_packets,ble.le.nocp_packets,memory_order_relaxed);
    atomic_store_explicit(&ble.pacing_credit_stalls,ble.le.credit_stalls,memory_order_relaxed);
    atomic_store_explicit(&ble.pacing_slot_stalls,ble.slot_stalls,memory_order_release);
#endif
}

/* --- service ------------------------------------------------------------------------------------------------------- */
void os_bluetooth_irq(void)
{
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    bt_measure_interrupt();
#endif
    /* Serialize distributor access against rearm on the radio owner's core. */
    const UBaseType_t saved=taskENTER_CRITICAL_FROM_ISR();
    (void)gicv3_spi_mask(&bt.gic);
    const uint64_t irq=now_us();
    if(atomic_load_explicit(&bt.hfp_irq_bound,memory_order_relaxed))
        atomic_store_explicit(&bt.hfp_irq_at,irq+1,memory_order_release);
    atomic_store_explicit(&bt.irq_us,irq,memory_order_relaxed);
    atomic_fetch_or_explicit(&bt.pending,IRQ_PENDING,memory_order_release);
    taskEXIT_CRITICAL_FROM_ISR(saved);
    BaseType_t woken=pdFALSE;
    if(board.handles[BOARD_SLOT_RADIO])vTaskNotifyGiveFromISR(board.handles[BOARD_SLOT_RADIO],&woken);
    portYIELD_FROM_ISR(woken);
}
/* What changes when a step makes progress: the transport, the worker, the scan, the LE object and each link, and the
 * queue. */
static uint64_t progress(void)
{
    const struct bt_h4 *t=&bt.hci.transport;
    const struct bt_le *le=&ble.le;
    uint64_t h=t->next_serial;
    const uint64_t words[]={t->tx_offset,t->tx_length,t->staged,t->stage_offset,t->assembling,bt.hci.state,bt.hci.command,
        bt.hci.stage,bt.hci.command_tag,bt.classic?os_classic_progress():0,bt.phase,bt.mask_step,scan.step,scan.awaiting,adv.step,adv.awaiting,
        le->state,le->setup,le->awaiting,le->reject,ble.security.progress,
        le->sending,le->acl_credits,atomic_load_explicit(&ble.head,memory_order_relaxed)};
    for(unsigned i=0;i<sizeof(words)/sizeof(words[0]);++i)h=h*0x100000001b3u^words[i];
    if(ble.declared)for(unsigned i=0;i<le->count;++i){
        const struct link *k=link_at(i);
        const uint64_t w[]={k->le.state,k->le.want,k->le.tx_head,k->le.tx_tail,k->le.rx_used,k->le.rx_open,k->gatt.state,
            atomic_load_explicit(&k->wanted,memory_order_relaxed)};
        for(unsigned j=0;j<sizeof(w)/sizeof(w[0]);++j)h=h*0x100000001b3u^w[j];
    }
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
/* Only the radio owner writes these words. A concurrent reader can
 * sample each counter without taking a lock on the UART path. */
static void count_wait(struct irq_wait_counts *w,unsigned bin,uint32_t wait)
{
    uint32_t count=atomic_load_explicit(&w->bins[bin],memory_order_relaxed);
    atomic_store_explicit(&w->bins[bin],count+1,memory_order_relaxed);
    if(wait>atomic_load_explicit(&w->max_us,memory_order_relaxed))
        atomic_store_explicit(&w->max_us,wait,memory_order_relaxed);
}
/* Step the worker until a step changes nothing. Every record is taken at once: the scan drops reports without a free
 * entry, and the links keep received data in their stores or drop what the store has no room for, so the UART never
 * waits for the application. When something waits for the reader, the reader's next take wakes the owner; the last look comes after
 * that request, so a take between the two is not missed. */
static void serve(void)
{
    /* A task post can coincide with the IRQ. Only a pass that takes the
     * IRQ may rearm its line. An interrupt during this pass therefore
     * keeps its timestamp and wake for the next pass. */
    if(atomic_exchange_explicit(&bt.pending,0,memory_order_acquire)&IRQ_PENDING){
        bt.rearm=1;
        const uint64_t at=now_us(),irq=atomic_load_explicit(&bt.irq_us,memory_order_relaxed);
        const uint32_t wait=at>irq?(uint32_t)(at-irq<UINT32_MAX?at-irq:UINT32_MAX):0;
        unsigned bin=wait<2?0:31-(unsigned)__builtin_clz(wait);
        if(bin>SS_BLUETOOTH_IRQ_WAIT_BINS-1)bin=SS_BLUETOOTH_IRQ_WAIT_BINS-1;
        count_wait(&bt.irq_wait,bin,wait);
        if(atomic_load_explicit(&bt.hfp_irq_at,memory_order_relaxed))
            count_wait(&bt.hfp_wait,bin,wait);
    }
    atomic_store_explicit(&ble.blocked,0,memory_order_relaxed);
    a733_mmio_dsb_sy();
    /* Identification and configuration together are bounded like Linux's whole initialization (IDENTIFY_US). */
    const uint64_t bound=bt.phase==IDENTIFYING||bt.phase==CONFIGURING?bt.identify_by:OS_NO_DEADLINE_US;
    unsigned looked=0;
    for(;;){
        if(now_us()>=bound)ABANDON(F_DEADLINE,bt.hci.stage);
        const uint64_t before=progress();
        ble.deferred=0;
        if(bt.classic&&(bt.phase==OPEN||bt.phase==CLOSING)){
            /* The Classic host steps the controller and offers each record to LE first (le_take). The stack's state is
             * lost, not the port's: close the port as any failure does (fail), and the radio's power-off ends the
             * controller's links. */
            const int stepped=os_classic_step(BT_H4_BUDGET,bound);
            uint16_t changes,refreshes;
            os_classic_encryption_counts(&changes,&refreshes);
            atomic_store_explicit(&bt.counts.encryption_changes,changes,memory_order_relaxed);
            atomic_store_explicit(&bt.counts.encryption_refreshes,refreshes,memory_order_relaxed);
            if(stepped!=1)ABANDON(F_LINK,os_classic_fault_detail());
        }else{
            if(bt_hci_step(&bt.hci,BT_H4_BUDGET,bound)!=1)
                ABANDON(F_HCI,(uint32_t)bt.hci.transport.fault_reason<<16|(uint32_t)bt.hci.state<<8|bt.hci.stage);
            for(const struct bt_h4_record *r;(r=bt_hci_next(&bt.hci));){
                BT_MEASURE_BEGIN(measure);
                int taken=bt.phase==CONFIGURING?configure_record(r):0;
                if(!active())return;
                if(taken<=0&&(taken=le_take(NULL,r))<0)ABANDON(F_LINK,0);
                if(!taken)count(&bt.counts.unsolicited);
                if(bt_hci_release(&bt.hci,r->serial)!=1)ABANDON(F_RELEASE,0);
                bt_measure_record(measure,r->type,r->length,1);
            }
        }
        if(bt.phase==IDENTIFYING&&bt.hci.state==BT_HCI_IDENTIFIED){capture_identity();bt.phase=CONFIGURING;}
        if(bt.phase==CONFIGURING){configure();if(!active())return;}
        if(!bt.classic_closing){
            links_advance();
            if(!active())return;
        }
        if(bt.phase==CONFIGURING&&configured_done()){
            int installed=1;
            if(!bt.classic)
                installed=install_receive_records();
            if(installed<0)ABANDON(F_SETUP,3);
            if(installed==1){bt.status.ready_us=now_us();bt.phase=OPEN;publish(SS_BLUETOOTH_READY);}
        }
        if(ble.declared&&!bt.classic_closing&&(bt.phase==OPEN||bt.phase==CLOSING)){
            scan_advance();
            if(!active())return;
            adv_advance();
        }
        if(progress()!=before){looked=0;continue;}
        if(!ble.deferred||looked)break;
        atomic_store_explicit(&ble.blocked,1,memory_order_seq_cst);
        looked=1;
    }
    a733_mmio_dsb_sy();
    if(ble.declared)publish_counts();
    if(ble.pushed){ble.pushed=0;wake_reader(0);}
    /* A level still asserted after rearm interrupts again at once.
     * Keep the distributor propagation delay outside the critical section. */
    if(bt.rearm&&bt_h4_irq_ready(&bt.hci.transport)){
        const uint64_t bound=atomic_load_explicit(&bt.hfp_irq_bound,memory_order_relaxed);
        uint64_t rearm_by=0;
        if(bound){
            if(!synchronous_current(&bt,&bt.hci.transport.binding,
                bt.hci.transport.binding.uart_generation,bt.hfp_latency_us))ABANDON(F_SETUP,5);
            const uint64_t irq=atomic_exchange_explicit(&bt.hfp_irq_at,0,memory_order_acq_rel);
            rearm_by=(irq ? irq - 1 : now_us())+bound;
        }
        int r=0;
        for(unsigned tries=0;tries<100&&!r;++tries){
            if(rearm_by&&now_us()>=rearm_by)ABANDON(F_SETUP,5);
            taskENTER_CRITICAL();
            r=gicv3_spi_rearm(&bt.gic);
            if(r>0)bt.rearm=0;
            taskEXIT_CRITICAL();
            if(!r)delay_us(10);
        }
        if(rearm_by&&now_us()>rearm_by)ABANDON(F_SETUP,5);
        if(r<=0)ABANDON(F_GIC,(uint32_t)r|0x100u);
    }
}
/* ENDING: end the scan, the advertising and every link towards the application. 1 once it has taken each link's last event. */
static int links_ended(void)
{
    /* A status reader may hold the previous identity even without an LE declaration. */
    if(atomic_load_explicit(&bt.callers,memory_order_seq_cst))return 0;
    if(!ble.declared)return 1;
    atomic_store_explicit(&ble.blocked,1,memory_order_seq_cst); /* the reader's next take wakes the owner */
    end_scan();
    if(atomic_exchange_explicit(&adv.wanted,0,memory_order_acq_rel)){adv.step=ADV_PARAMS;adv_finish(0x1f);}
    else if(adv.step!=ADV_IDLE)adv_finish(0x1f);
    int all=1;
    for(unsigned i=0;i<ble.le.count;++i){
        struct link *k=link_at(i);
        const uint32_t phase=atomic_load_explicit(&k->phase,memory_order_acquire);
        if(phase==L_FREE)continue;
        all=0;
        if(phase==L_ENDED)continue;
        if((atomic_load_explicit(&k->wanted,memory_order_acquire)&W_CONNECT)&&!link_prepare(i))continue;
        atomic_store_explicit(&k->wanted,0,memory_order_release);
        if(k->le.state!=BT_LE_CLOSED){k->le.state=BT_LE_CLOSED;k->le.reason=0x1f;}
        link_end(i);
    }
    if(ble.pushed){ble.pushed=0;wake_reader(0);}
    return all;
}
/* What the failed start left, back to what the first one found. The queue's positions and the counts stay. */
static void forget_controller(void)
{
    if(ble.declared)for(unsigned i=0;i<ble.le.count;++i)link_totals(&link_at(i)->le,&ble.totals);
    ble.declared=0;
    bt.hci=(struct bt_hci){0};
    memset(bt.boot_records,0,sizeof(bt.boot_records));
    for(unsigned i=0;bt.receive_records&&i<RECEIVE_RECORDS;++i)
        bt.receive_records[i]=(struct bt_h4_record){.storage=bt.receive_records[i].storage};
    bt.clock=(struct a733_clock_token){0};
    bt.pins=(struct a733_pin_lease_banked){0};
    bt.mask_step=bt.classic=bt.classic_closing=bt.hfp_irq_late=bt.noted=bt.ended=0;
    atomic_fetch_and_explicit(&bt.pending,~IRQ_PENDING,memory_order_relaxed);
    atomic_store_explicit(&bt.hfp_irq_at,0,memory_order_relaxed);
    atomic_store_explicit(&bt.hfp_irq_bound,0,memory_order_relaxed);
}
/* Whether every link has closed. */
static int links_closed(void)
{
    if(!ble.declared)return 1;
    for(unsigned i=0;i<ble.le.count;++i){
        const enum bt_le_link_state s=link_at(i)->le.state;
        if(s!=BT_LE_FREE&&s!=BT_LE_CLOSED)return 0;
    }
    return 1;
}
static int bluetooth_idle(void)
{
    return links_closed()&&!ble.le.reject&&adv.step==ADV_IDLE&&!atomic_load_explicit(&adv.wanted,memory_order_acquire);
}
uint64_t os_bluetooth_next_deadline(uint64_t until);
static int bluetooth_due(void)
{
    if(atomic_load_explicit(&bt.pending,memory_order_acquire))return 1;
    const uint64_t deadline=os_bluetooth_next_deadline(UINT64_MAX);
    return deadline!=UINT64_MAX&&deadline<=now_us();
}
/* The Classic host's close, after LE's links have ended: it resets the controller, so LE sends nothing more. A close is a
 * stop's: its bound is the stop's. */
static void classic_close(void)
{
    const uint64_t stop=os_stop_deadline_us();
    bt.close_by=stop?stop:OS_NO_DEADLINE_US;
    bt.phase=CLOSING;bt.classic_closing=1;
    (void)os_classic_stop(bt.close_by);
    serve();
}
void os_bluetooth_poll(void)
{
    if(!wanted())return;
    const int closing=atomic_load_explicit(&bt.close_wanted,memory_order_acquire);
    switch(bt.phase){
    case WAITING:
        if(closing){bt.phase=CLOSED;break;}
        if(module_ready()){
            if(!declaration_pending()){bt.status.firmware_us=now_us();open_port();}
        }
        else{
            struct board_radio *r=os_board_radio();
            /* A bring-up that failed before there was a radio has only the service's state to show it. */
            if(os_service_failed(OS_SERVICE_RADIO)||
               (r&&(atomic_load_explicit(&r->failed,memory_order_acquire)||r->platform.fault||r->station.fault))){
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
            /* The links are disconnected first, for at most DISCONNECT_US. */
            if(!bluetooth_idle()){
                for(unsigned i=0;i<ble.le.count;++i)(void)bt_le_disconnect(&ble.le,i);
                bt.close_by=now_us()+DISCONNECT_US;bt.phase=CLOSING;serve();
            }else if(bt.classic)classic_close();
            else teardown();
        }else if(bluetooth_due()){
            const uint64_t due=os_bluetooth_next_deadline(UINT64_MAX),began=now_us();
            serve();
            /* A time that had passed and that no step took would pass for ever. */
            if(bt.phase==OPEN&&due<=began&&os_bluetooth_next_deadline(UINT64_MAX)==due)
                fail(F_DEADLINE,0x20000u|(bt.classic?os_classic_stage():0));
        }
        break;
    case CLOSING:
        serve();
        if(bt.phase!=CLOSING)break;
        if(bt.classic_closing){
            if(os_classic_stopped())teardown();
            else if(now_us()>=bt.close_by)fail(F_DEADLINE,0x10000u);
        }else if(bluetooth_idle()||now_us()>=bt.close_by){
            if(bt.classic)classic_close();
            else teardown();
        }
        break;
    default:break;
    }
    /* A fault may have consumed the last UART wake. End requests and arm the
     * restart before the shared owner sleeps, even when Wi-Fi is idle. */
    if(bt.phase==ENDING&&closing)bt.phase=CLOSED;
    if(bt.phase==ENDING){
        if(bt.classic&&os_classic_ended())bt.classic=0;
        bt.ended=links_ended()&&!bt.classic;
        if(bt.ended&&now_us()>=bt.restart_at){
            forget_controller();bt.phase=WAITING;
            os_bluetooth_poll();
            return;
        }
    }
    if(bt.phase==CLOSED||bt.phase==RETAINED){
        /* Only DEVICES requests close. WORK may have suspended a caller
         * inside a post, so report the port without waiting for or draining it. */
        if(!closing&&atomic_load_explicit(&bt.state,memory_order_acquire)==SS_BLUETOOTH_STARTING){
            /* Queue the last scan event before FAILED tells the reader to drain. */
            if(atomic_load_explicit(&bt.callers,memory_order_seq_cst))return;
            end_scan();
            if(!bt.status.fault)note(F_RADIO,1);
            publish(SS_BLUETOOTH_FAILED);
        }
        atomic_store_explicit(&bt.closed,bt.phase==CLOSED?1u:2u,memory_order_release);
    }
#ifdef SUNSTONE_SYSINFO_NET
    os_observe_bt(bt.phase,bt.phase==CLOSED?0:ble.open_links,bt.status.fault,bt.status.fault_detail,bt.status.restarts,now_us());
#endif
}
uint64_t os_bluetooth_next_deadline(uint64_t until)
{
    if(!wanted())return until;
    uint64_t next=until;
    if(bt.phase==WAKE_LOW&&bt.wake_at<next)next=bt.wake_at;
    if(bt.phase==CLOSING&&bt.close_by<next)next=bt.close_by;
    if(bt.phase==ENDING&&bt.ended&&bt.restart_at<next)next=bt.restart_at;
    if(active()){
        const uint64_t bound=bt.phase==IDENTIFYING||bt.phase==CONFIGURING?bt.identify_by:until;
        const uint64_t h4=bt_h4_deadline(&bt.hci.transport,bound<next?bound:next);
        if(h4&&h4<next)next=h4;
        if(bt.hci.command!=BT_HCI_IDLE&&bt.hci.command_deadline<next)next=bt.hci.command_deadline;
        if(!bt.classic_closing&&scan.end&&scan.end<next)next=scan.end;
        if(bt.classic)next=os_classic_deadline(next);
        if(ble.declared&&!bt.classic_closing){
            next=bt_le_next_deadline(&ble.le,next);
            if(ble_config->security&&ble.security.ecc.kind&&ble.security.ecc.deadline<next)next=ble.security.ecc.deadline;
            for(unsigned i=0;i<ble.le.count;++i){
                const struct link *k=link_at(i);
                if(k->le.state!=BT_LE_CONNECTED)continue;
                if((atomic_load_explicit(&k->wanted,memory_order_acquire)&W_UPDATE)&&k->update_by<next)
                    next=k->update_by;
                if(ble_config->security)next=bt_le_security_deadline(&ble.security,i,next);
                if(bt_gatt_waiting(&k->gatt)&&k->att_by<next)next=k->att_by;
                if(k->request_by&&k->request_by<next)next=k->request_by;
                if(k->indication_by&&k->indication_by<next)next=k->indication_by;
            }
        }
    }
    return next;
}
/* 1 closed, 0 still open, -1 retained: the radio's shutdown waits for 1 (apps/os/radio.c). */
int os_bluetooth_closed(void)
{
    if(!wanted())return 1;
    const unsigned c=atomic_load_explicit(&bt.closed,memory_order_acquire);
    return c==1?1:c==2?-1:0;
}

/* --- return -------------------------------------------------------------------------------------------------------- */
static enum os_quiesce_result quiesce_step(struct os_quiesce *q)
{
    atomic_store_explicit(&bt.close_wanted,1,memory_order_release);
    const int c=os_bluetooth_closed();
    if(c<0){
        uint32_t site=SUNSTONE_CRUMB_FAIL_SITE(BOARD), detail=0x140u|bt.status.fault;
        if(bt.classic&&bt.status.fault==F_LINK&&bt.status.fault_detail){
            detail=bt.status.fault_detail;
            const uint32_t wire=os_classic_fault_site();
            if(wire)site=(SUNSTONE_CRUMB_FAIL_BOARD<<12)|wire;
        }
        (void)os_quiesce_fault(q,site,detail,SUNSTONE_CRUMB_HERE());
        return OS_QUIESCE_FAULT;
    }
    if(c>0){os_quiesce_complete(q);return OS_QUIESCE_DONE;}
    if(board.handles[BOARD_SLOT_RADIO])xTaskNotifyGive(board.handles[BOARD_SLOT_RADIO]);
    return OS_QUIESCE_PENDING;
}
static struct os_quiesce bluetooth_quiesce={.owner=OS_QUIESCE_BLUETOOTH,.order=OS_QUIESCE_DEVICES,.step=quiesce_step};
/* UART1 (PG6..PG9) and the wake pins PM3 and PM4 join the pin manager's authority beside the radio's PG0..PG5, PM0 and
 * PM1, under the same PM latch record. The controller leases them when it opens its port. */
int os_bluetooth_pins(struct a733_pin_handoff *pins)
{
    if(!pins)return 0;
    pins->authorized[A733_PIN_G]|=0x3c0u;pins->authorized[A733_PIN_M]|=(1u<<PM3)|(1u<<PM4);
    return 1;
}
extern const struct ss_bluetooth_classic ss_bluetooth_classic __attribute__((weak));
int os_bluetooth_start(void)
{
    if(!os_quiesce_register(&bluetooth_quiesce))return 0;
    /* An application that declares Bluetooth in its image wants the controller from the start. */
    if(&ss_ble||&ss_bluetooth_classic||(&ss_bluetooth_runtime_declaration&&ss_bluetooth_runtime_declaration))bluetooth_open();
    return 1;
}
int ss_bluetooth_status(struct ss_bluetooth_status *status)
{
    if(!status)return 0;
    bluetooth_open();
    /* Reading STARTING must not post work to the idle owner. Otherwise pin
     * the ready identity just like a request (ble_enter). After FAILED
     * the owner no longer writes status. */
    if(atomic_load_explicit(&bt.state,memory_order_acquire)==SS_BLUETOOTH_STARTING){
        *status=(struct ss_bluetooth_status){0};return 1;
    }
    atomic_fetch_add_explicit(&bt.callers,1,memory_order_seq_cst);
    const uint32_t state=atomic_load_explicit(&bt.state,memory_order_seq_cst);
    if(state==SS_BLUETOOTH_STARTING)*status=(struct ss_bluetooth_status){0};
    else{
        memcpy(status,state==SS_BLUETOOTH_READY?&bt.ready:&bt.status,sizeof(*status));
        status->state=state;
#define SAMPLE(name) status->name=atomic_load_explicit(&bt.counts.name,memory_order_relaxed);
        BT_COUNTERS(SAMPLE)
#undef SAMPLE
    }
    atomic_fetch_sub_explicit(&bt.callers,1,memory_order_seq_cst);
    if(atomic_load_explicit(&bt.state,memory_order_seq_cst)==SS_BLUETOOTH_STARTING)wake_owner();
    return 1;
}
int ss_bluetooth_irq_wait(struct ss_bluetooth_irq_wait *wait)
{
    if(!wait)return 0;
    for(unsigned i=0;i<SS_BLUETOOTH_IRQ_WAIT_BINS;++i){
        wait->bins[i]=atomic_load_explicit(&bt.irq_wait.bins[i],memory_order_relaxed);
        wait->hfp_bins[i]=atomic_load_explicit(&bt.hfp_wait.bins[i],memory_order_relaxed);
    }
    wait->max_us=atomic_load_explicit(&bt.irq_wait.max_us,memory_order_relaxed);
    wait->hfp_max_us=atomic_load_explicit(&bt.hfp_wait.max_us,memory_order_relaxed);
    return 1;
}
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
int ss_bluetooth_measurement(struct ss_bluetooth_measurement *result)
{
    return result&&wanted()&&bt_measure_snapshot(result);
}
#endif

/* --- Bluetooth LE for the application (include/sunstone_ble.h) ----------------------------------------------------- */
int ss_bluetooth_declare(const struct ss_ble *le, const struct ss_bluetooth_classic *classic)
{
    if(xTaskGetCurrentTaskHandle()!=os_application_main_task()||
       !declaration_pending()||(!le&&!classic))return -1;
    bluetooth_open();
    os_classic_declaration=classic;
    ble_config=le;
    atomic_store_explicit(&declaration_ready,true,memory_order_release);
    wake_owner();
    return 1;
}
void os_classic_notify(void){wake_owner();}
/* The LE service runs: a valid declaration and a ready controller. 1 ready, 0 still starting, -1 never. */
static int ble_ready(void)
{
    if(!wanted()||declaration_pending()||!ble_config)return -1;
    const uint32_t state=atomic_load_explicit(&bt.state,memory_order_seq_cst);
    if(state==SS_BLUETOOTH_FAILED)return -1;
    return state==SS_BLUETOOTH_READY;
}
/* Every call that leaves a request for the owner holds this from its look at the state to its return. The owner leaves
 * READY first and then looks at callers, so either the call sees the restart or the restart waits for the call. */
static int ble_enter(void)
{
    atomic_fetch_add_explicit(&bt.callers,1,memory_order_seq_cst);
    return ble_ready();
}
static void ble_leave(const int *ready)
{
    (void)ready;
    atomic_fetch_sub_explicit(&bt.callers,1,memory_order_seq_cst);
    if(ble_ready()!=1)wake_owner();
}
#define BLE_CALL(ready) const int ready __attribute__((cleanup(ble_leave)))=ble_enter()
static void post(struct link *k,unsigned bit)
{
    atomic_fetch_or_explicit(&k->wanted,bit,memory_order_release);
    wake_owner();
}
static int connecting(void)
{
    for(unsigned i=0;i<ble_config->links;++i)
        if(atomic_load_explicit(&link_at(i)->phase,memory_order_acquire)==L_CONNECTING)return 1;
    return 0;
}
/* Take a free link for a new connection. A request that met the end of the last one is not its. */
static int link_claim(struct link *k)
{
    uint32_t free_=L_FREE;
    if(!atomic_compare_exchange_strong_explicit(&k->phase,&free_,L_CONNECTING,memory_order_acq_rel,memory_order_acquire))
        return 0;
    atomic_store_explicit(&k->wanted,0,memory_order_relaxed);
    atomic_store_explicit(&k->gatt_busy,0,memory_order_relaxed);
    atomic_store_explicit(&k->update_busy,0,memory_order_relaxed);
    return 1;
}
int ss_ble_scan(const struct ss_ble_scan *s)
{
    BLE_CALL(ready);
    if(ready<0||!(ble_config->roles&SS_BLE_CENTRAL)||!s||s->interval<4||s->interval>0x4000||s->window<4||
       s->window>s->interval||!s->duration_ms||
       (s->uuid_length&&s->uuid_length!=2&&s->uuid_length!=16)||(s->match_address&&s->address_type>3)||
       (s->unique&&!ble_config->scan_unique))return -1;
    if(!ready||connecting()||atomic_load_explicit(&adv.running,memory_order_acquire))return 0;
    uint32_t idle=0;
    if(!atomic_compare_exchange_strong_explicit(&scan.running,&idle,1,memory_order_acq_rel,memory_order_acquire))return 0;
    scan.request=*s;
    atomic_store_explicit(&scan.stop,0,memory_order_relaxed);
    atomic_store_explicit(&scan.wanted,1,memory_order_release);
    wake_owner();
    return 1;
}
int ss_ble_scan_stop(void)
{
    BLE_CALL(ready);
    if(ready!=1||!atomic_load_explicit(&scan.running,memory_order_acquire))return -1;
    atomic_store_explicit(&scan.stop,1,memory_order_release);
    wake_owner();
    return 1;
}
int ss_ble_advertise(const struct ss_ble_advertising *a)
{
    BLE_CALL(ready);
    if(ready<0||!(ble_config->roles&SS_BLE_PERIPHERAL)||!a||a->connectable>1||a->interval_min<0x20||
       a->interval_min>a->interval_max||a->interval_max>0x4000||a->length>SS_BLE_ADV_DATA_MAX||
       a->scan_length>SS_BLE_ADV_DATA_MAX)return -1;
    if(!ready||atomic_load_explicit(&scan.running,memory_order_acquire)||connecting())return 0;
    unsigned idle=0;
    if(!atomic_compare_exchange_strong_explicit(&adv.running,&idle,1,memory_order_acq_rel,memory_order_acquire))return 0;
    unsigned reserved=ADV_NO_LINK;
    if(a->connectable){
        for(unsigned i=0;i<ble_config->links;++i){
            if(link_claim(link_at(i))){
                reserved=i;
                break;
            }
        }
        if(reserved==ADV_NO_LINK){
            atomic_store_explicit(&adv.running,0,memory_order_release);
            return 0;
        }
    }
    adv.link=reserved;adv.request=*a;
    atomic_store_explicit(&adv.stop,0,memory_order_relaxed);
    atomic_store_explicit(&adv.wanted,1,memory_order_release);
    wake_owner();
    return 1;
}
int ss_ble_advertise_stop(void)
{
    BLE_CALL(ready);
    if(ready!=1||!atomic_load_explicit(&adv.running,memory_order_acquire))return -1;
    atomic_store_explicit(&adv.stop,1,memory_order_release);
    wake_owner();
    return 1;
}
int ss_ble_connect(uint8_t address_type,const uint8_t address[6],const struct ss_ble_params *params,uint32_t timeout_ms,
                   unsigned *link)
{
    BLE_CALL(ready);
    if(ready<0||!(ble_config->roles&SS_BLE_CENTRAL)||!address||address_type>1||!timeout_ms||!link)return -1;
    const struct bt_le_params p=params?(struct bt_le_params){params->interval_min,params->interval_max,params->latency,
                                                             params->supervision}:DEFAULT_PARAMS;
    if(params&&(p.interval_min<6||p.interval_max>0x0c80||p.interval_min>p.interval_max||p.latency>0x01f3||
                p.supervision<0x000a||p.supervision>0x0c80||(uint32_t)p.supervision*4u<=(1u+p.latency)*(uint32_t)p.interval_max))
        return -1;
    if(!ready||atomic_load_explicit(&scan.running,memory_order_acquire)||
       atomic_load_explicit(&adv.running,memory_order_acquire)||connecting())return 0;
    for(unsigned i=0;i<ble_config->links;++i){
        struct link *k=link_at(i);
        if(!link_claim(k))continue;
        k->connect_type=address_type;memcpy(k->connect_address,address,6);k->connect_params=p;k->connect_ms=timeout_ms;
        *link=i;
        post(k,W_CONNECT);
        return 1;
    }
    return 0;
}
int ss_ble_disconnect(unsigned i)
{
    BLE_CALL(ready);
    if(ready!=1||i>=ble_config->links)return -1;
    struct link *k=link_at(i);
    const uint32_t phase=atomic_load_explicit(&k->phase,memory_order_acquire);
    if(phase!=L_CONNECTING&&phase!=L_OPEN)return -1;
    post(k,W_DISCONNECT);
    return 1;
}
int ss_ble_param_reply(unsigned i,int accept,const struct ss_ble_params *params)
{
    BLE_CALL(ready);
    if(ready!=1||i>=ble_config->links)return -1;
    struct link *k=link_at(i);
    if(atomic_load_explicit(&k->phase,memory_order_acquire)!=L_OPEN)return -1;
    if(atomic_load_explicit(&k->wanted,memory_order_acquire)&W_REPLY)return 0;
    k->reply_accept=accept!=0;k->reply_given=params!=0;
    if(params)k->reply_params=(struct bt_le_params){params->interval_min,params->interval_max,params->latency,
                                                    params->supervision};
    post(k,W_REPLY);
    return 1;
}
int ss_ble_update_params(unsigned i,const struct ss_ble_params *params,uint32_t timeout_ms)
{
    BLE_CALL(ready);
    if(ready!=1||i>=ble_config->links||!params||!timeout_ms)return -1;
    struct link *k=link_at(i);
    if(atomic_load_explicit(&k->phase,memory_order_acquire)!=L_OPEN)return -1;
    if(atomic_exchange_explicit(&k->update_busy,1,memory_order_acq_rel))return 0;
    k->connect_params=(struct bt_le_params){params->interval_min,params->interval_max,params->latency,
                                           params->supervision};
    k->update_by=now_us()+(uint64_t)timeout_ms*1000u;
    post(k,W_UPDATE);
    return 1;
}
int ss_ble_gatt(unsigned i,const struct ss_ble_gatt_op *op)
{
    BLE_CALL(ready);
    if(ready!=1||i>=ble_config->links)return -1;
    struct link *k=link_at(i);
    if(atomic_load_explicit(&k->phase,memory_order_acquire)!=L_OPEN||
       !bt_gatt_check(op,atomic_load_explicit(&k->mtu,memory_order_acquire)))return -1;
    uint32_t idle=0;
    if(!atomic_compare_exchange_strong_explicit(&k->gatt_busy,&idle,1,memory_order_acq_rel,memory_order_acquire))return 0;
    k->op=*op;
    if((op->kind==SS_BLE_WRITE||op->kind==SS_BLE_WRITE_COMMAND)&&op->length)memcpy(k->op_data,op->data,op->length);
    post(k,W_GATT);
    return 1;
}
static int server_claim(struct server_request *w)
{
    unsigned idle=SERVER_IDLE;
    return atomic_compare_exchange_strong_explicit(&w->action,&idle,SERVER_FILLING,
                                                    memory_order_acq_rel,memory_order_acquire);
}
static void server_post(struct server_request *w,unsigned action,const void *data,uint16_t length)
{
    w->length=length;
    if(length)memcpy(w->data,data,length);
    atomic_store_explicit(&w->action,action,memory_order_release);
    wake_owner();
}
static const struct ss_ble_attribute *value_attribute(unsigned handle)
{
    if(!handle||handle>ble_config->attribute_count)return NULL;
    const struct ss_ble_attribute *a=&ble_config->attributes[handle-1];
    return a->kind==SS_BLE_VALUE?a:NULL;
}
int ss_ble_gatt_set(uint16_t handle,const void *data,uint16_t length)
{
    BLE_CALL(ready);
    if(ready<0)return -1;
    const struct ss_ble_attribute *a=value_attribute(handle);
    if(!a||a->deferred||!a->length||length>a->capacity||(length&&!data))return -1;
    if(!ready||!server_claim(&ble.set))return 0;
    ble.set.handle=handle;
    server_post(&ble.set,SERVER_SET,data,length);
    return 1;
}
int ss_ble_gatt_reply(unsigned i,uint32_t token,uint8_t status,const void *data,uint16_t length)
{
    BLE_CALL(ready);
    if(ready!=1||i>=ble_config->links||!token||length>SS_BLE_VALUE_MAX||(length&&(!data||status)))return -1;
    struct link *k=link_at(i);
    if(atomic_load_explicit(&k->phase,memory_order_acquire)!=L_OPEN||
       atomic_load_explicit(&k->server_token,memory_order_acquire)!=token)return -1;
    struct server_request *w=&k->server_tx;
    if(!server_claim(w))return 0;
    w->token=token;w->status=status;
    server_post(w,SERVER_REPLY,data,length);
    return 1;
}
static int server_notify(unsigned i,uint16_t handle,const void *data,uint16_t length,unsigned action)
{
    BLE_CALL(ready);
    if(ready!=1||i>=ble_config->links||(length&&!data)||length>SS_BLE_VALUE_MAX)return -1;
    const struct ss_ble_attribute *a=value_attribute(handle);
    const uint8_t property=action==SERVER_INDICATE?SS_BLE_PROP_INDICATE:SS_BLE_PROP_NOTIFY;
    struct link *k=link_at(i);
    if(!a||!(a->properties&property)||atomic_load_explicit(&k->phase,memory_order_acquire)!=L_OPEN||
       length+3u>atomic_load_explicit(&k->mtu,memory_order_acquire))return -1;
    struct server_request *w=&k->server_tx;
    if(!server_claim(w))return 0;
    if(action==SERVER_INDICATE&&atomic_exchange_explicit(&k->indicating,1,memory_order_acq_rel)){
        atomic_store_explicit(&w->action,SERVER_IDLE,memory_order_release);
        return 0;
    }
    w->handle=handle;
    server_post(w,action,data,length);
    return 1;
}
int ss_ble_notify(unsigned i,uint16_t handle,const void *data,uint16_t length)
{
    return server_notify(i,handle,data,length,SERVER_NOTIFY);
}
int ss_ble_indicate(unsigned i,uint16_t handle,const void *data,uint16_t length)
{
    return server_notify(i,handle,data,length,SERVER_INDICATE);
}
int ss_ble_secure(unsigned i,enum ss_ble_security_level level)
{
    BLE_CALL(ready);
    if(ready!=1||i>=ble_config->links||!ble_config->security||level<SS_BLE_ENCRYPTED||level>SS_BLE_AUTHENTICATED||
       atomic_load_explicit(&link_at(i)->phase,memory_order_acquire)!=L_OPEN)return -1;
    const int r=bt_le_security_request(&ble.security,i,(unsigned)level);
    if(r==1)wake_owner();
    return r;
}
int ss_ble_security_reply(unsigned i,uint32_t token,int accept,uint32_t passkey)
{
    BLE_CALL(ready);
    if(ready!=1||i>=ble_config->links||!ble_config->security||(accept!=0&&accept!=1)||passkey>999999u||
       atomic_load_explicit(&link_at(i)->phase,memory_order_acquire)!=L_OPEN)return -1;
    const int r=bt_le_security_reply(&ble.security,i,token,(unsigned)accept,passkey);
    if(r==1)wake_owner();
    return r;
}
int ss_ble_pairable(int accept)
{
    BLE_CALL(ready);
    if(ready!=1||!ble_config->security)return -1;
    atomic_store_explicit(&ble.security.refuse,!accept,memory_order_release);
    return 1;
}
/* The single SDK caller owns the table between links. A new request publishes
 * the caller's writes to the radio owner through the link or advertising mailbox. */
static int bonds_idle(void)
{
    if(ble_ready()!=1||!ble_config->security||atomic_load_explicit(&adv.running,memory_order_acquire))return 0;
    for(unsigned i=0;i<ble_config->links;++i)
        if(atomic_load_explicit(&link_at(i)->phase,memory_order_acquire)!=L_FREE)return 0;
    return 1;
}
int ss_ble_bonds_clear(void)
{
    if(!bonds_idle())return -1;
    bt_le_security_clear(ble_config);
    return 1;
}
int ss_ble_bond_import(const struct ss_ble_bond_record *record)
{
    return record&&bonds_idle()?bt_le_security_import(ble_config,record):-1;
}
/* The owner reads the key table whenever a link connects or pairs, so it erases the key (links_advance) and the call waits for
 * it. The wait is outside BLE_CALL: a restart waits for the calls inside it, and the owner serves a request only between
 * its passes. A request that the owner does not serve, because the controller has gone, is taken back. */
static int bond_removal_done(void *context){(void)context;return bt_le_security_remove_finished(&ble.security);}
int ss_ble_bond_remove(unsigned address_type,const uint8_t address[6])
{
    {
        BLE_CALL(ready);
        if(ready!=1||!ble_config->security||!address)return -1;
        if(bt_le_security_remove_post(&ble.security,address_type,address,xTaskGetCurrentTaskHandle())!=1)return -1;
        wake_owner();
    }
    /* A caller above the radio owner lends it its priority until the removal ends (include/os_priority_order.h). */
    const int lent=os_owner_lend(board.handles[BOARD_SLOT_RADIO],OS_PRIORITY_BOARD_RADIO);
    int result;
    while(!(result=bt_le_security_remove_result(&ble.security))){
        if(ble_ready()!=1&&bt_le_security_remove_cancel(&ble.security)){os_owner_lend_end(lent);return -1;}
        (void)os_application_wait_ready(sunstone_deadline_now_us()+1000000u,bond_removal_done,NULL);
    }
    os_owner_lend_end(lent);
    return result==BT_LE_BOND_REMOVED?1:result==BT_LE_BOND_ABSENT?0:-1;
}
/* The reader owns the ring across restarts. Only os_application_wait_ready registers a sleeping task.
 * Order the first claim before checking head and the owner's push before checking reader. Otherwise
 * the owner could wake main while a new worker misses the event. */
static int event_reader(void)
{
    if(!wanted()||declaration_pending()||!ble_config)return 0;
    TaskHandle_t self=xTaskGetCurrentTaskHandle(),reader=atomic_load_explicit(&ble.reader,memory_order_relaxed);
    if(!reader)return atomic_compare_exchange_strong(&ble.reader,&reader,self);
    return reader==self;
}
void ss_ble_event_wake(void)
{
    /* Publish before looking up the reader, even if it has yet to register.
     * The predicate may run twice. Only the returning wait consumes this bit. */
    if(!atomic_exchange_explicit(&ble.reader_wake,1,memory_order_seq_cst))
        os_application_wake_task(atomic_load_explicit(&ble.reader,memory_order_seq_cst));
}
static int event_ready(void *context)
{
    (void)context;
    if(os_application_live()<0||atomic_load_explicit(&bt.close_wanted,memory_order_acquire))return -1;
    /* FAILED follows the last scan completion. Drain it before reporting the failure. */
    const int failed=ble_ready()<0;
    if(atomic_load_explicit(&ble.head,memory_order_seq_cst)!=atomic_load_explicit(&ble.tail,memory_order_relaxed))return 1;
    if(failed)return -1;
    return atomic_load_explicit(&ble.reader_wake,memory_order_seq_cst)?SS_BLE_WAKE_LOCAL:0;
}
int ss_ble_event_wait_until(uint64_t until_us)
{
    if(!event_reader())return -1;
    for(;;){
        const int expired=sunstone_deadline_now_us()>=until_us;
        const int ready=event_ready(NULL);
        if(ready==SS_BLE_WAKE_LOCAL)atomic_exchange_explicit(&ble.reader_wake,0,memory_order_acquire);
        if(ready||expired)return ready;
        if(os_application_wait_ready(until_us,event_ready,NULL)==SUNSTONE_DEADLINE_ERROR)return -1;
    }
}
int ss_ble_event(struct ss_ble_event *e)
{
    if(!e||!event_reader())return 0;
    const unsigned tail=atomic_load_explicit(&ble.tail,memory_order_relaxed);
    if(tail==atomic_load_explicit(&ble.head,memory_order_seq_cst))return 0;
    struct ss_ble_event *from=&ble.ring[tail%ble.capacity];
    *e=*from;
    if(e->type==SS_BLE_EVENT_BONDED&&e->length){
        volatile uint8_t *key=from->data;
        for(unsigned i=0;i<e->length;++i)key[i]=0;
    }
    atomic_store_explicit(&ble.tail,tail+1,memory_order_release);
    /* The entry is free; now its kind may be queued again. */
    struct link *k=e->link<ble_config->links?link_at(e->link):0;
    switch(e->type){
    case SS_BLE_EVENT_SCAN_DONE:atomic_store_explicit(&scan.running,0,memory_order_release);break;
    case SS_BLE_EVENT_ADV_DONE:atomic_store_explicit(&adv.running,0,memory_order_release);break;
    case SS_BLE_EVENT_ADV_STARTED:break;
    case SS_BLE_EVENT_CONNECTED:
        atomic_fetch_and_explicit(&k->queued,~K_CONNECTED,memory_order_acq_rel);
        if(e->status)atomic_store_explicit(&k->phase,L_FREE,memory_order_release);
        break;
    case SS_BLE_EVENT_DISCONNECTED:
        atomic_fetch_and_explicit(&k->queued,~K_DISCONNECTED,memory_order_acq_rel);
        atomic_store_explicit(&k->phase,L_FREE,memory_order_release);
        break;
    case SS_BLE_EVENT_PARAMS_UPDATED:atomic_fetch_and_explicit(&k->queued,~K_PARAMS,memory_order_acq_rel);break;
    case SS_BLE_EVENT_PARAM_REQUEST:atomic_fetch_and_explicit(&k->queued,~K_REQUEST,memory_order_acq_rel);break;
    case SS_BLE_EVENT_PASSKEY_DISPLAY:case SS_BLE_EVENT_PASSKEY_REQUEST:case SS_BLE_EVENT_NUMERIC_COMPARE:
        atomic_fetch_and_explicit(&k->queued,~K_PROMPT,memory_order_acq_rel);break;
    case SS_BLE_EVENT_ENCRYPTED:atomic_fetch_and_explicit(&k->queued,~K_ENCRYPTED,memory_order_acq_rel);break;
    case SS_BLE_EVENT_BONDED:atomic_fetch_and_explicit(&k->queued,~K_BONDED,memory_order_acq_rel);break;
    case SS_BLE_EVENT_TRANSPORT:atomic_fetch_and_explicit(&k->queued,~K_TRANSPORT,memory_order_acq_rel);break;
    case SS_BLE_EVENT_PARAM_UPDATE_DONE:
        atomic_fetch_and_explicit(&k->queued,~K_UPDATE_DONE,memory_order_acq_rel);
        atomic_store_explicit(&k->update_busy,0,memory_order_release);
        break;
    default:atomic_fetch_add_explicit(&ble.data_taken,1,memory_order_acq_rel);break;
    }
    if(atomic_exchange_explicit(&ble.blocked,0,memory_order_seq_cst))wake_owner();
    return 1;
}
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
int ss_ble_tx_pacing(struct ss_ble_tx_pacing *out)
{
    if(!out||ble_ready()!=1||!ble.declared)return 0;
    out->slot_stalls=atomic_load_explicit(&ble.pacing_slot_stalls,memory_order_acquire);
    out->nocp_events=atomic_load_explicit(&ble.pacing_nocp_events,memory_order_relaxed);
    out->nocp_packets=atomic_load_explicit(&ble.pacing_nocp_packets,memory_order_relaxed);
    out->credit_stalls=atomic_load_explicit(&ble.pacing_credit_stalls,memory_order_relaxed);
    return 1;
}
#endif
