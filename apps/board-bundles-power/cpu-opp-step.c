/* SPDX-License-Identifier: Apache-2.0 */
/* Board bundles 20 to 24 and 30 to 33: the CPU operating-point steps of
 * docs/designs/cpu-top-opp.md on the returning CPU0 image of bundle 15. Cores
 * 6 and 7 stay powered off. OPP_BUNDLE selects the step's plan:
 *
 *   20  step 1: CPU-B 1014 -> 1404 -> 1014 MHz at 800 mV;
 *   21  step 3: DCDC3 800 -> 1050 -> 800 mV with CPU-B held at 1014 MHz;
 *   22  step 2: CPU-L to 1196 MHz, then the DSU to 780 MHz, at 800 mV;
 *   23  step 4: CPU-B to 2002 MHz at 1050 mV, the DSU to 910 MHz, then the
 *       DSU to 598 MHz and CPU-B back to 1014 MHz at 800 mV;
 *   24  step 5: CPU-L to 1794 MHz at 1000 mV, then the DSU to 1274 MHz;
 *   30  step 6, first image: CPU-L 1794 MHz at 1000 mV and the DSU 1274 MHz,
 *       then DCDC3 1050 mV with CPU-B held at 1014 MHz; the rails stay for
 *       the ROM return;
 *   31  step 6, read-back before the workload: DCDC5 1000 mV and DCDC3
 *       1050 mV must have survived the ROM return, and the three domains
 *       must read the boot PLL and mux words; no write;
 *   32  step 6, read-back after the workload: temperatures, rails and the
 *       boot clock words, which the workload's own CPU-B lowering and the
 *       ROM return leave; no write;
 *   33  require all boot clock words, then lower DCDC3 and then DCDC5 to
 *       800 mV with their clocks held. Either rail may enter at any voltage
 *       from 800 mV to the bin's top point on that rail; a rail already at
 *       800 mV gets no write.
 *
 * Set step6-set-5 ran 30 to 32 as bundles 25 to 27, before the GPU and
 * clock-audit rows took those numbers.
 *
 * The FEL ROM's clock setup writes the CPU-L and DSU PLLs only: on each
 * return CPU-L and the DSU read 494 MHz again, but CPU-B keeps the PLL word
 * the last image left (board-session-cpu-top-opp-7, the bundle now numbered 31). Every plan
 * is admitted only with CPU-B at 1014 MHz and ends with it there, and a
 * DCDC3 write runs with the CPU-B clock lease held and CPU-B at 1014 MHz.
 *
 * The client task owns the thermal driver, the thermal policy and the CPU
 * clock driver. It reads one full sensor set and inspects the three CPU
 * domains read-only (DCDC5 and DCDC3 snapshots; PLL, mux, pattern and LFM
 * words). It admits the step only at the NORMAL thermal level with every
 * sensor below OPP_LIMIT_MC, on bin vf0400, with DCDC3 and DCDC5 at the
 * plan's entry voltages (800 mV unless it names others; bundle 33 accepts a
 * range), CPU-B at 1014 MHz, CPU-L and the DSU on decodable PLL rates and
 * every pattern and LFM enable clear; otherwise it returns with a REFUSED
 * line before any write. The rails are checked after the clock words. Each clock change goes through the driver in 200 us
 * bursts and is followed by a check of the rail voltage it planned. A sensor
 * set follows each change that raises a rate or a voltage; a sensor at or
 * above OPP_LIMIT_MC, or a level other than NORMAL, stops the step: what it
 * raised is lowered again (the DSU to 598 MHz, the clusters to 1014 MHz,
 * DCDC3 to 800 mV) and the image returns with a STOPPED line. CPU0's rate is
 * measured with its cycle counter against CNTPCT around each CPU-L change. No
 * step reads or depends on the memory bus clock. At the end the three domains
 * are inspected again and must read the plan's rates and rails; a last sensor
 * set follows, the converter is disabled and the PMIC service parked. */
#include "power.h"
#include "platform.h"
#include "a733_range.h"
#include "a733_mmio.h"
#include "a733_clock_reference.h"
#include "a733_thermal.h"
#include "a733_cpu_clock.h"
#include "a733_cpu_pmu.h"

#ifndef OPP_BUNDLE
#define OPP_BUNDLE 20
#endif
#define CPU_OWNER 4u
#define THERMAL_OWNER 5u
#define VOLT_OWNER 6u
#define BASE_MHZ 1014u  /* CPU-B rate that the boot firmware leaves. */
#define STEP_BIN 4u     /* Column vf0400: SID code 0x04, port 3-3's fuse word 0x496. */
#define BOOT_MV 800u    /* DCDC3 and DCDC5 at selector 0x1e (bit 7 set: 0x9e). */
/* Thermal stop: the board kernel's first passive trip of both CPU zones
 * (sun60iw2p1.dtsi cpul_threshold and cpub_threshold, 70 C). */
#define OPP_LIMIT_MC 70000
#define REQUEST_US 120000u
#define BURST_US 200u
#define VOLT_SETTLE_US 1000u /* The vendor's wait for any change of up to 250 mV. */
#define RATE_TICKS 24000u    /* 1 ms of the 24 MHz counter. */

