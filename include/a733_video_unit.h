/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNSTONE_A733_VIDEO_UNIT_H
#define SUNSTONE_A733_VIDEO_UNIT_H
#include "a733_clock_leases.h"
#include "a733_gpu_resources.h"
#include "a733_power_domain_row.h"

/* Resource core shared by the VE decoder and encoder bindings. One immutable
 * descriptor names the unit's fixed registers; the core supplies lease
 * validation, the register mutex, ordered accesses, parent/fabric admission,
 * the cold start, the inherited powered baseline and compound identity.
 * The bindings supply the register sequences for each hold and keep the
 * codec job contracts, register allowlists and preparation local.
 * The core acquires nothing; it borrows the binding's leases and retains them
 * after every uncertain access. It never keeps the register mutex past a
 * failure: the clock, USB and other drivers need it. */
struct a733_video_unit_desc {
    uintptr_t ve, pck;      /* Codec window and PCK power-domain base. */
    uint32_t module;        /* CCU module clock register offset. */
    uint32_t bus;           /* CCU 0xa8c reset-deassert and bus-gate bits. */
    uint32_t mbus[3];       /* Local gates at CCU 0x5c0, 0x5e0 and 0x5e4. */
    uint32_t autonomous[2]; /* CCU 0x1b10 mask and powered value; mask 0 skips. */
    unsigned irq;           /* GIC interrupt ID; masked, level, inactive. */
    unsigned ve0_mux;       /* Module bit 24 value that selects PLL_VE0. */
    a733_clock_mask_t exclusive;
    uint32_t identity;      /* VE offset of the 0xe0/0xe4/0xf0 identity block. */
    uint32_t feature[2];    /* Accepted identity-block +0xf0 values. */
    const uint64_t *versions;
    unsigned version_count;
};
/* How a unit starts: from the state an earlier owner left (INHERITED), or from the boot ROM's FEL state (COLD_NS_ROM),
 * which powers the domain through the owner's row and programs the unit's PLL_VE. */
enum a733_video_start { A733_VIDEO_INHERITED = 0, A733_VIDEO_COLD_NS_ROM = 1 };
/* The unit keeps one immutable copy of the binding's clock and power leases.
 * A cold start needs the registered power row for that engine. */
struct a733_video_platform_config {
    struct a733_clock_leases *clocks;
    struct a733_clock_token clock;
    struct a733_gpu_resource_manager *power;
    struct a733_gpu_resource_lease pck;
    unsigned power_client;
    uint64_t owner, handoff;
    uint32_t module, module_hz, fabric[3], fabric_hz[3];
    enum a733_video_start start;
    struct a733_power_domain_row *row;
};
/* The vendor operating point of both units on every speed bin: 624 MHz at
 * 800 mV (sun60iw2p1-cpu-vf.dtsi ve-opp-table, lines 2142-2189). VDD-VE is on
 * DCDC2 with VDD-SYS and VDD-DRAM (board schematic v1.2, sheet 6, and the
 * power sequence on sheet 2), which the applications admit at 800 mV. Module
 * mux 1 at divider 1 selects the vendor parent: PLL_VE0 for the decoder
 * (sun60iw2p1.dtsi ve node), PLL_VE1 for the encoder (ve2 node). Each
 * cold start at this point programs the selected PLL with N=78, P0=3, M1=1, a 1,872 MHz
 * oscillator divided by 3. */
#define A733_VIDEO_VENDOR_MODULE UINT32_C(0x01000000)
#define A733_VIDEO_VENDOR_HZ UINT32_C(624000000)
#define A733_VIDEO_PLL_FACTORS UINT32_C(0x00204d00)
/* enter returns 1 acquired, 0 effect-free busy, -1 uncertain; leave exactly 1.
 * read/write return exactly 1 after the access and its completion barrier;
 * write takes width 1 or 4. */
struct a733_video_unit_ops {
    int (*now_us)(void *,uint64_t *);
    int (*enter)(void *,uint64_t);
    int (*leave)(void *);
    int (*read)(void *,uintptr_t,uint32_t *);
    int (*write)(void *,uintptr_t,unsigned,uint32_t);
    /* Optional: a plain per-core microsecond clock in now_us's timebase, which times the PLL lock-wait gaps without
     * the shared monotonic clock's compare-and-swap. NULL uses now_us. */
    int (*spin_now_us)(void *,uint64_t *);
    /* Optional: n offset and value pairs written to base + offset, in order, with ordering barriers around the batch.
     * The caller checks every offset against its allowlist. Exactly 1 after the completion barrier. */
    int (*write_batch)(void *,uintptr_t base,const uint32_t (*)[2],unsigned);
};
/* What a cold start saw, for the caller's record: the three critical gates
 * at entry and at A1, the 0x5e4 word written and read back when the gate was
 * opened (zero when no write was needed), the times (binding clock, us) at
 * the start and end of the entry hold, the row's ON answer, the end of hold
 * A, the end of the PLL lock wait after its settle, the end of hold B, and
 * the start and end of the close's hold, and the lock wait's PLL reads. */
