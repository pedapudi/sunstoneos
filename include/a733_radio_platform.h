#ifndef SUNSTONE_A733_RADIO_PLATFORM_H
#define SUNSTONE_A733_RADIO_PLATFORM_H
#include "a733_clock_leases.h"
#include "a733_pins.h"
#include "a733_rail_leases.h"
#include "a733_pmic.h"
#include "sdio_card.h"
#include <stdatomic.h>

/* The vendor wlan power path: VBAT is DCDC1 (3.3V, always on); PG is BLDO5 and
 * PM is CLDO1, both 1.8V; module VDDIO is one of those two. Admission refuses
 * any other map. If BLDO5 is off, the platform powers it on at 1.8V after PM1
 * is low, then reads every supply back before the 10ms interval to PM1 high.
 * DCDC1 and CLDO1 are never written. See docs/designs/radio-vendor-power-sequence.md. */
enum a733_radio_rail { A733_RADIO_DCDC1, A733_RADIO_DCDC8,
    A733_RADIO_BLDO5, A733_RADIO_CLDO1 };
struct a733_radio_topology {
    uint64_t identity;
    enum a733_radio_rail vbat,pg,pm,vddio;
};
/* No deadline: beyond any reading of the microsecond clock (the 24 MHz counter / 24), and still convertible back to
 * counter ticks without overflow. */
#define A733_RADIO_NO_DEADLINE (UINT64_MAX/24)
struct a733_radio_platform_config {
    uint64_t owner,handoff,deadline_us; /* deadline_us bounds the bring-up to READY and the borrow. */
    uint64_t reserved; /* Unused and ignored; keeps the radio profile's layout (apps/board/application.h). */
    struct a733_radio_topology topology;
    /* AHB, NSI and MBUS selector/divider snapshots and resulting rates. */
    uint32_t fabric[3],fabric_hz[3];
    /* PG0..5, PM0 and PM1, respectively. Expected input/disabled only. */
    struct a733_pin_config expected[8],desired[8];
    /* Fixed3.3V supply: supported OCR is a nonempty subset of bits20/21. */
    struct sdio_card_config card;
};
/* Platform startup stages, in order; READY is the last. Public so a result record can name the stage reached. */
enum a733_radio_platform_stage {
    RSTAGE_ACQUIRE, RSTAGE_RESERVE_RAILS, RSTAGE_WAIT_RAILS,
    RSTAGE_ADMIT, /* No longer entered; kept so the stage numbers in recorded runs decode. */
    RSTAGE_RAILS, RSTAGE_BASELINE, RSTAGE_GIC_WAIT, RSTAGE_GUARD, RSTAGE_PINS, RSTAGE_POWER_ON, RSTAGE_POWER_WAIT, RSTAGE_VERIFY_RAILS, RSTAGE_SUPPLY_WAIT, RSTAGE_ENABLE_MODULE, RSTAGE_MODULE_SETTLE, RSTAGE_BUS_GATE, RSTAGE_RESET_WAIT, RSTAGE_RESET_RELEASE, RSTAGE_PREPARE, RSTAGE_PREPARING, RSTAGE_ENUMERATE, RSTAGE_ENUMERATING, RSTAGE_WIDE_READ, RSTAGE_WIDE_WRITE, RSTAGE_WIDEN, RSTAGE_WIDENING, RSTAGE_WIDE_VERIFY,
    /* The bus speed, decided on the board (docs/radio-platform.md): the bus check at 25 MHz, CCCR 0x13, 0x14 and 0x15,
     * then toward the fastest point the card offers, with the card's bus speed select written before a faster clock
     * and after a slower one, a sweep at an SDR104 point and the bus check at each point; a point that fails gives
     * way to the next slower one. */
    RSTAGE_PROBE, RSTAGE_SPEED_READ, RSTAGE_UHS_READ, RSTAGE_DRIVE_READ, RSTAGE_SPEED_WRITE, RSTAGE_RETIMING,
    RSTAGE_TUNING, RSTAGE_READY,
    /* Shutdown, in order: PM1 low, controller quiesce, module and bus clocks off, BLDO5 off, DOWN. */
    RSTAGE_SHUTDOWN_PM1, RSTAGE_SHUTDOWN_CONTROLLER, RSTAGE_SHUTDOWN_CONTROLLER_WAIT, RSTAGE_SHUTDOWN_CLOCKS,
    RSTAGE_SHUTDOWN_POWER, RSTAGE_SHUTDOWN_POWER_WAIT, RSTAGE_DOWN,
    /* Failure shutdown: after the power-on writes, a failure first drives PM1 low and stops the SDC1 clocks, each
     * read back where the hardware still answers, and only then retains. BLDO5 stays as programmed: a fault changes no
     * rail. ABORT_POWER and ABORT_POWER_WAIT are no longer entered; kept so the stage numbers in recorded runs decode. */
    RSTAGE_ABORT_PM1, RSTAGE_ABORT_CLOCKS, RSTAGE_ABORT_POWER, RSTAGE_ABORT_POWER_WAIT
};
enum a733_radio_platform_result { A733_RADIO_PENDING, A733_RADIO_BUSY,
    A733_RADIO_READY, A733_RADIO_RETAINED, A733_RADIO_INVALID, A733_RADIO_DOWN };