enum { OP_CLOCK, OP_VOLT, OP_RATE };
/* OP_CLOCK: one domain to mhz, with mv the planned voltage of its rail.
 * OP_VOLT: the domain's rail to mv with its supplied clocks held.
 * OP_RATE: measure CPU0. */
struct op { uint8_t kind, domain; uint16_t mhz, mv; };
struct plan {
    const char *text;              /* BEGIN and COMPLETE text. */
    uint32_t clusters, max_mhz[2]; /* Unused: the plan layout's former grant words. */
    unsigned count;
    struct op ops[6];
    uint16_t entry_mv[2];          /* DCDC5 and DCDC3 at admission; 0: 800 mV. */
};
#if OPP_BUNDLE == 20
static const struct plan plan = {"CPU-B 1404 MHz and back to 1014 MHz at 800 mV, no PMIC write",
    1u << A733_CPU_BIG, {0, 1404}, 2,
    {{OP_CLOCK, A733_CPU_BIG, 1404, 800}, {OP_CLOCK, A733_CPU_BIG, 1014, 800}}, {0, 0}};
#elif OPP_BUNDLE == 21
static const struct plan plan = {"DCDC3 1050 mV and back to 800 mV, CPU-B held at 1014 MHz",
    0, {0, 0}, 2, {{OP_VOLT, A733_CPU_BIG, 0, 1050}, {OP_VOLT, A733_CPU_BIG, 0, 800}}, {0, 0}};
#elif OPP_BUNDLE == 22
static const struct plan plan = {"CPU-L 1196 MHz and the DSU 780 MHz at 800 mV",
    1u << A733_CPU_LITTLE, {1196, 0}, 4,
    {{OP_RATE, 0, 0, 0}, {OP_CLOCK, A733_CPU_LITTLE, 1196, 800}, {OP_RATE, 0, 0, 0},
     {OP_CLOCK, A733_CPU_DSU, 780, 800}}, {0, 0}};
#elif OPP_BUNDLE == 23
static const struct plan plan = {"CPU-B 2002 MHz at 1050 mV with the DSU at 910 MHz, then CPU-B 1014 MHz at 800 mV",
    (1u << A733_CPU_LITTLE) | (1u << A733_CPU_BIG), {1196, 2002}, 4,
    {{OP_CLOCK, A733_CPU_BIG, 2002, 1050}, {OP_CLOCK, A733_CPU_DSU, 910, 800},
     {OP_CLOCK, A733_CPU_DSU, 598, 800}, {OP_CLOCK, A733_CPU_BIG, 1014, 800}}, {0, 0}};
#elif OPP_BUNDLE == 24
static const struct plan plan = {"CPU-L 1794 MHz at 1000 mV and the DSU 1274 MHz",
    1u << A733_CPU_LITTLE, {1794, 0}, 4,
    {{OP_RATE, 0, 0, 0}, {OP_CLOCK, A733_CPU_LITTLE, 1794, 1000}, {OP_RATE, 0, 0, 0},
     {OP_CLOCK, A733_CPU_DSU, 1274, 1000}}, {0, 0}};
#elif OPP_BUNDLE == 30
/* Step 6, before the workload: DCDC5 to 1000 mV through CPU-L's top point
 * and the DSU's, then DCDC3 to 1050 mV with CPU-B held at 1014 MHz. The ROM
 * return resets CPU-L and the DSU and keeps the rails, which bundle 31 reads
 * back; CPU-B, which the ROM does not reset, never leaves 1014 MHz here. */
static const struct plan plan = {"CPU-L 1794 MHz and DCDC5 1000 mV, the DSU 1274 MHz, DCDC3 1050 mV with CPU-B at 1014 MHz",
    1u << A733_CPU_LITTLE, {1794, 0}, 3,
    {{OP_CLOCK, A733_CPU_LITTLE, 1794, 1000}, {OP_CLOCK, A733_CPU_DSU, 1274, 1000},
     {OP_VOLT, A733_CPU_BIG, 0, 1050}}, {0, 0}};
#elif OPP_BUNDLE == 31 || OPP_BUNDLE == 32
/* Step 6 read-backs with no clock or PMIC write: DCDC5 1000 mV and DCDC3
 * 1050 mV kept across the ROM return, and the three domains at their boot
 * words, before the workload (31) and after it (32). */
static const struct plan plan = {OPP_BUNDLE == 31 ? "DCDC5 1000 mV and DCDC3 1050 mV kept across the ROM return, read only"
                                                  : "temperatures, rails and boot clock words after the top-point workload, read only",
    0, {0, 0}, 0, {{OP_RATE, 0, 0, 0}}, {1000, 1050}};
#elif OPP_BUNDLE == 33
/* Successful-set cleanup only: all boot clocks before either rail falls.
 * A failed workload can retain running secondaries and is not an input. */
#ifdef OS_CPU_RETURN_DCDC3_800
/* The OS CPU driver already lowered CPU-B and DCDC3. This exact variant
 * never writes DCDC3; the common admission still checks all boot clocks. */
