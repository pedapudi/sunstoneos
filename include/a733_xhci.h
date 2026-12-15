/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_A733_XHCI_H
#define SUNSTONE_A733_XHCI_H
#include "device_memory_pool.h"
#include <stdint.h>

#ifndef SUNSTONE_USB_HOST_GENERIC
#define SUNSTONE_USB_HOST_GENERIC 0
#endif
#define A733_XHCI_TRANSFER_BYTES 4096u
/* No deadline: beyond any reading of the microsecond clock (the 24 MHz counter / 24), and still convertible back to
 * counter ticks without overflow. */
#define A733_XHCI_NO_DEADLINE (UINT64_MAX/24)
#define A733_XHCI_SERIAL_RING_TRBS 3u /* One pending TRB, a dequeue gap and a Link TRB. */
/* Hub tiers below the root port: USB 2.0 section 4.1.1 allows five hubs in
 * series, and the xHCI route string (section 6.2.2) holds five port nibbles. */
#define A733_XHCI_HUB_TIERS 5u
#define A733_XHCI_DMA_BUFFERS 1u /* Legacy bounce page per endpoint. */
#if SUNSTONE_USB_HOST_GENERIC
#include "a733_usb_memory.h"
/* Build parameters of the generic host. The arena header
 * (a733_usb_memory.h) sizes the parent lease from SUNSTONE_USB_HOST_DEVICES (at
 * most 127, the addresses of a USB bus; init also honours the controller's
 * MaxSlots) and SUNSTONE_USB_HOST_ENDPOINTS (EP0 included, at most 31). Each
 * record owns a context pair and, per endpoint, a ring page and a bounce page. */
#define A733_XHCI_ENDPOINTS 31u /* xHCI 1.2 section 6.2.2: context indices 1 to 31. */
#define A733_XHCI_PAGE 4096u
#define A733_XHCI_CONTEXT_PAGES 2u
#define A733_XHCI_DEVICE_BYTES A733_USB_RECORD_BYTES
#define A733_XHCI_CONTROL_BYTES A733_USB_CONTROL_BYTES
#define A733_XHCI_SCRATCH_PAGES 8u
#define A733_XHCI_SCRATCH_BASE A733_XHCI_CONTROL_BYTES
#define A733_XHCI_DEVICE_BASE A733_USB_RECORD_BASE
#define A733_XHCI_MEMORY_BYTES A733_USB_MEMORY_PARENT_BYTES
#define A733_XHCI_DATA_OFFSET A733_USB_MEMORY_DATA_OFFSET
#define A733_XHCI_DATA_BYTES A733_USB_MEMORY_DATA_BYTES
/* Records before the data pool, then records after it. */
#define A733_XHCI_HEAD_DEVICES A733_USB_HEAD_RECORDS
#define A733_XHCI_TAIL_BASE A733_USB_TAIL_BASE
#define A733_XHCI_DEVICES SUNSTONE_USB_HOST_DEVICES
_Static_assert(A733_XHCI_DEVICE_BASE<=A733_XHCI_DATA_OFFSET&&A733_XHCI_TAIL_BASE<=A733_XHCI_MEMORY_BYTES,"control pages precede the data pool");
#define A733_XHCI_DMA_ENDPOINTS (A733_XHCI_DEVICES*SUNSTONE_USB_HOST_ENDPOINTS)
#define A733_XHCI_DMA_SHARED (A733_XHCI_DMA_ENDPOINTS-A733_XHCI_DEVICES)
#define A733_XHCI_ISOCH_PACKET 4096u /* Page stride; service payload <=3072. */
#define A733_XHCI_ISOCH_BUFFERS (A733_XHCI_DATA_BYTES/A733_XHCI_ISOCH_PACKET)
#define A733_XHCI_ISOCH_MAX_TDS A733_USB_MAX_TRANSFER_TDS
#else
#define A733_XHCI_MEMORY_BYTES 131072u
#define A733_XHCI_ENDPOINTS 3u
#define A733_XHCI_DEVICES 3u
#define A733_XHCI_DMA_ENDPOINTS 7u
#define A733_XHCI_ISOCH_PACKET 512u
#define A733_XHCI_ISOCH_BUFFERS (A733_XHCI_TRANSFER_BYTES/A733_XHCI_ISOCH_PACKET)
#define A733_XHCI_ISOCH_MAX_TDS A733_XHCI_ISOCH_BUFFERS
#define A733_XHCI_DATA_OFFSET 0u
#define A733_XHCI_DATA_BYTES 0u /* No public DMA leases in the legacy profile. */
#endif