/* Bounded, non-reentrant callbacks of the image: time, the owner-task check, the shared register lock and MMIO. */
struct a733_radio_platform_ops {
    int (*now_us)(void *,uint64_t *);
    int (*current)(void *);
    int (*enter)(void *,uint64_t);
    void (*leave)(void *);
    void (*retain)(void *);
    int (*read)(void *,uintptr_t,uint32_t *);
    int (*write)(void *,uintptr_t,uint32_t);
    int (*barrier)(void *);
    /* Optional, both or neither: SDC1 moves CMD53 data by descriptor DMA through this list (the contract of
     * sunxi_sdio_config.dma) and this cache maintenance (sunxi_sdio_ops.dma_sync). NULL keeps programmed I/O. */
    int (*dma_sync)(void *,uint8_t *,size_t,unsigned);
    volatile struct sunxi_mmc_dma_descriptor *dma;
    /* Optional, both or neither: SDC1's own registers, read and written plainly inside one controller call whose
     * entry (its time read) has checked the owner and the deadline (a733_radio_platform.c host_access). NULL checks
     * every access in full. */
    int (*read_owned)(void *,uintptr_t,uint32_t *);
    int (*write_owned)(void *,uintptr_t,uint32_t);
    /* Optional: the clock and its dynamic bound, without the owner check of now_us. The platform calls it only inside
     * one controller call whose owner it has checked (a733_radio_platform.c host_time). NULL checks every read. */
    int (*now_owned)(void *,uint64_t *);
};
/* Optional single-owner Bluetooth wake pins. The existing physical admission
 * callback must authenticate this exact immutable extension too. PM2 remains
 * inherited and unchanged; its reset/LPO topology is an external prerequisite. */
struct a733_radio_bluetooth_pins {
    uint64_t authority;
    struct a733_pin_config expected[2],desired[2]; /* PM3 output-high, PM4 input. */
};
/* Optional installed-board authority to hold Bluetooth in reset after its
 * protocol owner releases the module. The fitted reset/LPO route requires
 * independent evidence. inherited_level (0 or 1) is no longer compared: the
 * stop takes PM2 driving low. Legacy profiles omit it. */
struct a733_radio_bluetooth_stop {
    uint64_t authority,topology;
    uint8_t wiring_evidence[32];
    struct a733_pin_config expected;
    uint8_t inherited_level;
    uint32_t reserved;
};
_Static_assert(sizeof(struct a733_radio_bluetooth_stop)==56,"Bluetooth stop contract geometry");
/* A borrowed card lifetime is owned by this provider, including after fault.
 * A reset, power change, expiry or owner loss cannot mint a fresh generation.
 * Existing transport workers keep their complete object/buffer graph alive. */
struct a733_radio_borrow { uint64_t generation,owner; };
/* A bus request that reached its own deadline (a733_radio_platform.c host_time), captured once, before the host is
 * stopped. The deadline is checked before the controller's state is read, so a request that finished while no one
 * polled it reads as a timeout; the live registers tell the two apart. submitted_us: the host clock's last reading when
 * the request was accepted; deadline_us: its deadline (its own timeout, cut to the transport's lease); at_us: the
 * reading that found it passed; seen_us: the controller driver's reading before that one, so at_us - seen_us is the
 * time the controller went unpolled; stop_deadline_us: the stop's bound if a stop had been requested, else 0; lease_us: the transport's
 * deadline (filled by the owner's record). rint, status, idst, imask: the SMHC's raw interrupts, status, IDMAC status
 * and interrupt mask, read live; tbc0, tbc1: bytes moved between card and FIFO, and FIFO and memory; chda: the
 * IDMAC's current descriptor. state: bits 7:0 the host state, 8 a stop requested, 11:9 the stop phase, 12 the response
 * seen, 13 the DMA read's last descriptor closed, 14 registers read, 31:16 the platform stage. */
