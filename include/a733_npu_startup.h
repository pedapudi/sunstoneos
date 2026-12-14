#ifndef SUNSTONE_A733_NPU_STARTUP_H
#define SUNSTONE_A733_NPU_STARTUP_H
/* The NPU startup sequencer: docs/npu-startup.md and docs/history/npu-board-20261213.md. */
/* Where this header says "before scheduling" or "pre-scheduler" for a construction call, it means while no NPU task can
 * run: before the scheduler starts, or in the one owner task that constructs at the service's first open
 * (include/npu_construct.h). */
#include <stdatomic.h>
#include "a733_counter_clock.h"
#include "a733_gpu_resources.h"
#include "a733_npu_platform.h"
#include "a733_platform_locks.h"
#include "a733_power_domains.h"
#include "a733_rail_leases.h"
#include "FreeRTOS.h"
#include "task.h"

/* The image's providers, borrowed for the startup's lifetime. pck is the
 * image's only GPU/PCK resource manager; rails is the ledger bound to it and
 * carries the power-authority word; domains is the power-domain owner. */
struct a733_npu_startup_providers {
    struct a733_counter_clock *counter;
    struct a733_clock_leases *clocks;
    struct a733_platform_locks *locks;
    struct a733_gpu_resource_manager *pck;
    struct a733_rail_leases *rails;
    struct a733_power_domains *domains;
};
/* owner: the clock, rail and row owner. deadline_us: the NPU's end in the
 * counter's microseconds (the OS: none of its own, apps/os/npu.c end()). pck_client: the image's PCK client of the NPU. */
struct a733_npu_startup_config {
    struct a733_npu_platform_config fabric;
    uint64_t owner, deadline_us;
    unsigned pck_client;
};
/* Register, time and lock callbacks. NULL selects the native ones: the NPU
 * allowlist adapter, the counter clock, CNTPCT_EL0 and the register lock.
 * now gives monotonic microseconds for deadlines; spin_us gives raw counter
 * microseconds for LOCK spacing. enter returns 1 held, 0 busy, -1 uncertain.
 * retain marks the held register lock retained after a sequence stopped
 * midway; the lock is never released afterwards. wake, optional, is called
 * by the power service when it answers the domain-4 row or publishes the
 * supply result; the native one notifies the bound task. */
struct a733_npu_startup_ops {
    struct a733_npu_register_ops registers;
    int (*now)(void *, uint64_t *);
    uint64_t (*spin_us)(void *);
    int (*enter)(void *, uint64_t deadline_us);
    void (*leave)(void *);
    void (*retain)(void *);
    void (*wake)(void *);
};
/* Stages in the order of the board's vendor kernel: domain 4 ON, then PLL_NPU,
 * then the shared SRAM routed to the NPU and the local clocks and resets. */
enum { A733_NPU_STARTUP_TOKENS, A733_NPU_STARTUP_SUPPLY, A733_NPU_STARTUP_PASS,
    A733_NPU_STARTUP_ROW, A733_NPU_STARTUP_ENABLE, A733_NPU_STARTUP_OPEN,
    A733_NPU_STARTUP_SETTLE, A733_NPU_STARTUP_FINAL, A733_NPU_STARTUP_READY,
    A733_NPU_STARTUP_STOPPED, A733_NPU_STARTUP_POWER_OFF_WAIT,
    A733_NPU_STARTUP_POWER_OFF, A733_NPU_STARTUP_POWER_ON_WAIT };
/* Board policy always prohibits physical domain-4 OFF. These bits explain
 * the retained first refusal; VERIFIED is a prior supply observation, not a
 * fresh electrical measurement or proof of exclusive physical ownership. */
