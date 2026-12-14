#ifndef SUNSTONE_A733_CPU_CLOCK_H
#define SUNSTONE_A733_CPU_CLOCK_H
#include "a733_pll_lock.h"
#include "a733_pmic.h"
#include "a733_thermal.h"

/* CPU cluster and DSU clock and voltage control with fixed operating points.
 * Sources: linux-orangepi 2ac08e8c ccu-sun60iw2-cpupll.c/ccu_nkmp.c (PLL and
 * mux fields), ccu_common.c (lock confirmation), sunxi-dsufreq.c (DSU rate
 * rule), axp2101-regulator.c (voltage settle), sun60iw2p1-cpu-vf.dtsi V0.9
 * (operating points and bin map), sun60iw2p1.dtsi sid@3006000
 * (dvfs_ori/dvfs_bak), the board DTS (DCDC5 supplies cpu0 and the DSU, DCDC3
 * supplies cpu6, ramp 250 uV/us), u-boot b791be84 pmu_axp8191.c (DCDC3/DCDC5
 * selectors) and boot0's CPU PLL routine (mux settles).
 * docs/cpu-clock.md, docs/designs/cpu-top-opp.md. */
enum a733_cpu_domain { A733_CPU_LITTLE, A733_CPU_BIG, A733_CPU_DSU, A733_CPU_DOMAINS };
#define A733_CPU_VF_BINS 9u /* Columns vf0000,0100,0200,0300,0400,0500,0600,0401,0501. */
#define A733_CPU_VF_ENVELOPE A733_CPU_VF_BINS /* Code 0: highest voltage of every column. */
struct a733_cpu_opp { uint32_t mhz; uint16_t mv[A733_CPU_VF_BINS]; };
/* The 26 MHz-reference rows (opp-microvolt-26m-vf*) of one domain's table,
 * ascending. A zero voltage marks a point the bin does not support. */
const struct a733_cpu_opp *a733_cpu_clock_opps(enum a733_cpu_domain,unsigned *count);
/* Voltage of one row for a bin column or the envelope; 0 if unsupported. */
uint32_t a733_cpu_clock_opp_mv(const struct a733_cpu_opp *,unsigned bin);
/* The top operating point of a domain for a bin column or the envelope: the highest row of its table that has a
 * voltage there, which is the vendor's maximum for chips of that bin. 0 when the bin supports no row. */
uint32_t a733_cpu_clock_top(enum a733_cpu_domain,unsigned bin);
/* The vendor dsufreq rule's DSU point for the bin with the clusters at these
 * rates (CPU-L at a row of its table): the fastest supported DSU row whose
 * voltage does not exceed CPU-L's and whose rate is at most three quarters of
 * the faster cluster, rounded down to 26 MHz. 0 when none qualifies. */
uint32_t a733_cpu_clock_dsu_top(unsigned bin,uint32_t little_mhz,uint32_t big_mhz);
/* SID word 0x0300624c: code = bits23:16 (dvfs_bak) if nonzero, else bits15:8
 * (dvfs_ori), mapped through vf_mapping_table. Code 0 selects the envelope
 * because an unprogrammed fuse also reads 0. Codes without a column in the
 * tables (0x11 -> vf0101, 0x12 -> vf0201) and unlisted codes return 0. */
int a733_cpu_clock_bin(uint32_t sid_word,unsigned *bin);

/* Read-only decode of one PLL and its cluster mux/P word. Source 0-2 is the
 * DCXO; source 3 is the domain PLL, rate DCXO*N/2^P with N=bits15:8 and
 * P=select bits17:16, when PLL bits31:27 (enable, LDO, lock enable, lock,
 * output) are set. Sources 4 and 5 (PERI0 2X, PLL_CPU_BACK) stay undecoded.
 * A decoded rate is configured, not measured. */
struct a733_cpu_clock_domain { uint32_t pll, select, n, p, source; uint64_t hz; unsigned decoded; };
struct a733_cpu_clock_report {
    uint32_t oscillator, dcxo_hz, sid_word;
    unsigned bin, binned;
    struct a733_cpu_clock_domain domain[A733_CPU_DOMAINS];
};
void a733_cpu_clock_decode(uint32_t dcxo_hz,uint32_t pll,uint32_t select,struct a733_cpu_clock_domain *);
/* Eight word reads: oscillator, SID word, then each PLL and mux/P word. Any
 * caller with read access may use it, for example to name the clock in a
 * timing record. Returns 1 when every read succeeded. */