struct a733_radio_host_timeout {
    uint64_t submitted_us,deadline_us,at_us,seen_us,stop_deadline_us,lease_us;
    uint32_t rint,status,idst,imask,tbc0,tbc1,chda,state;
};
struct a733_radio_platform {
    struct a733_radio_platform_config config;
    struct a733_radio_bluetooth_pins bluetooth;
    struct a733_radio_bluetooth_stop bluetooth_stop;
    struct a733_pin_lease_banked bluetooth_stop_lease;
    struct a733_radio_platform_ops ops;
    struct a733_clock_leases *clocks;
    struct a733_pins *pins;
    struct a733_rail_leases *rails;
    struct a733_rail_token rail;
    struct a733_pmic *pmic;
    struct a733_pmic_lifetime pmic_lifetime;
    struct a733_pmic_request pmic_request;
    struct a733_pmic_snapshot snapshots[4];
    enum a733_rail rail_sequence[4];
    struct a733_clock_token clock;
    struct a733_pin_lease_banked pin_lease;
    struct sunxi_sdio host;
    struct sdio_card card;
    struct a733_radio_borrow borrower;
    void *cookie;
    /* Optional image-owned interrupt retirement. Installed before first poll;
     * the callback must retain its backing through every fault. No clock may
     * close before it proves source quiet, disabled, inactive and not pending. */
    int (*interrupt_retire)(void *);
    void *interrupt_context;
    atomic_uint busy;
    a733_clock_mask_t shared;
    a733_rail_mask_t rail_scopes;
    uint64_t deadline,last_now,wait_since;
    /* The first request that reached its own deadline, as the clock check found it (host_time). */
    struct a733_radio_host_timeout host_timeout;
    uint32_t selected_mhz[3],initial_module,initial_bus,running_module;
    unsigned initialized,stage,fault,held,retained,core_call,rail_count,rail_index,rail_retained;
    /* The controller's last time read passed the owner and deadline checks (host_time), and the controller call
     * (sunxi_sdio.calls) whose owner was checked. */
    unsigned host_checked;
    uint32_t checked_call;
    unsigned four_bit,card_pending,bus_interface,bus_speed,uhs_support,drive_strength,power_on,rail_verify,guard_done,first_run_guard;
    /* The bus point: point, the one being tried (enum in a733_radio_platform.c: 0 25 MHz, 1 50 MHz high speed, 2
     * 150 MHz SDR104, 3 200 MHz SDR104); host_point, the controller's; card_select, the card's CCCR 0x13 bus speed
     * select; tuned and probed, the host point's sweep and bus check are done; checks, the bus check at 25 MHz
     * worked, so every other point is checked against it; reads_done, CCCR 0x13 to 0x15 have been read; probe_step,
     * the bus check's request in flight; fast300, PERI0 300 MHz ran when widening finished. */
    unsigned point,host_point,card_select,tuned,probed,checks,reads_done,probe_step,fast300;
    /* The record of the decision (a733_radio_result.h): the sweeps at 150 and 200 MHz (index 0 and 1), the points
     * tried and those whose check passed (bit per point), the card clock settled on, and the first failed check:
     * point, request, enum sunxi_sdio_error (0 when the data differed) and the raw interrupt bits. */
    uint8_t tune_start[2],tune_width[2],tried,passed,fail_point,fail_step,fail_error;
    uint16_t fail_interrupts;
    uint32_t settled_hz;
    /* The bus check's data: the common CIS and CCCR 0x10..0x13 as read at 25 MHz, and the reads at a later point. */
    uint8_t reference[512],probe_data[512],cccr_reference[4],cccr_probe[4];
    /* already_on: the first-run guard found BLDO5 on at 1.8V with PG at 1.8V (a reset left it on), so the two
     * power-on writes are skipped. aborting/abort_done/abort_flags: the failure shutdown (bit0 ran, bit1 PM1 low,
     * bit2 clocks off, bit3 no longer set (was BLDO5 off); all of bits 1 and 2 that applied read back matched sets
     * bit4). The fault's containment (contained, below) sets bits 1 and 2 too when it takes those steps. */
    unsigned already_on,aborting,abort_done,abort_flags,abort_from;
    /* Where the first failure was decided: the source line of the fail call and the stage then. Zero while healthy. */
    unsigned fail_line,fail_stage;
    /* The first-run guard refused before any write: nothing is powered and nothing needs undoing, so the failure
     * releases the register lock instead of retaining it and the lifetime can end normally. fail_line then holds
     * 0x400 | PG bits (13:12 of GPIO_POW_VAL) << 4 | the unmet conditions (1 PG, 2 DCDC1, 4 BLDO5, 8 CLDO1). */
    unsigned refused;
    /* GPIO_POW_MOD_SEL, GPIO_POW_VAL, SGPIO_POW_MOD_SEL, SGPIO_POW_VAL as read
     * by the first-run guard; valid once guard_done is set. */
    uint32_t pad_power[4];
    uint64_t stop_deadline;
    struct sunxi_sdio_result stop_result;
    unsigned stop_requested,stop_phase,stop_completed,stop_unprepared,stop_bus,stop_powered,peer_stopped,stop_released,stop_from;
    /* The first fault's place in the board's fault order (a733_fault_order.h), zero while healthy, and how its
     * containment ended (A733_RADIO_CONTAINED and the values after it), zero until it ran. */
    uint32_t fault_order;
    unsigned contained;
};
/* Every fault ends, once, on the owner task, with the module held off by its own pin and SDC1 reset and gated: PM1
 * driven low through the radio's pin lease (if held and not already low), then, with INTID 194 retired, under the
 * register lock, SDC1's module clock gate (CCU 0xd10 bit 31) and its bus gate and reset (CCU 0xd1c bits 0 and 16)
 * cleared, each read back, only those bits written. No rail, PMIC output, clock parent or fabric word is touched. */