__attribute__((used,retain)) const uint64_t os_cpu_return_rail_profile[4]={
    UINT64_C(0x31524c4941525043),1,800000,1000000};
static const struct plan plan = {"DCDC5 restored to 800 mV with DCDC3 already at 800 mV and all boot clock words",
    0, {0, 0}, 1, {{OP_VOLT, A733_CPU_LITTLE, 0, 800}}, {1000, 800}};
#else
/* Either rail enters at 800 mV up to the bin's top point on that rail: a
 * top-point image that fails before restoring them leaves DCDC5 1000 mV and
 * DCDC3 1050 mV, and a successful one leaves DCDC3 at 800 mV. */
#define ENTRY_RANGE 1
static const struct plan plan = {"DCDC3 and DCDC5 restored to 800 mV at boot clock words",
    0, {0, 0}, 2, {{OP_VOLT, A733_CPU_BIG, 0, 800}, {OP_VOLT, A733_CPU_LITTLE, 0, 800}}, {0, 0}};
#endif
#else
#error OPP_BUNDLE names no step
#endif
#define STR2(x) #x
#define STR(x) STR2(x)
#define BUNDLE "board bundle " STR(OPP_BUNDLE)

#define THS_BASE UINT32_C(0x02522000)
#define THS_CCU  UINT32_C(0x02002000)
#define THS_SID  UINT32_C(0x03006244)
#define THS_XO   UINT32_C(0x07090160)
#define THS_MASK UINT32_C(31)

static struct a733_clock_token thermal_token;
static struct a733_thermal_policy policy;
static struct a733_cpu_clock cpu;
static uint32_t thermal_seq;
static unsigned sets, thermal_active;

/* Neither analog interrupt may be pending or enabled. */
static int quiet(void)
{
    return !(a733_mmio_read32(0x03400000) & (1u << 31)) &&
           !((a733_mmio_read32(0x03400108) | a733_mmio_read32(0x03400208) | a733_mmio_read32(0x03400308)) & 0xc0);
}
static int ccu_update(uintptr_t a, uint32_t mask, uint32_t value)
{
    if (a733_platform_lock_enter(&bb_power.locks, A733_PLATFORM_REGISTER_LOCK, bb_power.deadline) != 1)
        return 0;
    const uint32_t next = (a733_mmio_read32_dsb_sy_both(a) & ~mask) | (value & mask);
    a733_mmio_write32_dsb_sy_both(a, next);
    const int ok = (a733_mmio_read32_dsb_sy_both(a) & mask) == (value & mask);
    a733_platform_lock_leave(&bb_power.locks, A733_PLATFORM_REGISTER_LOCK);
    return ok;
}
static int ths_update(unsigned offset, uint32_t mask, uint32_t value)
{
    const uintptr_t a = THS_BASE + offset;
    const uint32_t next = (a733_mmio_read32_dsb_sy_both(a) & ~mask) | (value & mask);
    a733_mmio_write32_dsb_sy_both(a, next);
    return a733_mmio_read32_dsb_sy_both(a) == next;
}
static int notify(void *unused, enum a733_thermal_level level)
{ (void)unused; (void)level; return 1; }

/* CPU clock callbacks: Device-nGnRnE accesses of the words that
 * a733_cpu_clock_address allows, with DSB SY after each mux write, as the OS
 * adapter (apps/os/cpu.c) makes them. */
static int cpu_now(void *unused, uint64_t *out)
{ (void)unused; return a733_counter_clock_now(&bb_power.counter, out); }
static int cpu_read(void *unused, uintptr_t a, uint32_t *v)
{
    (void)unused;
    if (!a733_cpu_clock_address(a, 0))
        return 0;
    *v = a733_mmio_read32(a);
    return 1;
}
static int cpu_write(void *unused, uintptr_t a, uint32_t value)
{
    (void)unused;
    if (!a733_cpu_clock_address(a, 1))
        return 0;
    a733_mmio_write32(a, value);
    a733_mmio_dsb_sy();
    return 1;
}

static int hottest_mc;
static void rail_state(void);

static _Noreturn void fail(const char *what)
{
    rail_state();
    struct bb_line l;
    bb_line_start(&l, "STEP");
    bb_line_dec(&l, "state", cpu.state);
    bb_line_dec(&l, "cluster", cpu.cluster);
    bb_line_dec(&l, "failed", cpu.failed);
    bb_line_dec(&l, "parked", (uint64_t)a733_cpu_clock_parked(&cpu));
    bb_line_dec(&l, "thermal_active", thermal_active);
    bb_line_end(&l);
    bb_power_print(&l);
    bb_power_fail(what);
}
#define REQUIRE(v, what) do { if (!(v)) fail(what); } while (0)
static void thermal_stop(void);
/* The end of a controlled outcome: the converter is disabled and the PMIC
 * service parked, so the board returns in a recorded state. */