int a733_cpu_clock_report(int (*read)(void *,uintptr_t,uint32_t *),void *,struct a733_cpu_clock_report *);
/* Native access policy: those eight reads, reads of the CPU-L, CPU-B and DSU
 * pattern (PLL+0x4, +0x8) and LFM (PLL+0x18) words, and writes only to the
 * CPU-L, CPU-B and DSU PLL and mux/P words. PLL_CPU_BACK is never
 * written. */
int a733_cpu_clock_address(uintptr_t,int write);
/* The same, for a write of this value: a PLL word whose N field exceeds what the top row of its domain needs is refused.
 * The last check before the register in apps/os/cpu.c, independent of any grant. */
int a733_cpu_clock_write_allowed(uintptr_t,uint32_t value);

/* What the owner lets the driver change: the clusters and the highest operating point of each. The OS image names both
 * clusters with the speed bin's top points (apps/os/cpu.c). Within it a change costs a PLL relock and the rail ramp. */
struct a733_cpu_clock_grant {
    uint64_t session;            /* Zero refuses every transition. */
    uint32_t clusters;           /* Bit per admitted enum a733_cpu_domain (LITTLE, BIG);
                                  * LITTLE also admits the DSU, which shares DCDC5. */
    uint32_t max_mhz[2];         /* Highest admitted operating point per cluster. */
    uint32_t perf;               /* The performance-mode service: 0 none, 1 high boot mode, 2 low (needs both clusters). */
};
struct a733_cpu_clock_config { uint64_t owner; struct a733_cpu_clock_grant grant; };

/* Little-endian grant record that a sealed OS session carries. A record that
 * grants nothing has zero epoch, generation, clusters, maxima and perf. A grant
 * names the carrying board session's epoch and generation (a zero epoch is the
 * unassigned form of a grant written to a card, which the OS binds to the
 * board's epoch), admitted clusters, a table point as each admitted cluster's
 * maximum (zero for the others), and the performance service (0 none, 1 or 2
 * its boot mode, which needs both clusters). The 28 bytes after perf are zero.
 * The word before perf was a change count, an approval budget from before the
 * operating points were reviewed; it is ignored, so the recorded templates and
 * cards that still carry a count load unchanged. The user's approval of the operating points is not in the record:
 * the runner records it in its evidence when it admits the session. */
#define A733_CPU_CLOCK_GRANT_MAGIC UINT64_C(0x4153373343505531)
#define A733_CPU_CLOCK_GRANT_VERSION 1u
struct a733_cpu_clock_grant_record {
    uint64_t magic,version,bytes;      /* Magic, version 1, 96. */
    uint64_t owner;                    /* Clock and rail lease owner; nonzero. */
    uint64_t epoch,generation;         /* The carrying board session. */
    uint32_t clusters,max_mhz[2];
    uint32_t unused;                   /* Formerly the change count; ignored. */
    uint32_t perf;
    uint8_t reserved[28];              /* Zero. */
};
_Static_assert(sizeof(struct a733_cpu_clock_grant_record)==96,"CPU clock grant record geometry");
/* Pure check of a record against the carrying session's nonzero epoch and
 * generation. Returns 1 and fills the configuration, with the epoch as the
 * grant session, or 0 without changing it. */
int a733_cpu_clock_grant_load(const struct a733_cpu_clock_grant_record *,uint64_t epoch,
    uint64_t generation,struct a733_cpu_clock_config *);