enum { A733_RADIO_CONTAINED=1,         /* SDC1 module gate, bus gate and reset all clear, read back */
       A733_RADIO_CONTAIN_NO_LOCK=2,   /* the register lock was not had within A733_RADIO_CONTAIN_US */
       A733_RADIO_CONTAIN_WRITE=3,     /* a write or its readback failed */
       A733_RADIO_CONTAIN_IRQ=4,       /* INTID 194 not retired: SDC1 left clocked so that no interrupt is lost */
       A733_RADIO_CONTAIN_UNOWNED=5 }; /* failed before the SDC1 clock lease: SDC1 is not the radio's to write */
/* The containment's wait for the pin owner and for the register lock. Each holder keeps the lock for a bounded register
 * sequence; one that keeps it longer is itself stuck. Chosen as two 1 ms scheduler ticks, not measured. */
#define A733_RADIO_CONTAIN_US 2000u
/* Sole-owner wait preparation with the same host callback admission as poll.
 * The platform scopes core_call for initialization and stopping, where a
 * public borrower may not access the controller. See sunxi_sdio_event_prepare. */
int a733_radio_platform_event_prepare(struct a733_radio_platform *,uint64_t *until);
/* For the fault record: read the SD controller's raw interrupt status (RINT) and its mask (IMASK), and nothing else.
 * Owner task only, while the controller is ready and borrowed and no stop is requested. Changes no state, records
 * no failure, and returns 0 when it cannot read now. */
int a733_radio_platform_sdio_irq_view(struct a733_radio_platform *,uint32_t *raw,uint32_t *mask);
/* The failure left the module off, so no reset is needed to release anything: the first-run guard refused before
 * any write, or the failure shutdown finished with every readback matched (PM1 low, clocks off; BLDO5 is left as
 * programmed, and the next bring-up's first-run guard finds it on and skips the power-on writes). Such a
 * failure keeps the board alive: it leaves the register lock and the leases as they are, sets no failure bit, and the
 * session ends with a normal return and its record. A watchdog reset loses DRAM, and with it the record. */
static inline int a733_radio_platform_clean(const struct a733_radio_platform *p)
{return p->refused||(p->abort_done&&(p->abort_flags&16u));}
/* Pure scope planning and init; no MMIO. Fresh private storage only. All inputs,
 * managers, provider objects and callback contexts remain disjoint and live. */
int a733_radio_platform_scopes(const struct a733_radio_platform_config *,a733_clock_mask_t *);
int a733_radio_platform_rails(const struct a733_radio_platform_config *,a733_rail_mask_t *);
int a733_radio_platform_init(struct a733_radio_platform *,const struct a733_radio_platform_config *,
    const struct a733_radio_platform_ops *,void *,struct a733_clock_leases *,
    struct a733_pins *,struct a733_rail_leases *,struct a733_pmic *);
int a733_radio_platform_bluetooth(struct a733_radio_platform *,const struct a733_radio_bluetooth_pins *);
int a733_radio_platform_bluetooth_stop(struct a733_radio_platform *,const struct a733_radio_bluetooth_stop *);
/* Owner-only permanent stop, including partial startup. The exact borrow is
 * required once issued; an empty borrow is valid only before issue. Poll drains
 * the one accepted host operation, then performs checked shutdown. All borrowed
 * storage remains pinned. Repeated admission cannot extend the first deadline. */