static _Noreturn void controlled(const char *word, const char *what)
{
    thermal_stop();
    bb_power_park();
    platform_puts(word);
    platform_puts(" " BUNDLE ": ");
    platform_puts(what);
    platform_puts("\n");
    platform_exit(1);
}
/* A refusal before any clock or PMIC write leaves the inherited state. */
static _Noreturn void refuse(const char *what) { controlled("REFUSED", what); }

/* One full set of the five sensors, then one policy update. Returns the
 * level in force. */
static __attribute__((noinline)) enum a733_thermal_level sensor_set(void)
{
    struct a733_thermal_sample set = {0};
    while (set.valid != 31) {
        REQUIRE(quiet() && (a733_mmio_read32_dsb_sy_both(THS_BASE + 0x04) & THS_MASK) == THS_MASK, "thermal read");
        const uint32_t flags = a733_mmio_read32_dsb_sy_both(THS_BASE + 0x20) & THS_MASK;
        const uint32_t crit = a733_mmio_read32_dsb_sy_both(THS_BASE + 0x24) & THS_MASK;
        const uint32_t off = a733_mmio_read32_dsb_sy_both(THS_BASE + 0x28) & THS_MASK;
        const uint32_t alarm = a733_mmio_read32_dsb_sy_both(THS_BASE + 0x2c) & THS_MASK;
        REQUIRE(!crit && !off && !alarm, "unexpected thermal events");
        for (unsigned i = 0; i < A733_THERMAL_SENSORS; ++i)
            if (flags & (1u << i)) {
                const uint16_t code = (uint16_t)(a733_mmio_read32_dsb_sy_both(THS_BASE + 0xc0 + 4 * i) & 4095u);
                int32_t mc;
                if (a733_thermal_temperature(code, &mc)) {
                    set.code[i] = code;
                    set.millicelsius[i] = mc;
                    set.valid |= (uint8_t)(1u << i);
                }
            }
        if (flags)
            a733_mmio_write32_dsb_sy_both(THS_BASE + 0x20, flags);
        if (set.valid != 31)
            bb_power_pause("thermal set deadline");
    }
    set.observed_us = bb_power_now();
    set.sequence = ++thermal_seq;
    const enum a733_thermal_level level =
        a733_thermal_policy_update(&policy, bb_power_now(), A733_THERMAL_SAMPLE, &set);
    struct bb_line l;
    bb_line_start(&l, "TEMP");
    bb_line_dec(&l, "set", sets++);
    bb_line_dec(&l, "level", level);
    static const char *const names[A733_THERMAL_SENSORS] = {"cpub_mc", "ddr_mc", "npu_mc", "cpul_mc", "gpu_mc"};
    for (unsigned i = 0; i < A733_THERMAL_SENSORS; ++i)
        bb_line_dec(&l, names[i], (uint64_t)(int64_t)set.millicelsius[i]);
    bb_line_end(&l);
    bb_power_print(&l);
    hottest_mc = set.millicelsius[0];
    for (unsigned i = 1; i < A733_THERMAL_SENSORS; ++i)
        if (set.millicelsius[i] > hottest_mc)
            hottest_mc = set.millicelsius[i];
    return level;
}