#define A733_NPU_OFF_SHARED_SUPPLY (1u << 0)
#define A733_NPU_OFF_SHARED_SRAM (1u << 1)
#define A733_NPU_OFF_SUPPLY_VERIFIED (1u << 2)
struct a733_npu_startup {
    struct a733_npu_startup_config config;
    struct a733_npu_startup_providers providers;
    struct a733_npu_startup_ops ops;
    void *cookie;
    /* The row's request field is written by the bootstrap task and its answer
     * field by the power service task (a733_power_domain_row.h). */
    struct a733_power_domain_row row;
    struct a733_clock_token clock;
    struct a733_rail_token rail;
    struct a733_gpu_resource_lease pck;
    TaskHandle_t task;
    a733_clock_mask_t shared;
    uint64_t last_now, wait_until;
    unsigned initialized, stage, failed, register_held;
    uint32_t pll_inherited; /* Reserved BIT24 captured once before any write; never programmed. */
    /* 1 when the register pass found PLL_NPU locked at the profile with its
     * output gate open, as an earlier startup in this power lifetime left it. */
    unsigned pll_adopted;
    /* 1 once PLL_NPU has passed its LOCK samples. Bootstrap task only. */
    unsigned pll_locked;
    /* The selected profile's factor field: 0 until the register pass selects
     * the vendor's operating point for the SID speed bin, or the profile
     * a733_npu_startup_rate chose before the scheduler. */
    uint32_t pll_factors;
    /* 1 when the register pass found PLL_NPU locked at the other profile with
     * its output gate open; the enable stage then changes its rate. */
    unsigned pll_retune;
    /* Counter microseconds of the first step and of READY. Written by the
     * bootstrap task; readable by a client once the service is active. */
    uint64_t entry_us, ready_us;
    /* Reserved legacy physical-transition telemetry. Unsupported OFF/restart
     * leaves these fields unchanged; refusal observations are appended below. */
    uint64_t power_off_request_us, power_off_ack_us, power_on_request_us, power_on_ack_us;
    unsigned power_request, power_off_policy, power_off_status, power_on_policy, power_on_status;
    /* 1 from the readback that shows the shared SRAM routed to the NPU until
     * local stop routes it back. Bootstrap task only. */
    unsigned sram_routed;
    /* 1 from READY until stop or a failure: the only state in which the NPU
     * register window may be accessed. Written by the bootstrap task with
     * release order; read by the service worker before each access. */
    atomic_uint window_open;
    /* First physical-OFF refusal, sampled only from the provider's retained state.
     * No PMIC or domain access is needed to enforce the board policy.
     * off_counted is UINT32_MAX if the service request was still pending. */
    unsigned off_refusal, off_authority, off_request, off_counted, off_sram_routed;
    uint64_t off_rail_shared, off_rail_exclusive;
    /* The first fault's place in the board's fault order (a733_fault_order.h), zero while healthy, and how its
     * containment ended (A733_NPU_CONTAINED and the values after it), zero until it ran. Bootstrap task only. */
    uint32_t fault_order;
    unsigned contained;
};
/* A startup fault ends, once, on the bootstrap task, with the NPU's own block stopped as local stop leaves it: under
 * the register lock, the module gate (CCU+0xb00 bit 31), the bus gate (CCU+0xb04 bit 0), then the AHB, AXI and core
 * resets (CCU+0xb04 bits 18, 17, 16) asserted, each read back, and the shared SRAM routed back to the CPU if it was
 * routed to the NPU. PLL_NPU, the SRAM reset (bit 19), PCK domain 4 and the tokens stay as they are. */
enum { A733_NPU_CONTAINED=1,        /* local stop done, read back */
       A733_NPU_CONTAIN_NO_LOCK=2,  /* the register lock was not had within A733_NPU_CONTAIN_US: left as it was */
       A733_NPU_CONTAIN_WRITE=3,    /* a write or its readback failed */
       A733_NPU_CONTAIN_UNOWNED=4,  /* failed before the NPU-local clock token: the words are not the NPU's to write */
       A733_NPU_CONTAIN_REFUSAL=5 };/* a refused physical OFF, which makes no register access (power_off, below) */
/* The containment's wait for the register lock. Each holder keeps it for a bounded register sequence; one that keeps
 * it longer is itself stuck. Chosen as two 1 ms scheduler ticks, not measured. */
#define A733_NPU_CONTAIN_US 2000u
/* EL1, before the power service first runs: registers the domain-4 row of S for OWNER, with S's rail token, and marks
 * the supply settled (no image path changes DCDC2 before the owner verifies it; docs/g2d-os.md). An OS image calls this
 * at boot, because its NPU is constructed at the application's open, long after the power service has run. */
int a733_npu_startup_register(struct a733_npu_startup *, struct a733_power_domains *, uint64_t owner);
/* EL1: copies the configuration and providers. It takes the row a733_npu_startup_register registered for the same
 * domains and owner, or, before the power service first runs, registers it itself. */
int a733_npu_startup_init(struct a733_npu_startup *, const struct a733_npu_startup_config *,
    const struct a733_npu_startup_providers *, const struct a733_npu_startup_ops *, void *cookie);