enum a733_xhci_result { A733_XHCI_PENDING,A733_XHCI_READY,A733_XHCI_BUSY,
    A733_XHCI_INVALID,A733_XHCI_RETAINED };
enum a733_xhci_event { A733_XHCI_ATTACH,A733_XHCI_REMOVE,A733_XHCI_TRANSFER };
struct a733_xhci_notice {
    enum a733_xhci_event kind;
    uint64_t generation;
    unsigned address,endpoint,bytes,result; /* result0 success,1 stall,2 failure. */
};
struct a733_xhci_ops {
    int (*now)(void *,uint64_t *);
    int (*current)(void *);
    /* Actual platform and current Type-C generation:1 live,0 busy,-1 lost.
     * Never substitute a constant authorization callback in a native image. */
    int (*live)(void *,uint64_t generation,uint64_t deadline);
    int (*read32)(void *,uint32_t,uint32_t *);
    int (*write32)(void *,uint32_t,uint32_t);
    int (*write64)(void *,uint32_t,uint64_t); /* Defined xHCI pointer registers only. */
    int (*barrier)(void *); /* Ordered coherent NC DMA visibility. */
    int (*outside)(void *,const void *,size_t);
    void (*notice)(void *,const struct a733_xhci_notice *);
};
struct a733_xhci_trb { uint32_t parameter_lo,parameter_hi,status,control; };
struct a733_xhci_endpoint {
    struct a733_xhci_trb *ring;
    uint8_t *bounce,*caller;
    uint64_t ring_pa,bounce_pa,pending_trb,deadline;
    unsigned number,address,packet,index,cycle,opened,configured,pending;
    unsigned ring_trbs;
    unsigned dma_pair; /* Shared ring and bounce page index plus one. */
    unsigned dma_active,dma_offset,dma_shared;
    unsigned kind,direction,length,aborted,transfer_type,interval,burst; /* pending:0 idle,1 queued,2 on ring,3 reset recovery,4 dequeue recovery,5 halted, recovery queued behind another endpoint's,6 isochronous TDs on ring,7 awaiting bulk clear,8 stop idle bulk,9 configure idle bulk,10 cancel: Stop Endpoint due,11 cancel: Stop Endpoint issued. */
    /* A recovery's caller result: cancel set by a733_xhci_cancel (result 3, with cancel_bytes sent for OUT), error the
     * result of a TD that halted its endpoint (2 transaction error or babble, 1 STALL), with cancel_bytes the bytes the
     * device moved before it. */
    unsigned cancel,error,cancel_bytes;
    unsigned quiet; /* The cancel came from TinyUSB's abort, which already completed the request: no notice follows. */
};
/* One root device and its hub descendants retain own EP0, contexts and
 * data rings; command/event rings remain controller-owned. A child of a
 * USB2 hub at tier 1 sits at tier 2; parent is the parent hub's slot and
 * route the xHCI route string (one port nibble per tier). */