static __attribute__((noinline)) void thermal_start(void)
{
    REQUIRE(quiet(), "analog interrupts quiescent");
    const uint32_t osc = a733_mmio_read32_dsb_sy_both(THS_XO);
    const uint32_t ref = a733_mmio_read32_dsb_sy_both(THS_CCU);
    const uint32_t apb1 = a733_mmio_read32_dsb_sy_both(THS_CCU + 0x518) & UINT32_C(0x0300001f);
    const unsigned parent = apb1 >> 24, div = (apb1 & 31) + 1;
    const uint32_t hz = parent == 0 ? 24000000u : parent == 3 ? 600000000u : 0;
    REQUIRE(a733_clock_ref24_valid(osc, ref) && hz && !(hz % div), "APB1 selection");
    a733_clock_mask_t shared = A733_CLOCK_OSC | A733_CLOCK_REF | A733_CLOCK_FABRIC;
    if (parent == 3)
        shared |= A733_CLOCK_PERI0;
    REQUIRE(a733_clock_acquire(&bb_power.clocks, THERMAL_OWNER, shared, A733_CLOCK_THS | A733_CLOCK_GPADC24M,
                               bb_power.deadline, &thermal_token) == A733_CLOCK_OK, "exclusive analog lease");
    uint32_t efuse[3];
    for (unsigned i = 0; i < 3; ++i)
        efuse[i] = a733_mmio_read32_dsb_sy_both(THS_SID + 4 * i);
    struct a733_thermal_calibration cal;
    REQUIRE(a733_thermal_calibrate(efuse, &cal), "thermal calibration");
    const uint32_t source = a733_mmio_read32_dsb_sy_both(THS_CCU + 0xfc0);
    if (!(source & (UINT32_C(1) << 31))) {
        const uint32_t cold = a733_clock_dcxo_hz(osc) == 24000000u ? (UINT32_C(1) << 24) : 0;
        REQUIRE(ccu_update(THS_CCU + 0xfc0, UINT32_C(0x0700001f), cold) &&
                ccu_update(THS_CCU + 0xfc0, UINT32_C(1) << 31, UINT32_C(1) << 31), "GPADC24M enable");
    } else {
        REQUIRE(a733_clock_gpadc24m_valid(source, osc), "GPADC24M source");
    }
    REQUIRE(ccu_update(THS_CCU + 0xfe4, UINT32_C(1) << 16, UINT32_C(1) << 16) &&
            ccu_update(THS_CCU + 0xfe4, 1u, 1u), "THS clock and reset");
    REQUIRE(!(a733_mmio_read32_dsb_sy_both(THS_BASE + 0x04) & THS_MASK) &&
            !(a733_mmio_read32_dsb_sy_both(THS_BASE + 0x10) & THS_MASK) &&
            !(a733_mmio_read32_dsb_sy_both(THS_BASE + 0x14) & THS_MASK) &&
            !(a733_mmio_read32_dsb_sy_both(THS_BASE + 0x18) & THS_MASK), "inherited thermal service");
    for (unsigned i = 0; i < 3; ++i) {
        const uint32_t mask = i == 2 ? 4095u : UINT32_C(0x0fff0fff);
        uint32_t val = cal.correction[2 * i];
        if (i < 2)
            val |= (uint32_t)cal.correction[2 * i + 1] << 16;
        REQUIRE(ths_update(0xa0 + 4 * i, mask, val), "thermal calibration write");
    }
    REQUIRE(ths_update(0x00, UINT32_MAX, UINT32_C(0x01df002f)) &&
            ths_update(0x08, UINT32_C(0xfffff000), 28u << 12) &&
            ths_update(0x30, 7u, 5u), "thermal setup");
    a733_mmio_write32_dsb_sy_both(THS_BASE + 0x20, THS_MASK);
    a733_mmio_write32_dsb_sy_both(THS_BASE + 0x24, THS_MASK);
    a733_mmio_write32_dsb_sy_both(THS_BASE + 0x28, THS_MASK);
    a733_mmio_write32_dsb_sy_both(THS_BASE + 0x2c, THS_MASK);
    REQUIRE(ths_update(0x04, THS_MASK, THS_MASK), "thermal enable");
    thermal_active = 1;
    REQUIRE(a733_thermal_policy_init(&policy, bb_power_now(), notify, NULL), "thermal policy");
}

static __attribute__((noinline)) void thermal_stop(void)
{
    if (!thermal_active)
        return;
    REQUIRE(quiet() && !(a733_mmio_read32_dsb_sy_both(THS_BASE + 0x10) & THS_MASK) &&
            ths_update(0x14, THS_MASK, 0) && ths_update(0x18, THS_MASK, 0) &&
            ths_update(0x04, THS_MASK, 0), "thermal configured disable");
    thermal_active = 0;
}
/* The configured words of one domain and its pattern and LFM words. */
static void words(const char *label, enum a733_cpu_domain d)
{
    struct a733_cpu_clock_report r;
    REQUIRE(a733_cpu_clock_report(cpu_read, NULL, &r), "clock report");
    const struct a733_cpu_clock_domain *x = &r.domain[d];
    struct bb_line l;
    bb_line_start(&l, label);
    bb_line_hex(&l, "pll", x->pll);
    bb_line_hex(&l, "mux", x->select);
    bb_line_dec(&l, "mhz", x->decoded ? x->hz / 1000000u : 0);
    bb_line_hex(&l, "pat0", cpu.words[d][0]);
    bb_line_hex(&l, "pat1", cpu.words[d][1]);
    bb_line_hex(&l, "lfm", cpu.words[d][2]);
    bb_line_end(&l);
    bb_power_print(&l);
}

/* A request deadline that never passes the session's. */
static uint64_t request_deadline(void)
{
    const uint64_t end = bb_power_now() + REQUEST_US;
    return end < bb_power.deadline ? end : bb_power.deadline;
}

static enum a733_cpu_clock_status finish(enum a733_cpu_clock_status r)
{
    while (r == A733_CPU_CLOCK_PENDING) {
        vTaskDelay(1);
        r = a733_cpu_clock_burst(&cpu, BURST_US);
    }
    return r;
}

static const char *const before_label[A733_CPU_DOMAINS] = {"CPU-L before", "CPU-B before", "DSU before"};
static const char *const set_label[A733_CPU_DOMAINS] = {"CPU-L set", "CPU-B set", "DSU set"};
static const char *const after_label[A733_CPU_DOMAINS] = {"CPU-L after", "CPU-B after", "DSU after"};

static void inspect(enum a733_cpu_domain d, const char *label)
{
    REQUIRE(a733_cpu_clock_inspect(&cpu, d, request_deadline()) == A733_CPU_CLOCK_PENDING, "inspection start");
    REQUIRE(finish(A733_CPU_CLOCK_PENDING) == A733_CPU_CLOCK_COMPLETE, "inspection");
    words(label, d);
}

static unsigned supply(enum a733_cpu_domain d) { return d == A733_CPU_BIG; }
static uint32_t rail_mv[2] = {BOOT_MV, BOOT_MV}; /* Planned DCDC5 and DCDC3 voltages. */
static uint32_t now_mhz[A733_CPU_DOMAINS];        /* Rates the plan has set so far. */
static unsigned raised;                            /* Domains raised above entry; bit 3: DCDC3. */
static struct a733_cpu_clock_report entry;         /* The report at admission. */