int a733_npu_startup_bind_task(struct a733_npu_startup *, TaskHandle_t);
/* The default is the operating point the vendor driver selects for the SID
 * speed bin: 852 MHz at 800 mV for vf0201, vf0400 and vf0500; every other bin
 * is refused by the register pass, before any write, because its point needs
 * another DCDC2 voltage or it has no row. After init, before bind and before
 * the scheduler, this selects an optional mode instead: 492 MHz, or 852 MHz,
 * which the register pass admits only for a bin whose column lists 800 mV
 * for it. Both run at the inherited 800 mV. */
int a733_npu_startup_rate(struct a733_npu_startup *, unsigned mhz);
/* The bound EL1 bootstrap task only. READY once the NPU is powered, clocked
 * and out of reset; PENDING while a wait is open; RETAINED after a failure. */
enum a733_npu_platform_result a733_npu_startup_step(struct a733_npu_startup *);
/* After a successful controller CLOSE, the bound task only: the local stop
 * table in one locked pass. READY when stopped. */
enum a733_npu_platform_result a733_npu_startup_stop(struct a733_npu_startup *);
/* After local stop, the bound task only: PLL_NPU to 492 or 852 MHz in the
 * vendor's rate change, while the NPU's gates stay closed and its resets
 * asserted, as the vendor changes the NPU clock only while no NPU core is
 * powered. 852 MHz needs a speed bin whose column lists it at 800 mV. 1 when
 * PLL_NPU runs at mhz (no write when it already did); 0 when nothing was
 * written (another stage, another rate or bin, the register lock busy, or a
 * state other than the stopped one); -1 after a fault, which retains the
 * startup as every startup fault does. */
int a733_npu_startup_retune(struct a733_npu_startup *, unsigned mhz);
/* A new stopped-provider command, with its own fixed absolute deadline.
 * The caller is the NPU's owner, which is still live.
 * Checks retained ownership and time even at the current rate. Does not alter
 * config.deadline_us, reopen the register window or authorize a restart. */
int a733_npu_startup_retune_until(struct a733_npu_startup *, unsigned mhz, uint64_t deadline_us);
/* The service activation check, on the bound task: 1 when READY and no
 * shared provider has failed, 0 before READY, -1 after a failure or from
 * another task. No register access. */
int a733_npu_startup_prepared(struct a733_npu_startup *);
/* Original bootstrap task, after normal CLOSE and local STOPPED. Retains the
 * registered row, tokens, SRAM grant and deadline; no acquire, OFF or reset
 * recovery. Reuses the adopted PLL/local-open stages. Failure is terminal. */
enum a733_npu_platform_result a733_npu_startup_restart(struct a733_npu_startup *);
/* Physical domain-4 OFF and its paired restart are unsupported on this
 * board: shared SRAM/ROM requires domain 4 ON, and DCDC2 also supplies SoC
 * and DRAM. Both refuse with RETAINED, preserve ownership and latch failure.
 * The first refusal records retained observations without MMIO/PMIC access.
 * Use stop/restart for the supported local clock and reset operation. */
enum a733_npu_platform_result a733_npu_startup_power_off(struct a733_npu_startup *);
enum a733_npu_platform_result a733_npu_startup_power_restart(struct a733_npu_startup *);
/* Bound bootstrap only: a fault found outside the startup (a failed restart
 * handshake, a runtime fault): close software register admission and contain
 * the block as every startup fault does (A733_NPU_CONTAINED). No token
 * release or ownership reset. The caller makes sure no job is running. */
void a733_npu_startup_retain(struct a733_npu_startup *);
/* The bound task, after a PENDING step: the ticks to block in
 * ulTaskNotifyTake(pdTRUE, ticks) before the next step. A wait for the
 * supply or the domain-4 row ends with the power service's notification and
 * otherwise at its deadline; the 2 ms settle wakes on the last tick before
 * its end, and the step spins the remainder. 0 means step again at once. */
uint32_t a733_npu_startup_wait_ticks(struct a733_npu_startup *);
/* Any task, before each NPU register access: 1 only while the startup is
 * READY, which requires the shared SRAM routed to the NPU. One acquire load. */
static inline int a733_npu_startup_window_open(const struct a733_npu_startup *s)
{
    return s && atomic_load_explicit(&s->window_open, memory_order_acquire) == 1;
}
#endif