struct a733_xhci_device {
    uint8_t *input,*device;
    uint64_t input_pa,device_pa,deadline;
    unsigned slot,address,pending_address,hardware_address,port_ready,speed;
    unsigned control_stage,control_length,control_in,evaluate_pending,address_status;
    unsigned configure_pending,command_mask,zero_retired,parent,parent_port,route,tier;
    unsigned hub,hub_ports,hub_ttt,hub_mtt,hub_configured;
    unsigned read_recovery; /* One bulk STALL admitted by a mounted READ10 owner. */
    unsigned recovering; /* Endpoint index+1 while reset/clear/dequeue is serialized. */
    /* Halted endpoints this attachment: the count, and the last one's completion code, endpoint address and endpoint
     * context state when its event arrived. */
    unsigned halts,halt_code,halt_endpoint,halt_state;
    unsigned detach,stopping; /* detach:1 stopping endpoints,2 disabling slot; stopping:endpoint index+1. */
    uint8_t setup[8];
#if SUNSTONE_USB_HOST_GENERIC
    struct a733_xhci_endpoint ep0,*endpoints;
    unsigned endpoint_count,endpoint_capacity;
#else
    struct a733_xhci_endpoint endpoints[A733_XHCI_ENDPOINTS];
#endif
};
static inline unsigned a733_xhci_endpoint_count(const struct a733_xhci_device *d)
{
#if SUNSTONE_USB_HOST_GENERIC
    return d->endpoint_count;
#else
    (void)d;return A733_XHCI_ENDPOINTS;
#endif
}
/* One isochronous IN stream per controller. Entries from head through
 * count are in TD order, with the first done entries already completed.
 * The shared page ledger also serves bulk and interrupt data. */
struct a733_xhci_isoch_td {
    uint64_t trb;
    unsigned buffer,bytes,state; /* 1 submitted, 2 data, 3 no data. */
};
struct a733_xhci_isoch {
    unsigned device,endpoint,requested,head,count,done,skip,depth;
#if SUNSTONE_USB_HOST_GENERIC
    struct a733_xhci_isoch_td *td;
#else
    struct a733_xhci_isoch_td td[A733_XHCI_ISOCH_MAX_TDS];
#endif
    uint64_t token[A733_XHCI_ISOCH_BUFFERS];
    unsigned held[A733_XHCI_ISOCH_BUFFERS],owner[A733_XHCI_ISOCH_BUFFERS],references[A733_XHCI_ISOCH_BUFFERS];
    /* Generic profile: the free buffers are those on free_list and every index from fresh up (a733_xhci.c
     * buffer_take, buffer_give), so all-zero state is an empty pool with every buffer free. */
    uint16_t free_list[A733_XHCI_ISOCH_BUFFERS];
    unsigned free_count,fresh;
    uint32_t dropped,overruns; /* Intervals without data; empty-ring reports. */
};
/* Each device has EP0 and three bulk or interrupt endpoints. Only the owning
 * task calls this API. The private NC parent and every object stay at their
 * original addresses and the parent is never released. A device record's own
 * pages are cleared for reuse only after its Disable Slot completion.
 * Control stages use independent actual Setup/Data/Status TD completions.
 */