/* One driver transition, then the rail voltage it planned. */
static void clock_change(enum a733_cpu_domain d, uint32_t mhz, uint32_t mv)
{
    const uint64_t start = bb_power_now();
    REQUIRE(a733_cpu_clock_request(&cpu, d, mhz, request_deadline()) == A733_CPU_CLOCK_PENDING,
            "transition admission");
    REQUIRE(finish(A733_CPU_CLOCK_PENDING) == A733_CPU_CLOCK_COMPLETE, "transition");
    const uint64_t end = bb_power_now();
    if (d != A733_CPU_DSU)
        rail_mv[supply(d)] = mv;
    REQUIRE(cpu.rail_uv[supply(d)] == rail_mv[supply(d)] * 1000u, "rail voltage other than planned");
    if (mhz > now_mhz[d])
        raised |= 1u << d;
    now_mhz[d] = mhz;
    words(set_label[d], d);
    struct bb_line l;
    bb_line_start(&l, "STEP");
    bb_line_dec(&l, "domain", d);
    bb_line_dec(&l, "mhz", cpu.applied_mhz[d]);
    bb_line_dec(&l, "dcdc5_uv", cpu.rail_uv[0]);
    bb_line_dec(&l, "dcdc3_uv", cpu.rail_uv[1]);
    bb_line_dec(&l, "parked_max_us", cpu.parked_max_us);
    bb_line_dec(&l, "elapsed_us", end - start);
    bb_line_end(&l);
    bb_power_print(&l);
}

#include "cpu-rail-change.h"

/* The rail change in progress at a failure: the rail, the helper's stage
 * (cpu-rail-change.h, 2 for the write request) and the provider's last
 * transfer. byte_index counts the request's finished byte transfers; the
 * selector write is transfer 6 and its reread transfer 7. selector is the
 * byte the provider last read, written the byte it last sent and readback
 * its reread. */
static void rail_state(void)
{
    if (cpu_rail_state.stage == CPU_RAIL_IDLE)
        return;
    struct bb_line l;
    bb_line_start(&l, "RAIL");
    bb_line_dec(&l, "rail", cpu_rail_state.rail);
    bb_line_dec(&l, "stage", cpu_rail_state.stage);
    bb_line_dec(&l, "byte_index", bb_power.pmic.byte_index);
    bb_line_hex(&l, "selector", bb_power.pmic.values[4]);
    bb_line_hex(&l, "written", bb_power.pmic.values[6]);
    bb_line_hex(&l, "readback", bb_power.pmic.values[7]);
    bb_line_end(&l);
    bb_power_print(&l);
}

/* Kept out of line so checks/os-cpu-return-rails.py can stop on each call. */
__attribute__((noinline)) static void rail_change(enum a733_cpu_domain domain, uint32_t mv)
{
    const unsigned r = supply(domain);
    struct a733_pmic_snapshot snapshot;
    cpu_rail_change(domain, rail_mv[r], mv, &snapshot);
    if (domain == A733_CPU_BIG && mv > rail_mv[r])
        raised |= 1u << 3;
    rail_mv[r] = mv;
    struct bb_line l;
    bb_line_start(&l, "VOLT");
    bb_line_hex(&l, domain == A733_CPU_BIG ? "dcdc3_selector" : "dcdc5_selector", snapshot.selector);
    bb_line_dec(&l, domain == A733_CPU_BIG ? "dcdc3_uv" : "dcdc5_uv", snapshot.programmed_uv);
    bb_line_end(&l);
    bb_power_print(&l);
}

/* CPU0's cycles over 1 ms of CNTPCT with IRQs masked, as bundle 4 measures
 * them; within 1% of CPU-L's configured rate. */
static void rate(void)
{
    struct a733_cpu_pmu_region region;
    struct a733_cpu_pmu_record record;
    uint64_t daif, now;
    __asm__ volatile("mrs %0, daif\n msr daifset, #2" : "=r"(daif) :: "memory");
    const int begun = a733_cpu_pmu_begin(&region);
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(now));
    const uint64_t until = now + RATE_TICKS;
    __asm__ volatile("1: mrs %0, cntpct_el0\n cmp %0, %1\n b.lo 1b" : "=&r"(now) : "r"(until) : "cc");
    const int ended = a733_cpu_pmu_end(&region, &record);
    __asm__ volatile("msr daif, %0" :: "r"(daif) : "memory");
    REQUIRE(begun == A733_CPU_PMU_OK && ended == A733_CPU_PMU_OK && record.ticks && record.cntfrq, "CPU0 cycle counter");
    const uint64_t hz = record.cycles * record.cntfrq / record.ticks;
    struct a733_cpu_clock_report r;
    REQUIRE(a733_cpu_clock_report(cpu_read, NULL, &r) && r.domain[A733_CPU_LITTLE].decoded, "clock report");
    const uint64_t configured = r.domain[A733_CPU_LITTLE].hz;
    struct bb_line l;
    bb_line_start(&l, "RATE");
    bb_line_dec(&l, "cpu0_hz", hz);
    bb_line_dec(&l, "configured_hz", configured);
    bb_line_dec(&l, "cycles", record.cycles);
    bb_line_dec(&l, "ticks", record.ticks);
    bb_line_end(&l);
    bb_power_print(&l);
    REQUIRE((hz > configured ? hz - configured : configured - hz) * 100u <= configured, "measured CPU-L rate");
}

