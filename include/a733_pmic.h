#ifndef SUNSTONE_A733_PMIC_H
#define SUNSTONE_A733_PMIC_H
#include "a733_rail_leases.h"
#include "sunstone_stack_callbacks.h"
#include "a733_pins.h"
#define A733_PMIC_REQUESTS 8u
enum a733_pmic_status {
    A733_PMIC_PENDING, A733_PMIC_READY, A733_PMIC_COMPLETE, A733_PMIC_BUSY,
    A733_PMIC_EXPIRED, A733_PMIC_INVALID, A733_PMIC_RETAINED
};
struct a733_pmic;
struct a733_power_domains;
struct a733_pmic_lifetime { const struct a733_pmic *provider; uint64_t owner, identity; };
struct a733_pmic_request { struct a733_pmic_lifetime lifetime; uint64_t id, owner; };
struct a733_pmic_snapshot {
    enum a733_rail rail;
    uint8_t page_before, chip, revision, enable, selector, page_after;
    unsigned enabled, decoded;
    uint32_t programmed_uv;
};
/* Immutable privileged boot admission, authenticated before init. It excludes
 * every legacy reader, remote/secure owner, DMA/IRQ handler and autonomous PMU
 * writer. Device mappings, PL voltage/pullups and recovery must already be
 * established. While it has issued no selector write, the provider may use
 * supervised RAM recovery under docs/history/a733-smp-supervised-20261214.md, retaining every
 * lease until manual power removal.
 * An identity or register read does not prove these facts. This first profile
 * adopts an enabled, idle APBS1 bus: source0 detected DCXO or source4
 * PLL_REF, divider0. PLL_REF must decode to exactly24MHz from the detected DCXO.
 * The selected route, raw DCXO rate when used, and inherited TWI divisor stay
 * fixed for the lifetime; the exact baud rate must remain within 10–400 kHz.
 */
/* No deadline: beyond any reading of the microsecond clock (the 24 MHz counter / 24), and still convertible back to
 * counter ticks without overflow. The bring-up's leases take it; each PMIC request carries its own deadline. */
#define A733_PMIC_NO_DEADLINE (UINT64_MAX/24)
struct a733_pmic_config {
    uint64_t owner, identity;
    struct a733_pin_config pins[2]; /* Exact inherited PL0/PL1 mux2 fields. */
};
struct a733_pmic_ops {
    int (*now)(void *,uint64_t *);
    int (*current)(void *); /* Exactly1 only for designated provider task. */
    int (*enter)(void *,uint64_t); /* Common PMIC mutex; 0 has no effects. */
    void (*leave)(void *);
    void (*retain)(void *);
    int (*read)(void *,uintptr_t,uint32_t *);
    int (*write)(void *,uintptr_t,uint32_t);
    int (*outside)(void *,const void *,size_t); /* Exclude adapter/lock/clock backing. */
    /* Optional, both or neither: the platform register lock, for the read-modify-writes of S_TWI0's gate and reset
     * bits in R_CCU's TWI bus gate/reset word, which S_TWI1 and S_TWI2 share: startup opening S_TWI0 from reset
     * (a733_pmic.c open_twi0) and the fault path closing it (contain). Entered only while the I2C mutex is not held,
     * since platform locks do not nest. NULL: startup requires S_TWI0 already open, and a fault leaves it as it is and
     * records A733_PMIC_CONTAIN_NO_PATH. */
    int (*registers_enter)(void *,uint64_t);
    void (*registers_leave)(void *);
};
struct a733_pmic_slot {
    struct a733_pmic_request request;
    struct a733_rail_borrow borrow;
    struct a733_pmic_snapshot snapshot;
    uint64_t deadline;
    unsigned state, write;
    uint8_t expected, target; /* Selector codes for a write request. */
};
struct a733_pmic {
    struct a733_pmic *self;
    struct a733_pmic_config config;
    /* The adapter's operations. Only the provider and the two consumer
     * queries below use them; checks/pmic-tree.py keeps the member's name
     * out of every other source. */
    struct a733_pmic_ops pmic_bus_ops;
    void *cookie;
    struct a733_clock_leases *clocks;
    struct a733_rail_leases *rails;
    struct a733_pins *pins;
    struct a733_clock_token clock;
    struct a733_pin_lease_banked pin;
    struct a733_pmic_slot slots[A733_PMIC_REQUESTS];
    atomic_uint busy;
    atomic_uint queued; /* QUEUED slots; submit adds, the provider task removes. */
    uint64_t last_now, next_id, deadline;
    uint32_t divider, last_status, apbs1, apbs0, dcxo_hz;
    uint32_t bit_ns; /* S_TWI0 bit time from the admitted divisor; immutable after startup. */
    unsigned stage, held, retained, failed, active, phase, byte_index;
    unsigned waiting; /* The last poll ended at a bus phase whose flag was still clear. */
    uint8_t values[10]; /* Six snapshot bytes, written selector and readback, written enable and readback. */
    /* Service binding, set once before concurrency. */
    void (*kick)(void *);
    void *kick_context;
    struct a733_power_domains *domains;
    /* Provider task only: the time read after the write that started the
     * bus phase now being waited for, in truncated microseconds. Last, so
     * that the fields before it keep their offsets. */
    uint64_t phase_at;
    /* The first fault's place in the board's fault order (a733_fault_order.h), zero while healthy, and how far its
     * containment on the provider task got (A733_PMIC_CONTAINED and the values after it); zero until it ran. */
    uint32_t fault_order;
    unsigned contained;
};
/* A provider fault ends, on the provider task, with S_TWI0, the provider's own block, gated and held in reset: R_CCU
 * 0x0701019c bit 0 (gate) then bit 16 (reset) cleared, S_TWI1's and S_TWI2's bits of that word unchanged. No PMIC
 * output is written: every output stays as last programmed. A byte cut short by the reset is not latched by the PMIC,
 * which takes a register write only with the data byte's acknowledge. Clients see the fault as before: live, submit,
 * result and reap return RETAINED, and the OS power service reports it. */