struct a733_xhci {
    struct a733_xhci *self;
    struct a733_xhci_ops ops;
    void *context;
    struct device_memory_pool *pool;
    struct device_memory_lease memory;
    struct device_memory_extent extent;
    struct a733_xhci_trb *commands,*events;
    uint8_t *dcbaa,*erst,*scratch;
    uint64_t command_pa,event_pa,dcbaa_pa,erst_pa;
    uint64_t generation,deadline,last_now,command_deadline,command_pointer;
    uint64_t admitted_until; /* Register accesses need no further platform observation before this (PASS_US). */
    unsigned phase,failed,announced,removed,detaching,operational,runtime,doorbell;
    unsigned fault_line; /* The a733_xhci.c line of the first failure, for the owner's failure report. */
    /* Why guard() first refused, for the same report: 1 failed or device memory moved, 2 the counter before the liveness
     * call, 3 the deadline before it, 4 the provider's liveness was neither 0 nor 1, 5 the counter or deadline after it. */
    unsigned guard_fault;
    /* Which bound set the active poll's deadline, for the same report: 1 none (A733_XHCI_NO_DEADLINE), 2 port reset, 3 command (TRB type in
     * 7:3), 4 a device's detach or port readiness, 5 an endpoint; device index 11:8, endpoint index 15:12, the
     * endpoint's pending state 19:16, the device's detach state 23:20 and port readiness 27:24. For a port reset (2):
     * the reset state in 11:8 and the reset's allowance in milliseconds in 27:12. */
    uint32_t deadline_source;
    uint32_t last_portsc; /* The root port's last PORTSC read, for the same report. */
    uint32_t last_usbcmd,last_usbsts; /* The last USBCMD and USBSTS reads of the reset phases (P_HALTED, P_RESET_WAIT). */
    uint64_t hcrst_deadline; /* HCRST_US after the first reset-phase poll; 0 before it. */
    uint64_t reset_started;
    unsigned context_bytes,scratchpads,cap_slots,cap_ports,usb2_port,ext_cursor,ext_steps,speed;
    unsigned event_trbs,event_segments,erst_max;
    unsigned command_index,command_cycle,event_index,event_cycle,command_kind,command_device,default_device;
    unsigned port_reset,connected,extra_endpoint_owner,require_ss,usb3_port,usb3_slot_type,usb3_seen;
    unsigned root_u1,root_u2,usb2_companion_port,companion_root;
    unsigned slot_type,publication,notifying,port_power_control;
    unsigned irq_mode,irq_service,irq_events,irq_asserted;
    uint64_t reset_deadline,stop_deadline,halt_deadline;
    unsigned stop_phase; /* Private return state; the startup phase remains provenance. */
#if SUNSTONE_USB_HOST_GENERIC
    struct a733_xhci_device root_device,*devices;
    unsigned device_count;
    uint64_t dma_pairs[(A733_XHCI_DMA_SHARED+63u)/64u];
#else
    struct a733_xhci_device devices[A733_XHCI_DEVICES];
#endif
    struct a733_xhci_isoch isoch;
};

static inline unsigned a733_xhci_device_count(const struct a733_xhci *x)
{
#if SUNSTONE_USB_HOST_GENERIC
    return x->device_count;
#else
    (void)x;
    return A733_XHCI_DEVICES;
#endif
}

/* Called after the actual USB2 platform is prepared, before publishing DMA
 * pointers. The pre-scheduler constructor supplies its own CPU-state NC pool
 * lease; init validates it and permanently transfers the parent to DEVICE.
 * Capability limits are observed before populating any hardware context.
 * Support uses standard USB2 protocol speed IDs, one direct device, or up to
 * two tiers of USB2 high-speed hubs (one SuperSpeed hub tier) with the
 * admitted leaves, and one isochronous IN stream. Streams remain unsupported.
 * Callbacks are bounded and non-reentrant; notice may enqueue a notification
 * but must not call any core API. All scalar offsets are relative to xHCI.
 */
int a733_xhci_init(struct a733_xhci *,const struct a733_xhci_ops *,void *,
    struct device_memory_pool *,struct device_memory_lease,uint64_t generation,
    uint64_t deadline);
/* At most one event and one state transition per call. Software deadlines do
 * not recover a stalled peripheral/interconnect; qualified recovery is required.
 */
enum a733_xhci_result a733_xhci_poll(struct a733_xhci *);
/* Owner-task scheduling hint: a software-only startup or queued request step
 * can run now. Metadata only; false does not establish hardware quiescence.
 * Hardware waits, teardown, recovery and isochronous refill keep their existing
 * scheduling. The caller must bound its batch and still run poll's guards. */
int a733_xhci_work_pending(const struct a733_xhci *);
/* Owner-task return: 1 DONE, 0 PENDING, -1 FAULT. The first request revokes
 * caller output and forbids new work. Later calls may shorten the absolute
 * deadline, never extend it. Stop/Disable completions precede interrupt disable
 * and the 16 ms HCHalted observation. DMA pages remain reserved on every path.
 * A constructor with no controller access completes without starting hardware.
 * Do not call the ordinary poll once stop begins. */
int a733_xhci_stop(struct a733_xhci *,uint64_t absolute_deadline);
/* True only while existing IRQ begin/drain/finish calls remain valid. Check
 * before IRQ begin and again after stop, before IRQ finish/rearm. Once false,
 * the caller uses timer/status passes and then completes its GIC shutdown. */