/* Thermal stop: lower what this step raised, the DSU before the clusters as
 * the vendor orders it, then DCDC3, and return. */
static _Noreturn void stop(void)
{
    if ((raised & (1u << A733_CPU_DSU)) && now_mhz[A733_CPU_DSU] > 598u)
        clock_change(A733_CPU_DSU, 598, rail_mv[0]);
    if ((raised & (1u << A733_CPU_BIG)) && now_mhz[A733_CPU_BIG] > BASE_MHZ)
        clock_change(A733_CPU_BIG, BASE_MHZ, BOOT_MV);
    if ((raised & (1u << A733_CPU_LITTLE)) && now_mhz[A733_CPU_LITTLE] > BASE_MHZ)
        clock_change(A733_CPU_LITTLE, BASE_MHZ, BOOT_MV);
    if ((raised & (1u << 3)) && rail_mv[1] > BOOT_MV)
        rail_change(A733_CPU_BIG, BOOT_MV);
    controlled("STOPPED", "thermal limit");
}

static void check_temperature(void)
{
    if (sensor_set() != A733_THERMAL_NORMAL || hottest_mc >= OPP_LIMIT_MC)
        stop();
}

/* The highest voltage of a domain's column, from the driver's tables. */
static uint32_t top_mv(enum a733_cpu_domain d, unsigned bin)
{
    unsigned count;
    const struct a733_cpu_opp *t = a733_cpu_clock_opps(d, &count);
    uint32_t mv = 0;
    for (unsigned i = 0; t && i < count; ++i) {
        const uint32_t v = a733_cpu_clock_opp_mv(&t[i], bin);
        if (v > mv)
            mv = v;
    }
    return mv;
}