struct a733_cpu_clock_ops {
    int (*now)(void *,uint64_t *); /* Monotonic microseconds shared with the leases. */
    int (*read)(void *,uintptr_t,uint32_t *);
    int (*write)(void *,uintptr_t,uint32_t); /* 1 only after the device write completes. */
};
enum a733_cpu_clock_status {
    A733_CPU_CLOCK_READY, A733_CPU_CLOCK_PENDING, A733_CPU_CLOCK_COMPLETE, A733_CPU_CLOCK_BUSY,
    A733_CPU_CLOCK_REFUSED, A733_CPU_CLOCK_INVALID, A733_CPU_CLOCK_EXPIRED, A733_CPU_CLOCK_RETAINED
};
#define A733_CPU_CLOCK_THROTTLE_MHZ 1014u /* Cluster ceiling under THROTTLE; 800 mV in every bin. */
#define A733_CPU_CLOCK_DSU_THROTTLE_MHZ 780u /* DSU ceiling under THROTTLE; 800 mV in every bin. */
struct a733_cpu_clock {
    struct a733_cpu_clock *self;
    struct a733_cpu_clock_config config;
    struct a733_cpu_clock_ops ops;
    void *cookie;
    struct a733_clock_leases *clocks;
    struct a733_rail_leases *rails;
    struct a733_pmic *pmic;
    const struct a733_thermal_policy *policy;
    struct a733_clock_token clock;
    struct a733_rail_token rail;
    struct a733_pmic_request request;
    struct a733_pmic_snapshot snapshot;
    struct a733_cpu_clock_report report;
    uint64_t last_now, deadline, timer;
    uint32_t applied_mhz[A733_CPU_DOMAINS], restore_mhz[A733_CPU_DOMAINS], target_mhz, from_uv, to_uv, select;
    unsigned state, after, cluster, n, p, selector, raise, thermal, failed, result, retained, critical;
    struct a733_pll_lock lock; /* The transition's lock reads (a733_pll_lock.h). */
    unsigned throttled;       /* Cluster bits lowered by THROTTLE, to restore at NORMAL. */
    unsigned throttle_failed; /* Cluster bits whose throttle lowering did not complete. */
    unsigned cooling_work;   /* A completed step needs another owner pass before sleeping. */
    unsigned restore_failed; /* A refused or expired restore waits for a new cooling episode. */
    unsigned coupled_step;   /* This transition was planned from an admitted bin-4 tuple. */
    unsigned settle_needed;  /* A completed rail raise whose clock raise did not start. */
    unsigned heat_cancelled; /* A new thermal trip refused this restore before parking. */
    unsigned closing;        /* Set by a733_cpu_clock_close: no request, no automatic work, no raise. */
    unsigned inherited;       /* Inspected cluster bits; thermal changes keep voltage and require grants. */
    unsigned inspect_only;    /* The active transition only reads (a733_cpu_clock_inspect). */
    unsigned settling;        /* The active transition is a733_cpu_clock_settle: voltage only. */
    uint32_t rail_uv[2];      /* Last read or confirmed voltage of DCDC5 and DCDC3; 0 unread. */
    uint32_t words[A733_CPU_DOMAINS][3]; /* Last pattern 0, pattern 1 and LFM words read per domain. */
    uint64_t park_at, parked_max_us; /* Park write time; longest park write to select readback, us. */
};
/* Optional first-fault observer. The default weak definition does nothing.
 * Called once before failed is set and before either manager is retained.
 * line/here identify the driver's fault statement; status is the failed
 * provider result, or UINT32_MAX for a local check. Breadcrumb emission is
 * permitted; clock, rail and provider operations or driver mutation are not. */
/* Optional raw PLL mismatch observer, with the same restrictions. */
void a733_cpu_clock_pll_mismatch_note(const struct a733_cpu_clock *,unsigned line,
    const void *here,uint32_t pll);
void a733_cpu_clock_retained_note(const struct a733_cpu_clock *,unsigned line,
    const void *here,uint32_t status);
/* Zeroed private storage once. Managers, the PMIC provider and the thermal
 * policy have platform lifetime; the policy must already be initialized. The
 * grant is copied. No hardware access. */
int a733_cpu_clock_init(struct a733_cpu_clock *,const struct a733_cpu_clock_config *,
    const struct a733_cpu_clock_ops *,void *,struct a733_clock_leases *,
    struct a733_rail_leases *,struct a733_pmic *,const struct a733_thermal_policy *);