struct a733_video_cold_record {
    uint32_t entry_gates[3], gates[3], mclk_written, mclk_readback;
    uint64_t entry_at, entered_at, on_at, hold_a_at, locked_at, hold_b_at;
    uint64_t close_at, closed_at; /* after the close's lock; after its unlock */
    unsigned lock_reads;
    uint32_t vcu[2]; /* VE+0x804 read before the pulse's set and before its clear write */
};
struct a733_video_unit {
    const struct a733_video_unit_desc *desc;
    struct a733_video_platform_config config;
    struct a733_video_unit_ops ops;
    void *cookie;
    uint64_t token,deadline,last_now;
    a733_clock_mask_t shared;
    uint32_t selected_mhz[3];
    unsigned initialized,failed,locked;
    /* Why a unit failed: uncertain, an access or a mutex operation that did not return exactly 1 (its effect is
     * unknown); late, a deadline check that found the deadline passed. The address and word of the latest read (the
     * address alone for a write that did not complete), which is the word a refused comparison judged. */
    unsigned uncertain,late;
    uintptr_t last_address;
    uint32_t last_word;
    uint32_t identity[3]; /* the identity block's +0xf0, +0xe0 and +0xe4 words as last read */
    /* PLL programming: the entry state, bit 24 as read, progress, and the
     * lock wait's PLL reads. */
    uint32_t pll_inherited;
    unsigned program_pll,pll_state,pll_started,pll_locked,pll_done,pll_reads;
    unsigned cold_step,requested,rom_checked;
    struct a733_video_cold_record cold;
};
extern const struct a733_video_unit_desc a733_video_decoder_unit,a733_video_encoder_unit;
/* After a close that left the unit in its entry state: forget the start's progress (PLL state, lock and deadline) so that the
 * next start reads the entry state again and runs from its beginning. The identity and the leases stay. */
void a733_video_unit_rearm(struct a733_video_unit *);
/* Each binding supplies its three register sequences. The unit runs each
 * under the register lock and waits for power and PLL lock outside it.
 * Return 1 on success, 0 to resume after contention or a pending row, -1 on failure. */
typedef int (*a733_video_hold)(struct a733_video_unit *);
int a733_video_unit_start(struct a733_video_unit *,a733_video_hold entry,a733_video_hold hold_a,a733_video_hold hold_b);
/* A failure after the read-only entry and power request requires close. */
int a733_video_unit_written(const struct a733_video_unit *);

/* The fifteen words of the published nonsecure boot ROM that bind the cold start to the silicon it was derived on. The
 * ROM is immutable, so a read needs no register lock; the deadline is checked once, before the reads. 1 when every word
 * equals the table, 0 on a difference, a refused read (uncertain) or the deadline. */
/* The results of an open that ends neither done nor pending (a733_video_decoder_open, a733_video_encoder_open). */
enum { A733_VIDEO_OPEN_REFUSED = -1, A733_VIDEO_OPEN_FAULT = -2 };
struct a733_video_rom_word {uint32_t address,word;};
extern const struct a733_video_rom_word a733_video_rom_identity[15];
int a733_video_unit_rom_matches(struct a733_video_unit *);


/* Pure scope derivation: fabric sources/rates, the selected VE PLL and PERI0.
 * A programmed PLL is left out of the shared scopes. */
int a733_video_unit_scopes(const struct a733_video_unit_desc *,const struct a733_video_platform_config *,
    a733_clock_mask_t *);
/* The exclusive scopes: the descriptor's, plus the selected PLL_VE when the
 * configuration programs it. */
a733_clock_mask_t a733_video_unit_exclusive(const struct a733_video_unit_desc *,
    const struct a733_video_platform_config *);
/* Requires the exclusive scopes, exact shared scopes and a stable OSC|PCK
 * lease. Returns 1 initialized, 0 refused without effects. */
int a733_video_unit_init(struct a733_video_unit *,const struct a733_video_unit_desc *,
    const struct a733_video_platform_config *,const struct a733_video_unit_ops *,void *);
/* Mark terminal failure; every later operation refuses. Returns -1. */
int a733_video_unit_fail(struct a733_video_unit *);
/* Monotonic time from now_us; refusal or regression fails the unit. */
int a733_video_unit_now(struct a733_video_unit *,uint64_t *);
int a733_video_unit_timely(struct a733_video_unit *);
/* Both leases healthy: 1. A registry busy beyond 2 ms or the deadline: 0.
 * Anything else fails the unit: -1. */
int a733_video_unit_held(struct a733_video_unit *);
int a733_video_unit_lock(struct a733_video_unit *);
int a733_video_unit_unlock(struct a733_video_unit *);
/* Accesses require the held mutex and fail the unit on any uncertainty. They do not read the clock: lock and
 * unlock check the deadline once per hold. */