enum { A733_PMIC_CONTAINED=1,        /* gate and reset cleared, each read back */
       A733_PMIC_CONTAIN_NO_LOCK=2,  /* the register lock was not had within A733_PMIC_CONTAIN_US: may still be clocked */
       A733_PMIC_CONTAIN_WRITE=3,    /* a write or its readback failed: may still be clocked */
       A733_PMIC_CONTAIN_NO_PATH=4 };/* the adapter has no register-lock operations: left clocked */
/* The wait for the register lock, on the fault path and in startup's opening of S_TWI0. Every holder keeps the lock for a bounded register sequence; a holder
 * that keeps it longer is itself stuck, and the fault path does not wait on it. Chosen as two 1 ms scheduler ticks,
 * not measured. */
#define A733_PMIC_CONTAIN_US 2000u
/* A bus phase that a poll finds unfinished this long after the write that started it means the bus or the PMIC is
 * stuck: SMBus defines a device that holds the clock low for longer than tTIMEOUT,MAX (35 ms) as failed. One byte at the
 * slowest admitted bus rate (10 kHz) takes 0.9 ms, so the bound leaves room for any clock stretching I2C allows. It is
 * the provider's own bound on a transfer; a client's request deadline only decides admission. */
#define A733_PMIC_PHASE_STALL_US 35000u
/* Zero private, disjoint storage once; all arguments/callback metadata and
 * shared managers have platform lifetime. No MMIO. All clocks use the same
 * monotonic microseconds. The actual native adapter performs direct I/O.
 * There is no close/reinit: controller, clock and pins remain platform-owned.
 */
int a733_pmic_init(struct a733_pmic *,const struct a733_pmic_config *,
    const struct a733_pmic_ops *,void *,struct a733_clock_leases *,
    struct a733_rail_leases *,struct a733_pins *);
/* The two adapter queries that consumers make on any task: the provider
 * clock in microseconds, and whether [v, v+n) excludes the adapter, lock and
 * clock backing. Each returns the adapter's result: 1 on success. Outside
 * returns 0 for a provider whose operations are not set. */
static inline int a733_pmic_now(const struct a733_pmic *p,uint64_t *out)
{return SS_STACK_CALL(a733_pmic_ops.now, p->pmic_bus_ops.now)(p->cookie,out);}
static inline int a733_pmic_outside(const struct a733_pmic *p,const void *v,size_t n)
{return p->pmic_bus_ops.outside ? SS_STACK_CALL(a733_pmic_ops.outside, p->pmic_bus_ops.outside)(p->cookie,v,n) : 0;}
/* Before concurrency, once: submit calls kick(context) after queuing a
 * request, and domains names the power-domain owner whose supply record the
 * GPU supply consumer reads and on which the GPU platform registers its
 * domain-5 row. 1 bound, 0 refused. */