/* Owner task. Admits one transition of LITTLE, BIG or the DSU to an exact
 * operating point when the grant covers it, the thermal policy permits it and
 * no transition is active. The policy permits a point once the domain's
 * sensor (CPUL for LITTLE and the DSU, CPUB for BIG) has had a valid reading:
 * any granted point at NORMAL, none above the ceiling at THROTTLE and none at
 * CRITICAL, which this driver keeps once seen. A DSU point also needs a CPU-L
 * grant, at most three quarters of the faster cluster's rate rounded down to
 * 26 MHz, a voltage no higher than that of CPU-L's granted maximum, and a
 * DCDC5 voltage that already covers it: the DSU writes no voltage. Refused
 * once closing. PENDING starts it; poll completes it. No access. */
enum a733_cpu_clock_status a733_cpu_clock_request(struct a733_cpu_clock *,
    enum a733_cpu_domain,uint32_t mhz,uint64_t deadline);
/* Owner task, at a stop. Sets closing, which refuses every later request, ends
 * automatic thermal work and lets a transition in flight lower but not raise.
 * Once idle, each call reads the live rates and starts one step back to
 * boot0's state for what the session raised above it: CPU-B and CPU-L to
 * 1014 MHz and, with a CPU-L grant, a DSU above boot0's 780 MHz to
 * a733_cpu_clock_dsu_top(bin, 1014, 1014), 598 MHz in bin 4, which the
 * cluster lowerings need under the cap; all are 800 mV points. It only
 * lowers; a domain at or below its point, and a DSU at or below 780 MHz, are
 * left as they are, so a session that raised nothing gets no clock step. While
 * the DSU is raised the order keeps it within the vendor dsufreq rule at every
 * step: CPU-B first when the DSU fits the cap that CPU-B's boot point leaves,
 * otherwise the DSU first (not below 910 MHz while CPU-B is at 1488 MHz or
 * more, with CPU-B then stepping to 1404 MHz), CPU-L last. A lowering writes
 * its rail after the clock. Then each granted supply whose last confirmed
 * voltage is not the one its cluster's rate needs is settled as
 * a733_cpu_clock_settle does. Every step is permitted at every thermal level,
 * including CRITICAL. PENDING: a step
 * started, poll completes it. READY: every granted domain is at or below its
 * point and every granted supply is confirmed at its rate's voltage. BUSY: a
 * transition is still in flight. REFUSED: a domain's rate does not decode, or
 * no step can be planned (an unbinned chip with a CPU-L grant). */
enum a733_cpu_clock_status a733_cpu_clock_close(struct a733_cpu_clock *,uint64_t deadline);
/* Owner task, one bounded step per call, no waits longer than 20 us.
 * Exclusive domain clock lease (LITTLE also holds the DSU rate shared, the
 * DSU both cluster rates) and exclusive rail lease, then inspection and a
 * PMIC snapshot. Inspection refuses a PLL with its pattern or LFM enables
 * set. A raise writes voltage, waits |dV| / 250 uV/us rounded up to whole
 * milliseconds as the vendor regulator driver does, then changes frequency;
 * a lowering changes frequency, then voltage. Frequency changes park the mux
 * on the DCXO and wait 20 us, write N with the update bit, wait for update
 * (10 ms) and for three lock reads at least 3 us apart (70 ms), wait 20 us,
 * set P, select the PLL again and wait 20 us.
 * The PLL is touched only when the remaining deadline covers both waits plus
 * a 10 ms margin. COMPLETE, REFUSED or EXPIRED end a transition and release
 * both leases. REFUSED occurs before any write, including for a disabled or
 * undecodable rail snapshot; EXPIRED before the PLL is touched, leaving at
 * most a confirmed voltage that covers the present rate. A fault, including
 * a failed register read or PMIC provider fault before any write, or expiry
 * once the PLL is touched, returns RETAINED: the leases, the PMIC request and
 * the hardware state are kept and every later call returns RETAINED.
 * While idle the thermal level selects operating points. Under THROTTLE, a
 * cluster this driver raised above the ceiling is lowered to it without
 * lowering its voltage. An inspected inherited point needs a grant covering
 * the ceiling. Its
 * source point, bin and voltage are rechecked; thermal transitions of inherited
 * points never write voltage. A lowering that is refused or expires is not
 * retried in the same THROTTLE episode. At NORMAL,
 * a cluster that THROTTLE lowered returns to its earlier point once, which
 * needs the grant to cover that point; otherwise it
 * stays at the ceiling. Idle with
 * nothing to do: READY. */