int a733_video_unit_read(struct a733_video_unit *,uintptr_t,uint32_t *);
/* One read made without the register mutex, for a word that no other task writes while the unit holds its tokens (the
 * PLL_VE0 control word in the lock wait) or that never changes (the boot ROM). Refused, 0, while the unit holds the
 * mutex or has failed, with the record untouched. A read the operation does not complete marks the access uncertain
 * and records its address, -1; the unit is not failed here, and the caller refuses. On success it records the address
 * and the word, 1. No deadline check: the caller checks the clock as often as its wait needs. */
int a733_video_unit_read_unlocked(struct a733_video_unit *,uintptr_t,uint32_t *);
int a733_video_unit_write(struct a733_video_unit *,uintptr_t,unsigned,uint32_t);
/* Pairs written under the held mutex through the ops' write_batch when it has one, else one
 * write each. Fails the unit on any uncertainty. */
int a733_video_unit_write_batch(struct a733_video_unit *,uintptr_t base,const uint32_t (*)[2],unsigned);
int a733_video_unit_check(struct a733_video_unit *,uintptr_t,uint32_t mask,uint32_t expected);
/* Read-modify-write of mask bits, then verify the readback. */
int a733_video_unit_update(struct a733_video_unit *,uintptr_t,uint32_t mask,uint32_t value);
/* Read-modify-write of mask bits with no readback, for a register the vendor writes without one and whose readback
 * no source documents: the word read before the write is stored through before (may be NULL). 1 written. */
int a733_video_unit_rmw(struct a733_video_unit *,uintptr_t,uint32_t mask,uint32_t value,uint32_t *before);
/* Fabric words, DCXO/reference, selected VE PLL, PERI0 outputs and the shared
 * PCK clock gate, in that order. Returns 1 when all match the configuration. */
int a733_video_unit_clocks(struct a733_video_unit *);
/* The same checks for a cold start. A programmed PLL may instead be disabled
 * (enable, lock enable, LOCK and output gate clear, lock levels zero, nothing
 * set outside the documented fields but reserved bit 24, which is kept), or
 * enabled at the vendor factors with its output closed and lock enable either
 * way. One that already runs
 * the vendor profile with its output open is adopted. */
int a733_video_unit_clocks_entry(struct a733_video_unit *);
/* PLL_VE0 programming after a733_video_unit_clocks_entry, with the module
 * gate closed. Each returns 1 at once when nothing is programmed or the PLL
 * was adopted, 1 when its part is done and 0 refused; uncertain accesses fail
 * the unit.
 * start, under the held mutex: the module selector and divider, then the
 * manual's enable method 2 up to lock enable, or for a PLL left enabled with
 * its output closed, lock enable cleared and set again.
 * wait, without the mutex: the shared LOCK qualification (a733_pll_lock.h),
 * at most about 420 us of spinning.
 * open, under the held mutex: the output gate. */
int a733_video_unit_pll_start(struct a733_video_unit *);
int a733_video_unit_pll_wait(struct a733_video_unit *);
int a733_video_unit_pll_open(struct a733_video_unit *);
/* stop, under the held mutex with the module gate closed: the output gate,
 * lock enable, enable and LDO cleared in that order (ccu_gate.c
 * ccu_pll_gate_helper_disable), leaving the factors and bit 24. 1 at once
 * when nothing is programmed or pll_start has not run. */
int a733_video_unit_pll_stop(struct a733_video_unit *);
/* Clocks plus PCK ON, module/bus/local gates, autonomous power control and a
 * masked, inactive, level-triggered interrupt. No VE register is read. The
 * PCK policy and status reads stay although the decoder's cold start follows
 * the owner's ON answer: the encoder, on domain 3, shares this baseline and
 * has no row. */
int a733_video_unit_baseline(struct a733_video_unit *);
/* GIC distributor idle, interrupt masked, not pending or active, level. */
int a733_video_unit_irq_quiet(struct a733_video_unit *);
/* Read the identity block; returns 1 for an accepted feature word and listed
 * compound version, which is stored through the pointer in either case. The
 * words read are kept in identity. */
int a733_video_unit_identity(struct a733_video_unit *,uint64_t *);
/* Check once that every page a video binding accesses is identity-mapped Device-nGnRnE: 1 when it is. The decoder
 * and encoder inits call it, so the page walks fall outside every hold; the first native access makes the check if
 * no init has. Non-AArch64 builds return 0. */
int a733_video_unit_native_map(void);
/* Lowest native access for one allowlisted physical address on a checked
 * page: DSB SY before and after, volatile access. A nonzero owned mask
 * refuses a write that changes any bit outside it. Callers apply their
 * allowlists first. Non-AArch64 builds refuse. */
int a733_video_unit_native_read(uintptr_t,uint32_t *);
int a733_video_unit_native_write(uintptr_t,unsigned,uint32_t owned,uint32_t);
/* The window's pairs as plain stores between two DSB SY instructions on pages already checked: 1, or -1 for an address
 * outside the window page or an unchecked mapping. Non-AArch64 builds refuse. */
int a733_video_unit_native_write_batch(uintptr_t base,const uint32_t (*)[2],unsigned);
#endif