int a733_xhci_stop_draining(const struct a733_xhci *);
/* Metadata only; owner must serialize access. Includes ISO inactivity, which
 * is checked only after queued events have been drained by poll. */
uint64_t a733_xhci_next_deadline(const struct a733_xhci *);
/* Optional owner-task interrupt profile. The platform keeps its level SPI
 * masked and deactivated throughout begin/drain/finish. Start returns0 until
 * ACTIVE, then1; all three return-1 and retain on failure. Begin acknowledges
 * EINT before IP. Poll still advances timers/submission without an interrupt,
 * but consumes events only inside a service. Finish returns0 for more drain,
 * 1 after empty/EHB release and race recheck, permitting platform rearm.
 * No ISR calls these functions. No drain or DMA release is implied. */
int a733_xhci_interrupt_start(struct a733_xhci *);
int a733_xhci_interrupt_begin(struct a733_xhci *);
int a733_xhci_interrupt_finish(struct a733_xhci *);
/* Owner supplies actual TinyUSB bus topology after hub reset/status. No child
 * can be bound before the parent hub Configure Endpoint completion. parent is
 * the hub's logical address; a hub at tier 1 must be a USB2 high-speed hub
 * below a high-speed hub. */
int a733_xhci_bind_child(struct a733_xhci *,unsigned parent,unsigned port,unsigned speed,uint64_t deadline);
int a733_xhci_mark_hub(struct a733_xhci *,unsigned address);
int a733_xhci_hub_configure(struct a733_xhci *,unsigned address,unsigned ports,unsigned ttt,unsigned mtt);
int a733_xhci_retire_zero(struct a733_xhci *);
unsigned a733_xhci_device_speed(const struct a733_xhci *,unsigned address);
int a733_xhci_reset_port(struct a733_xhci *,uint64_t deadline);
int a733_xhci_port_connected(const struct a733_xhci *);
int a733_xhci_open(struct a733_xhci *,unsigned address,unsigned endpoint,
    unsigned transfer_type,unsigned packet,uint64_t deadline);
/* Interrupt bInterval is the raw USB descriptor value. Single-transaction
 * IN/OUT packets are admitted, <=8 bytes LS and <=64 bytes FS/HS. */
int a733_xhci_set_burst(struct a733_xhci *,unsigned address,unsigned endpoint,unsigned burst);
int a733_xhci_open_interrupt(struct a733_xhci *,unsigned address,unsigned endpoint,
    unsigned packet,unsigned interval,uint64_t deadline);
/* Isochronous IN for a USB2 full- or high-speed device with a service interval
 * of at most 1 ms: FS bInterval 1, HS bInterval 1-4. One stream per
 * controller uses its own data ring and shared retained page pool. packet is
 * raw wMaxPacketSize: up to 1023 FS bytes or three 1024-byte HS transactions. */
int a733_xhci_open_isoch(struct a733_xhci *,unsigned address,unsigned endpoint,
    unsigned packet,unsigned interval,uint64_t deadline);
/* Start queuing one-service-interval TDs on an admitted isochronous
 * endpoint. An explicit depth must fit the endpoint ring and data backing. */
int a733_xhci_isoch_start_depth(struct a733_xhci *,unsigned address,unsigned endpoint,unsigned depth);
int a733_xhci_isoch_start(struct a733_xhci *,unsigned address,unsigned endpoint);
/* Copy the oldest completed packet into caller storage and free its entry;
 * the next poll queues a replacement TD. Entries that carried no data are
 * skipped and counted. Returns1 with *bytes set, 0 when none completed,
 * -1 on refusal. No DMA address reaches the caller. */
int a733_xhci_isoch_take(struct a733_xhci *,unsigned address,unsigned endpoint,
    uint8_t *out,unsigned capacity,unsigned *bytes);