int a733_pmic_bind_service(struct a733_pmic *,void (*kick)(void *),void *context,
    struct a733_power_domains *domains);
/* Provider task only: the work the next poll would do. spin_until, when not
 * NULL, receives the time in microseconds of the provider clock until which
 * the provider task may spin before polling a waiting transfer again: the
 * expected duration of the bus phase being waited for (two bit times for a
 * START, repeated START or STOP, nine for a byte) after the time read that
 * followed the write starting it, and at least a quarter bit time after now,
 * the caller's time read after the last poll.
 * FAILED comes from one acquire load of the state word, so a fault that a
 * client latched on another core is seen without reading its plain fields.
 * FAILED with RETAIN means the provider task has not yet taken its fault
 * steps: giving the I2C mutex back and resetting S_TWI0 (contained). It must
 * poll until the poll no longer returns BUSY; that poll takes them. */
#define A733_PMIC_WORK_STARTUP (1u << 0) /* startup has not reached READY */
#define A733_PMIC_WORK_QUEUED  (1u << 1) /* a request waits for activation */
#define A733_PMIC_WORK_ACTIVE  (1u << 2) /* a transfer holds the I2C mutex */
#define A733_PMIC_WORK_WAITING (1u << 3) /* that transfer waits for a bus phase */
#define A733_PMIC_WORK_FAILED  (1u << 4) /* a provider, clock or ledger fault is set */
#define A733_PMIC_WORK_RETAIN  (1u << 5) /* with FAILED: the fault steps are not yet taken */
unsigned a733_pmic_work(const struct a733_pmic *,uint64_t now,uint64_t *spin_until);
/* identity returns READY when the metadata copy succeeds, even during startup.
 * Only live reports provider readiness. Neither performs hardware discovery.
 * Both read the immutable lifetime and the atomic power-authority state
 * without taking the transaction lock. A provider fault returns RETAINED
 * from both. live also returns RETAINED for a clock registry or rail ledger
 * fault; the provider task's next poll latches it. */
enum a733_pmic_status a733_pmic_identity(struct a733_pmic *,struct a733_pmic_lifetime *);
enum a733_pmic_status a733_pmic_live(struct a733_pmic *,const struct a733_pmic_lifetime *);
/* One designated task advances one bounded state per call. No busy waits,
 * retries or bus-recovery pulses, and no clock or reset write but S_TWI0's
 * own gate and reset: opened by startup when found closed, closed by a fault
 * (contained, above). The only PMIC data
 * writes are an admitted selector write (a733_pmic_submit_write) and the
 * BLDO5 power-on (a733_pmic_submit_power_on). An
 * accepted transaction retains the common I2C mutex across worker calls.
 * Startup opens S_TWI0 if its reset or gate is found closed, verifies its gate and reset and the idle engines once, and
 * sets A733_POWER_PROVIDER_READY. A request is admitted once against the
 * clock registry, its rail borrow, the unchanged clock route and divisor, an
 * idle bus and its deadline; a request whose deadline passes before admission
 * expires. An admitted request runs to its end: each later bus phase checks
 * only the state word, and a wait phase still unfinished
 * A733_PMIC_PHASE_STALL_US after the write that started it is a fault. A
 * client deadline that passes during the transfer makes the client late, not
 * the provider failed. After each STOP the control
 * register must clear M_STP and read 0x40 and the status must read 0xf8; until
 * then the phase is pending. The final STOP of a request also requires the
 * idle line state.
 * Failure gives back any still-owned mutex, resets S_TWI0 (contained, above)
 * and keeps request tickets and leases. A client-detected fault is latched
 * immediately; the provider task must poll once more to take its own fault
 * steps. No client unlocks another task.
 */