static void client(void *unused)
{
    (void)unused;
    platform_puts("BEGIN " BUNDLE ": ");
    platform_puts(plan.text);
    platform_puts(", cores 6 and 7 off\n");
    bb_power_wait_ready();
    uint64_t settle;
    if (!a733_deadline_after(bb_power_now(), A733_POWER_SUPPLY_SETTLE_US, &settle) || settle >= bb_power.deadline)
        bb_power_fail("settle deadline");
    while (bb_power_now() < settle)
        bb_power_pause("settle deadline");
    thermal_start();
    if (sensor_set() != A733_THERMAL_NORMAL || hottest_mc >= OPP_LIMIT_MC)
        refuse("thermal level");

    /* The driver's limits are the chip's speed bin and thermal; the plan's
     * own points are the only ones this step requests. */
    const struct a733_cpu_clock_config config = {CPU_OWNER};
    static const struct a733_cpu_clock_ops ops = {cpu_now, cpu_read, cpu_write};
    REQUIRE(a733_cpu_clock_init(&cpu, &config, &ops, NULL, &bb_power.clocks, &bb_power.rails, &bb_power.pmic,
                                &policy), "CPU clock init");
    for (unsigned d = 0; d < A733_CPU_DOMAINS; ++d)
        inspect((enum a733_cpu_domain)d, before_label[d]);
    entry = cpu.report;
    struct bb_line l;
    bb_line_start(&l, "SUPPLY");
    bb_line_dec(&l, "dcdc5_uv", cpu.rail_uv[0]);
    bb_line_dec(&l, "dcdc3_uv", cpu.rail_uv[1]);
    bb_line_hex(&l, "sid", entry.sid_word);
    bb_line_dec(&l, "bin", entry.binned ? entry.bin : 99u);
    bb_line_dec(&l, "dcxo_hz", entry.dcxo_hz);
    bb_line_end(&l);
    bb_power_print(&l);

    /* Admission: the approval record's board state. */
    if (!entry.binned || entry.bin != STEP_BIN)
        refuse("speed bin");
    if (!entry.domain[A733_CPU_BIG].decoded || entry.domain[A733_CPU_BIG].hz != BASE_MHZ * 1000000ull)
        refuse("CPU-B rate");
    for (unsigned d = 0; d < A733_CPU_DOMAINS; ++d) {
        const struct a733_cpu_clock_domain *x = &entry.domain[d];
        if (!x->decoded || x->source != 3u || x->hz % 1000000u)
            refuse("CPU rate not on its PLL");
        now_mhz[d] = (uint32_t)(x->hz / 1000000u);
        if ((cpu.words[d][0] & (3u << 29)) || (cpu.words[d][1] >> 31) || (cpu.words[d][2] >> 31))
            refuse("pattern or LFM enabled");
    }
#if OPP_BUNDLE == 31 || OPP_BUNDLE == 32 || OPP_BUNDLE == 33
    /* The boot words (bundle 14 on port 3-3): CPU-L and the DSU at 494 MHz,
     * which the ROM return restores, and CPU-B at 1014 MHz, which bundle 30
     * never changes and the workload restores before its return. */
    static const uint32_t boot_words[A733_CPU_DOMAINS][2] = {
        {0xf8802600u, 0x03010000u}, {0xf8802700u, 0x03000000u}, {0xf8802600u, 0x03010105u}};
    for (unsigned d = 0; d < A733_CPU_DOMAINS; ++d)
        if (entry.domain[d].pll != boot_words[d][0] || entry.domain[d].select != boot_words[d][1])
            refuse("boot clock words");
#endif
    /* No planned voltage may exceed the bin's top point on its rail: DCDC5
     * feeds CPU-L and the DSU, DCDC3 CPU-B (1000 and 1050 mV in vf0400). */
    uint32_t limit = top_mv(A733_CPU_LITTLE, entry.bin);
    if (top_mv(A733_CPU_DSU, entry.bin) > limit)
        limit = top_mv(A733_CPU_DSU, entry.bin);
    const uint32_t limits[2] = {limit, top_mv(A733_CPU_BIG, entry.bin)};
    for (unsigned i = 0; i < plan.count; ++i)
        if (plan.ops[i].kind != OP_RATE && plan.ops[i].mv > limits[supply((enum a733_cpu_domain)plan.ops[i].domain)])
            refuse("voltage above the bin's top point");
#ifdef ENTRY_RANGE
    /* The rail helper bounds each lowering by these same top points. */
    if (limits[0] != CPU_RAIL_TOP_DCDC5_MV || limits[1] != CPU_RAIL_TOP_DCDC3_MV)
        refuse("bin top points differ from the rail helper's");
#endif
    /* The rails last, so a clock refusal is reported first. */
    for (unsigned r = 0; r < 2; ++r) {
#ifdef ENTRY_RANGE
        /* Any decoded voltage from 800 mV to the rail's top point; the
         * selector steps are 10 mV in this range. */
        const uint32_t uv = cpu.rail_uv[r];
        if (uv < BOOT_MV * 1000u || uv > limits[r] * 1000u || uv % 10000u)
            refuse("CPU supplies");
        rail_mv[r] = uv / 1000u;
#else
        rail_mv[r] = plan.entry_mv[r] ? plan.entry_mv[r] : BOOT_MV;
        if (cpu.rail_uv[r] != rail_mv[r] * 1000u)
            refuse("CPU supplies");
#endif
    }

    for (unsigned i = 0; i < plan.count; ++i) {
        const struct op *o = &plan.ops[i];
        const unsigned before = raised;
        if (o->kind == OP_RATE) {
            rate();
            continue;
        }
        const uint32_t was = o->kind == OP_CLOCK ? now_mhz[o->domain] : rail_mv[supply((enum a733_cpu_domain)o->domain)];
        /* A rail already at its target gets no write and no VOLT line. */
        if (o->kind == OP_VOLT && o->mv == was)
            continue;
        if (o->kind == OP_CLOCK)
            clock_change((enum a733_cpu_domain)o->domain, o->mhz, o->mv);
        else
            rail_change((enum a733_cpu_domain)o->domain, o->mv);
        /* A sensor set after each raise of a rate or a voltage. */
        if ((o->kind == OP_CLOCK ? o->mhz > was : o->mv > was) || raised != before)
            check_temperature();
    }

    /* The plan's end state: every rate and both rails; a domain the plan did
     * not change keeps its words. */
    for (unsigned d = 0; d < A733_CPU_DOMAINS; ++d)
        inspect((enum a733_cpu_domain)d, after_label[d]);
    REQUIRE(cpu.rail_uv[0] == rail_mv[0] * 1000u && cpu.rail_uv[1] == rail_mv[1] * 1000u, "rails at the end");
    for (unsigned d = 0; d < A733_CPU_DOMAINS; ++d) {
        const struct a733_cpu_clock_domain *x = &cpu.report.domain[d], *y = &entry.domain[d];
        REQUIRE(x->decoded && x->hz == (uint64_t)now_mhz[d] * 1000000u, "rate at the end");
        if (now_mhz[d] * 1000000ull == y->hz)
            REQUIRE(x->pll == y->pll && x->select == y->select, "clock words of an unchanged domain");
    }
    /* The last sensor set stops the step as the earlier ones do. */
    check_temperature();
    thermal_stop();
    bb_power_park();
    platform_puts("COMPLETE " BUNDLE ": ");
    platform_puts(plan.text);
    platform_puts("\n");
    platform_exit(0);
}

void vApplicationStackOverflowHook(TaskHandle_t handle, char *name)
{
    (void)handle;
    platform_panic(name, 0);
}

void kernel_main(void)
{
    platform_init();
    if (!bb_power_snapshot_init(client, "cpu-opp-step", NULL))
        platform_panic(BUNDLE " power initialization", 0);
    vTaskStartScheduler();
    platform_panic("scheduler returned", 0);
}