/* Owner-task leases of retained coherent NC pages. Acquire returns 1, 0 when
 * full and -1 on refusal. Submit with transfer using exactly the acquired
 * pointer. A completion notice returns its page to the caller; another page
 * may then be submitted while earlier completed pages remain held. Release
 * refuses a page still on hardware. Tokens never survive a new generation.
 * Detach disables the slot, then defers record/page reuse until leases release.
 * An OUT transfer may use a completed same-device IN page plus a byte offset;
 * release refuses that source page until every OUT reference completes.
 * The parent is permanently retained even after all releases. */
int a733_xhci_dma_acquire(struct a733_xhci *,unsigned address,unsigned endpoint,
    uint8_t **data,unsigned *capacity,uint64_t *token);
int a733_xhci_dma_release(struct a733_xhci *,unsigned address,unsigned endpoint,uint64_t token);
/* Completed ISO service intervals are leased separately from the eight queued
 * TDs. Up to 1024 page leases may be held by frame consumers. Release returns
 * the page to the free pool; a later poll reuses it. Dropped intervals carry
 * no lease. All returned pointers expire on session loss. */
int a733_xhci_isoch_acquire(struct a733_xhci *,unsigned address,unsigned endpoint,
    const uint8_t **data,unsigned *bytes,uint64_t *token);
int a733_xhci_isoch_release(struct a733_xhci *,unsigned address,unsigned endpoint,uint64_t token);
/* Requeue the TDs the class has taken, in the pass that took them: -1 on failure, 1 when TDs were queued. */
int a733_xhci_isoch_top_up(struct a733_xhci *);
int a733_xhci_setup(struct a733_xhci *,unsigned address,const uint8_t[8],uint64_t deadline);
int a733_xhci_transfer(struct a733_xhci *,unsigned address,unsigned endpoint,
    uint8_t *,unsigned bytes,uint64_t deadline);
/* Already configured bulk/interrupt endpoint: publish and ring directly in
 * caller context under the native execution gate. No enumeration or command
 * work is advanced. One outstanding transfer per endpoint remains the bound. */
int a733_xhci_transfer_now(struct a733_xhci *,unsigned address,unsigned endpoint,
    uint8_t *,unsigned bytes,uint64_t deadline);
/* Arm one matched bulk STALL for the mounted read-only storage consumer.
 * Requires an idle configured bulk pair; a second stall is not armed by retry. */
int a733_xhci_read_recovery(struct a733_xhci *,unsigned address);
/* After successful device CLEAR_FEATURE, restore one known idle/stalled bulk
 * endpoint. Completion is asynchronous; its pending/recovering state clears only
 * after validated command completions. No allocation or DMA release occurs. */
int a733_xhci_clear_bulk(struct a733_xhci *,unsigned address,unsigned endpoint,uint64_t deadline);
/* Immediately revoke caller destinations. Aborting an actual pending operation
 * permanently retains the complete session; use detach to end a device.
 * Absent, idle or detaching endpoints have nothing to cancel and return1.
 * Private storage never returns to the pool, even on success.
 */
int a733_xhci_abort(struct a733_xhci *,unsigned address,unsigned endpoint);
int a733_xhci_cancel(struct a733_xhci *,unsigned address,unsigned endpoint);
/* Orderly removal of one hub child and, for a hub, every device below it,
 * for example after its hub port reports a disconnect. Children are torn
 * down before their hub. Revokes caller destinations at once; later polls stop each
 * Running endpoint, disable the slot and then clear the record's pages for a
 * new child. Every step needs its matched completion within 5 s; otherwise the
 * session is retained. After Disable Slot, application leases may delay record
 * reuse without a hardware timeout. Returns1 when accepted, already in progress or nothing
 * is bound, and0 on refusal. The root device is torn down only after its port
 * reports a connect-status change; a REMOVE notice with result0 starts that,
 * and the next ATTACH follows its completion. A Type-C generation change still
 * retains the whole session. */
int a733_xhci_detach(struct a733_xhci *,unsigned address);
void a733_xhci_lost(struct a733_xhci *);
#endif