int a733_radio_platform_stop(struct a733_radio_platform *,const struct a733_radio_borrow *,uint64_t deadline);
int a733_radio_platform_stop_release(struct a733_radio_platform *,const struct a733_radio_borrow *);
enum a733_radio_platform_result a733_radio_platform_stop_held(struct a733_radio_platform *,const struct a733_radio_borrow *);
/* Request four-bit operation before the first poll. Adds the shared PERI0
 * lease scope and its 400 MHz branch to every clock observation. After
 * enumeration of a full-speed card, the platform sets CCCR bus width to four
 * bits (read-after-write), switches SMHC1 to PERI0 400 MHz / 8 under the register
 * lock, verifies the controller, and rereads CCCR: a 25 MHz card clock. It then
 * decides the bus speed on the board (the RSTAGE_PROBE stages): SDR104 at 200 MHz,
 * then 150 MHz, when the card answers S18A clear and offers SDR104, otherwise high
 * speed at 50 MHz when it offers that, each point kept only if its checks pass.
 * A low-speed card stays at one bit. */
int a733_radio_platform_four_bit(struct a733_radio_platform *);
/* Request the first-run guard before the first poll (kept out of the wire
 * profile's configuration). Before any PMIC write the platform also observes
 * DCDC8 (recorded, never required) and the pad power words, and proceeds only
 * if BLDO5 is off, PG reads unsupplied, CLDO1 is on at 1.8V and DCDC1 is on at
 * selector code 23. Otherwise it keeps every observation and retains with no
 * PMIC write. */
int a733_radio_platform_first_run_guard(struct a733_radio_platform *);
/* Shut the module down, with a readback for every step, so that the board can
 * return normally. Only from READY, by the downstream owner that holds the borrow
 * token and has stopped all card use: the host controller must be idle. Poll
 * then runs, in order, PM1 low (read back from DATA), the controller quiesce (card
 * clock stopped, interrupts masked, read back), the SDC1 module clock gate off and
 * the bus gate and reset asserted (read back, INTID 194 still masked), and, if this
 * run powered BLDO5 on, BLDO5 off with its enable byte read back. The result is
 * A733_RADIO_DOWN when every readback matched; any mismatch retains. After DOWN the
 * card and borrow are unusable. The deadline must lie after the current time.
 * Physical operation unqualified. */
int a733_radio_platform_shutdown(struct a733_radio_platform *,const struct a733_radio_borrow *,uint64_t deadline);
/* Sample PM4 host-wake through the actual shared pin owner. Its level does
 * not establish controller readiness or acknowledge an interrupt. */
enum a733_radio_platform_result a733_radio_platform_bluetooth_wake(struct a733_radio_platform *,
    const struct a733_radio_borrow *,uint64_t deadline,unsigned *level);
enum a733_radio_platform_result a733_radio_platform_poll(struct a733_radio_platform *);
/* Owner only: a failure found outside the platform. Runs the failure shutdown where the module is powered, then the
 * containment above; the platform's own clock and rail claims are then released (a733_clock_retain_token). */
enum a733_radio_platform_result a733_radio_platform_retain(struct a733_radio_platform *);
/* Exactly one downstream owner borrows the real enumerated card. This does not
 * select firmware or establish Wi-Fi/Bluetooth readiness. From the borrow on, each
 * host request carries its own deadline; the bring-up's deadline_us no longer applies.
 * No reset/prepare/direct card enumeration is allowed through borrowed objects. */
int a733_radio_platform_borrow(struct a733_radio_platform *,uint64_t owner,
    struct a733_radio_borrow *,struct sdio_card **);
/* Poll PM0 through the actual owned GPIO input. Output remains unchanged on
 * refusal; no interrupt acknowledgement, debounce or wake event is inferred. */
enum a733_radio_platform_result a733_radio_platform_wake(struct a733_radio_platform *,
    const struct a733_radio_borrow *,uint64_t deadline,unsigned *level);
/* Optional image-owned hook called immediately before an unclean fault retains
 * the radio's clock, rail and register-lock resources, so the first-failure
 * breadcrumb names the radio platform site. A knock-on stands aside: the hook is
 * not called when another owner took an earlier fault number (fault_order > 1),
 * so the record keeps the first cause by time. */
void a733_radio_platform_retained_note(const struct a733_radio_platform *,unsigned line,const void *here);
#endif