enum a733_pmic_status a733_pmic_poll(struct a733_pmic *);
/* Nonblocking client metadata. Supports DCDC1/2/3/4/5/8/9, BLDO1/2/5,
 * CLDO1/2/3/5, ELDO6 and DC1SW2. Snapshot
 * reads ff/0e/0f/enable/selector/ff at address36 under one mutex. A shared or
 * exclusive lease of the rail admits a snapshot. The ledger
 * borrow prevents parent release until reap. A snapshot remains meaningful
 * only under the same still-live parent rail lease. It proves programmed
 * values, never wiring, measured voltage or settling. Public fields read-only.
 * All buffers/tokens must be disjoint from the complete provider object graph.
 */
enum a733_pmic_status a733_pmic_submit(struct a733_pmic *,uint64_t owner,
    const struct a733_rail_token *,enum a733_rail,uint64_t deadline,struct a733_pmic_request *);
/* Selector write for the CPU rails DCDC3 and DCDC5 and the GPU supply DCDC4
 * only, under an exclusive lease of that rail. For DCDC3 and DCDC5 target
 * must decode to 800-1050 mV, the range of the pinned CPU operating points;
 * for DCDC4 to a voltage of the GPU operating point's speed-bin row
 * (a733_gpu_opp.h). Under one mutex the request reads the six
 * snapshot bytes, requires the output enabled and its selector code equal to
 * expected, writes target while preserving bit7, then reads the selector back.
 * A mismatch, a readback other than the written byte or any later fault
 * retains the request: the programmed voltage is then uncertain. The result
 * snapshot carries the readback selector. It proves a programmed value only;
 * the caller waits for the output to settle. The CPU clock driver is the only
 * permitted caller for the CPU rails: it alone keeps the voltage covering the
 * applied CPU-L, CPU-B and DSU rates, which an exclusive rail lease does not
 * ensure. The GPU platform (a733_gpu_platform.c) is the only caller for
 * DCDC4, before the GPU's first ON. */
enum a733_pmic_status a733_pmic_submit_write(struct a733_pmic *,uint64_t owner,
    const struct a733_rail_token *,enum a733_rail,uint8_t expected,uint8_t target,
    uint64_t deadline,struct a733_pmic_request *);
/* Power-on of the radio I/O supply BLDO5 at 1.8 V (selector code 13), the
 * order the pinned vendor wlan power helper uses: set the voltage, read it
 * back, enable the output, with a readback of each written register. Only BLDO5
 * is accepted, under an exclusive lease of it. Under one mutex the request reads
 * the six snapshot bytes and requires the output disabled: an enabled output
 * keeps its programmed voltage and the request retains without a write. It then
 * writes target to the selector, preserving bits 7:5, reads it back, sets the
 * output's enable bit in a read-modify-write of the enable byte and reads that
 * back. Any mismatch retains the request: the output state is then uncertain.
 * The result snapshot carries both readbacks. It proves programmed bytes only;
 * the caller waits for the output to settle (the vendor DTS gives 1 ms of
 * enable ramp delay) before using it. */
enum a733_pmic_status a733_pmic_submit_power_on(struct a733_pmic *,uint64_t owner,
    const struct a733_rail_token *,enum a733_rail,uint8_t target,
    uint64_t deadline,struct a733_pmic_request *);
/* The reverse of the power-on, for the BLDO5 supply that this driver turned on:
 * under an exclusive lease, the request reads the six snapshot bytes, requires
 * the output enabled at selector code target, clears its enable bit in a
 * read-modify-write of the enable byte and reads that back. It does not touch
 * the selector. Any other state retains the request without a write. */
enum a733_pmic_status a733_pmic_submit_power_off(struct a733_pmic *,uint64_t owner,
    const struct a733_rail_token *,enum a733_rail,uint8_t target,
    uint64_t deadline,struct a733_pmic_request *);
enum a733_pmic_status a733_pmic_result(struct a733_pmic *,const struct a733_pmic_request *,
    struct a733_pmic_snapshot *);
enum a733_pmic_status a733_pmic_reap(struct a733_pmic *,const struct a733_pmic_request *);
/* Pure source-backed decode. Unsupported/reserved selectors leave decoded=0
 * and retain raw bytes. In particular the DCDC8/9 selector>=102 branch is not
 * guessed from the bootloader's non-power-of-two ALIGN expression. */
int a733_pmic_decode(enum a733_rail,uint8_t enable,uint8_t selector,
    struct a733_pmic_snapshot *);
#endif