enum a733_cpu_clock_status a733_cpu_clock_poll(struct a733_cpu_clock *);
/* Owner task. A read-only pass over one domain that needs no grant: the
 * leases, the inspection reads and one PMIC snapshot, whose voltage it keeps
 * in rail_uv. A supported source point
 * with adequate CPU/DSU voltage becomes eligible for granted thermal lowering;
 * other inherited rates remain reportable without becoming eligible. It writes no clock or
 * PMIC register. PENDING starts it; poll completes it
 * with COMPLETE, or REFUSED for a disabled or undecodable rail. */
enum a733_cpu_clock_status a733_cpu_clock_inspect(struct a733_cpu_clock *,enum a733_cpu_domain,uint64_t deadline);
/* Owner task. Lowers the rail of LITTLE or BIG to the voltage its present
 * rate needs: that of the lowest operating point at or above it (for LITTLE
 * also the DSU's share). It writes no clock register. A raise that expired
 * after its voltage write leaves the rail above the rate it kept; thermal
 * cooling settles it, and a733_cpu_clock_close settles each granted cluster
 * the same way, so that no rail stays raised for a clock that did not change. Needs the cluster in the session grant and
 * is permitted at every thermal level, because it only lowers a voltage at
 * an unchanged rate. Some operating point must cover the present rate, and
 * the rail must already be at or above its voltage. PENDING starts it; poll completes it with
 * COMPLETE (no write when the rail already matches), REFUSED before any
 * write, or EXPIRED. */
enum a733_cpu_clock_status a733_cpu_clock_settle(struct a733_cpu_clock *,enum a733_cpu_domain,uint64_t deadline);
/* 1 while a frequency change holds the cluster on the oscillator: from the
 * park write to the select readback. Each mux write is followed by a 20 us
 * settle spin on the time source before the next register write. */
int a733_cpu_clock_parked(const struct a733_cpu_clock *);
/* Owner task: one poll, then further polls while the cluster stays parked
 * and the driver's time has advanced less than budget_us since the first.
 * A time source that stops advancing ends in RETAINED after a bounded number
 * of polls. */
enum a733_cpu_clock_status a733_cpu_clock_burst(struct a733_cpu_clock *,uint64_t budget_us);

/* Cycle timing on one core. A sample holds MIDR_EL1, MPIDR_EL1, PMCCNTR_EL0
 * and CNTPCT_EL0 read together. Both samples must name the same A733 core:
 * MPIDR Aff1 is the core, cores 0-5 are Cortex-A55 (LITTLE) and 6-7 are
 * Cortex-A76 (BIG). The cycle counter stops while the core waits for an
 * interrupt, so the measured rate is a lower bound that equals the clock only
 * while the core stayed busy. The configured rate is the report's decoded
 * rate for that cluster, zero without a report or decode. */
struct a733_cpu_cycle_sample { uint64_t midr, mpidr, cycles, ticks; };
struct a733_cpu_timing {
    unsigned core, cluster;
    uint64_t cycles, ticks, measured_hz, configured_hz;
};
/* Pure. Needs counter ticks that advance, at most UINT64_MAX/counter_hz of
 * them, and cycles that do not go back. Returns 1 when filled. */
int a733_cpu_clock_timing(const struct a733_cpu_cycle_sample *begin,const struct a733_cpu_cycle_sample *end,
    uint32_t counter_hz,const struct a733_cpu_clock_report *,struct a733_cpu_timing *);
/* Native, EL1 on the core to be timed (a733_cpu_cycles_native.c). Enable sets
 * PMCR_EL0.E and LC, clears D, writes PMCCFILTR_EL0 zero (count at EL0, EL1
 * and EL3, not EL2) and enables the cycle counter; it never resets a
 * counter. Sample masks IRQs for its reads and refuses a cycle counter that
 * is not configured that way. Both return 1 on success. */
int a733_cpu_cycles_enable(void);
int a733_cpu_cycles_sample(struct a733_cpu_cycle_sample *);
#endif
