/* Continuous thermal service for the integrated OS image: one straight-line device owner over the five A733 THS
 * channels. It reads the sensors on a 25 ms phase (or on an alarm/critical THS interrupt) for as long as the OS runs
 * and feeds each sample to the fixed board policy (drivers/thermal/a733_thermal.c). A CRITICAL level stops the OS
 * (apps/os/cpu-return.c). A hardware fault or lost owner is this device's fault: the record is kept, the service
 * reports unavailable, the supervisor stops watching it, and the OS runs on while load_state stays CRITICAL and the
 * clock registry refuses every clock rise (a733_clock_rise).
 *
 * Shared CCU writes (GPADC0_24M at CCU+0xfc0 and THS BGR at CCU+0xfe4) go through os_owner_update under the common
 * register lock. Private THS registers (0x02522000) need no global lock. When boot leaves GPADC0_24M off, startup
 * configures it under an exclusive lease and publishes it shared (a733_clock_publish_stable) so GPADC0 can share it;
 * subsequent faults leave GPADC0_24M untouched. */
#ifdef SUNSTONE_SYSINFO
#include "os_obs_devices.h"
#endif
#include "os.h"
#include "device-owner.h"
#include "os-task.h"
#include "sunstone_task_capacity.h"
#include "application.h"
#include "cpu-return.h"
#include "quiesce.h"
#include "owner-memory.h"
#include "platform.h"
#include "board.h"
#include "a733_thermal.h"
#include "a733_clock_reference.h"
#include "a733_fault_order.h"
#include "gicv3_spi.h"
#include "a733_mapping_check.h"
#include "sunstone_crumb.h"
#include "sunstone_deadline.h"
#include "boot.h"
#include <string.h>
#include "thermal-report.h"

#define THS_BIT(n) (UINT32_C(1)<<(n))
#define THS_CCU    UINT32_C(0x02002000)
#define THS_BASE   UINT32_C(0x02522000)
#define THS_SID    UINT32_C(0x03006244)
#define THS_XO     UINT32_C(0x07090160)
#define THS_MASK   UINT32_C(31)

enum { THS_STAGE_ADMIT, THS_STAGE_START, THS_STAGE_ACTIVE, THS_STAGE_FAILED, THS_STAGE_STOPPED };

static struct os_thermal_service {
    struct a733_clock_token token;
    struct gicv3_spi irq;
    struct a733_thermal_policy policy;
    StaticTask_t task;
    TaskHandle_t handle;
    atomic_uint failed, pending;
    uint32_t apb1, sequence, fault_site, fault_order;
    unsigned active, retaining, masked, hw_fault, contained, configure_adc_clock;
    uint64_t next_read, rearm_deadline;
    uint32_t cpu_critical_millicelsius;
    uint32_t critical_word;               /* reading behind a CRITICAL stop, for the failure record (critical_reading) */
    unsigned critical_close;              /* CRITICAL began a stop; keep servicing the CPU close */
} thermal;
SS_LINKED_TASKS(thermal, thermal.task);

/* The host copies this optional telemetry after the owner has stopped. All
 * fields have one writer, the thermal task; live readers need its deadline
 * certificate rather than an unsynchronized snapshot of these counters. */
struct os_thermal_wake_record {
    uint64_t begin_us, last_us, waits, notifications, deadlines, errors;
} os_thermal_wake_record;

static atomic_uint thermal_stop_authorized;
static enum os_quiesce_result thermal_quiesce_step(struct os_quiesce *q)
{
    if (os_quiesce_result(q) == OS_QUIESCE_DONE) return OS_QUIESCE_DONE;
    /* After a fault the owner has left the THS in reset (ths_contain) and the task has ended. */
    if (os_quiesce_recorded(q)) return OS_QUIESCE_FAULT;
    if (!os_quiesce_drained_before(OS_QUIESCE_THERMAL)) {
        (void)os_quiesce_fault(q, SUNSTONE_CRUMB_FAIL_SITE(THERMAL), 0x701, SUNSTONE_CRUMB_HERE());
        return OS_QUIESCE_FAULT;
    }
    atomic_store_explicit(&thermal_stop_authorized, 1, memory_order_release);
    if (thermal.handle) xTaskNotifyGive(thermal.handle);
    return os_quiesce_result(q);
}
static struct os_quiesce thermal_quiesce = {.owner = OS_QUIESCE_THERMAL_OWNER,
    .order = OS_QUIESCE_THERMAL, .step = thermal_quiesce_step, .device = OS_QUIESCE_DEVICE(OS_SERVICE_THERMAL)};

/* Work may run before the thermal task or the first complete sensor set.
 * Keep load reduced until all channels have valid, nonstale readings.
 * One publication binds level to the inclusive freshness deadline; the
 * architectural counter divided by 24 fits in the remaining 62 bits. */
static _Atomic uint64_t load_state = A733_THERMAL_THROTTLE;
int os_thermal_throttled(void)
{
    uint64_t state = atomic_load_explicit(&load_state, memory_order_acquire);
    uint64_t now = a733_smp_counter() / 24;
    /* A refresh can race the counter read. A reader that would report stale
     * rechecks the publication once before deciding to sleep for recovery. */
    if ((state & 3) == A733_THERMAL_NORMAL && now > (state >> 2))
        state = atomic_load_explicit(&load_state, memory_order_acquire);
    return (state & 3) != A733_THERMAL_NORMAL || now > (state >> 2);
}

/* Two slots let a higher-priority reader finish even if it preempts the owner
 * mid-publication. The owner overwrites only the older slot. The generation
 * check detects a reader that overlaps two publications. */
_Static_assert(sizeof(struct ss_thermal_status) % sizeof(uint64_t) == 0, "status word layout");
static _Atomic uint64_t status_words[2][sizeof(struct ss_thermal_status) / sizeof(uint64_t)];
static _Atomic uint64_t status_generation;

static void publish_status(uint64_t load)
{
    const struct a733_thermal_policy *p = &thermal.policy;
    struct ss_thermal_status sample = {.level = load & 3, .deadline_us = load >> 2, .start_us = p->start_us,
        .sequence = p->sequence, .seen = p->seen, .passive = p->passive, .stale = p->stale};
    memcpy(sample.millicelsius, p->millicelsius, sizeof(sample.millicelsius));
    uint64_t words[sizeof(sample) / sizeof(uint64_t)];
    memcpy(words, &sample, sizeof(words));
    uint64_t generation = atomic_load_explicit(&status_generation, memory_order_relaxed) + 1;
    atomic_thread_fence(memory_order_release);
    for (unsigned i = 0; i < sizeof(words) / sizeof(words[0]); ++i)
        atomic_store_explicit(&status_words[generation & 1][i], words[i], memory_order_relaxed);
    atomic_store_explicit(&status_generation, generation, memory_order_release);
#ifdef SUNSTONE_SYSINFO
    os_obs_thermal(p, (load & 3) == A733_THERMAL_CRITICAL ? A733_THERMAL_CRITICAL : a733_thermal_policy_level(p));
#endif
}

void ss_thermal_status(struct ss_thermal_status *out)
{
    for (;;) {
        uint64_t generation = atomic_load_explicit(&status_generation, memory_order_acquire);
        if (!generation) { *out = (struct ss_thermal_status){.level = A733_THERMAL_THROTTLE}; break; }
        uint64_t words[sizeof(*out) / sizeof(uint64_t)];
        for (unsigned i = 0; i < sizeof(words) / sizeof(words[0]); ++i)
            words[i] = atomic_load_explicit(&status_words[generation & 1][i], memory_order_relaxed);
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&status_generation, memory_order_relaxed) == generation) {
            memcpy(out, words, sizeof(*out));
            break;
        }
    }
    out->now_us = a733_smp_counter() / 24;
    out->cause = (out->level != A733_THERMAL_NORMAL ? 1u : 0) | (out->now_us > out->deadline_us ? 2u : 0) | (out->seen != 31 ? 4u : 0);
}

static uint64_t fresh_until(void)
{
    uint64_t until = thermal.policy.start_us;
    if (a733_thermal_policy_seen(&thermal.policy) == 31) {
        until = UINT64_MAX;
        for (unsigned i = 0; i < 5; ++i)
            if (thermal.policy.seen_us[i] < until) until = thermal.policy.seen_us[i];
    }
    return until + A733_THERMAL_STALE_US;
}

/* The reading table is a ring of OS_THERMAL_ROWS rows filled at 8 rows a second, overwriting the oldest: count is the
 * number of rows written since boot and row n lives at n % capacity. The one reader is the report of the first activity
 * window (os_thermal_record_begin to os_thermal_record_end): from its begin the rows of the window are kept, and once
 * published the table is frozen so the report stays readable unchanged. */
static uint64_t thermal_record_origin_us;
/* One object at one address, which the runner reads after the return: "used" keeps the compiler from splitting it. */
static __attribute__((used)) struct os_thermal_readings {
    struct os_thermal_reading *rows;
    unsigned capacity;
    atomic_uint count, overflow;
    uint64_t next;
} readings;
static struct os_thermal_window {
    struct os_thermal_report header;
    unsigned first;
    atomic_uint collecting, ready;
} window;

static void record_reading(uint64_t now, enum a733_thermal_level level)
{
    if (now < readings.next && level != A733_THERMAL_CRITICAL) return;
    unsigned n = atomic_load_explicit(&readings.count, memory_order_relaxed);
    /* Startup throttling precedes complete sensor coverage. Its first usable
     * sample must be recorded before publish_load releases that throttling. */
    if (!n && level != A733_THERMAL_CRITICAL && (thermal.policy.seen != 31 || thermal.policy.stale)) return;
    /* The first usable row starts the immutable record phase. */
    if (!readings.next) { thermal_record_origin_us = now; readings.next = now; }
    /* Once the first window is published or full, no slot follows: a slot left in the past would end every wait. */
    if (atomic_load_explicit(&window.ready, memory_order_acquire)) { readings.next = UINT64_MAX; return; }
    if (atomic_load_explicit(&window.collecting, memory_order_acquire) && n - window.first == readings.capacity) {
        atomic_store_explicit(&readings.overflow, 1, memory_order_release);
        readings.next = UINT64_MAX;
        return;
    }
    struct os_thermal_reading *r = &readings.rows[n % readings.capacity];
    r->time_us = now; r->sequence = thermal.policy.sequence; r->seen = thermal.policy.seen;
    r->stale = thermal.policy.stale; r->level = (uint8_t)level; r->sensor = thermal.policy.sensor;
    for (unsigned i = 0; i < 5; ++i) {
        r->millicelsius[i] = thermal.policy.millicelsius[i];
        uint64_t age = now - ((r->seen & (1u << i)) ? thermal.policy.seen_us[i] : thermal.policy.start_us);
        r->age_us[i] = age > UINT32_MAX ? UINT32_MAX : (uint32_t)age;
    }
    /* Advance the absolute 125 ms phase, skipping missed slots. */
    if (now >= readings.next)
        readings.next += (1 + (now - readings.next) / 125000) * 125000;
    atomic_store_explicit(&readings.count, n + 1, memory_order_release);
}

void os_thermal_record_begin(void)
{
    if (atomic_load_explicit(&window.ready, memory_order_relaxed) ||
        atomic_load_explicit(&window.collecting, memory_order_relaxed)) return;
    unsigned n = atomic_load_explicit(&readings.count, memory_order_acquire);
    window.first = n ? n - 1 : 0;
    atomic_store_explicit(&window.collecting, 1, memory_order_release);
    window.header.begin_us = a733_smp_counter() / 24;
    window.header.recognition_generation = os_application_activity_generation();
}

void os_thermal_record_end(int success)
{
    if (!atomic_load_explicit(&window.collecting, memory_order_relaxed) ||
        atomic_load_explicit(&window.ready, memory_order_relaxed)) return;
    unsigned n = atomic_load_explicit(&readings.count, memory_order_acquire);
    struct os_thermal_report *h = &window.header;
    h->end_us = a733_smp_counter() / 24; h->magic = OS_THERMAL_REPORT_MAGIC; h->version = 2;
    h->rows = n - window.first; h->row_bytes = sizeof(struct os_thermal_reading);
    h->scheduled_first_us = 0;
    if (h->rows) {
        h->scheduled_first_us = thermal_record_origin_us;
        uint64_t first = readings.rows[window.first % readings.capacity].time_us;
        h->scheduled_first_us += (first - thermal_record_origin_us) / 125000 * 125000;
    }
    h->bytes = sizeof(*h) + h->rows * h->row_bytes;
    h->epoch = os_boot()->epoch; h->generation = os_boot()->generation;
    h->overflow = atomic_load_explicit(&readings.overflow, memory_order_acquire);
    h->cpu_critical_millicelsius = thermal.policy.cpu_critical_millicelsius;
    h->recognition_ok = success != 0;
    atomic_store_explicit(&window.ready, 1, memory_order_release);
}

size_t os_thermal_report_capacity(void)
{ return sizeof(struct os_thermal_report) + (size_t)readings.capacity * sizeof(*readings.rows); }

int os_thermal_report_copy(uint64_t expected, uint32_t offset, size_t bytes,
    uint8_t *out, size_t *copied, uint32_t *total)
{
    if (!out || !copied || !total) return -1;
    *copied = 0; *total = 0;
    if (!bytes) return -1;
    if (!atomic_load_explicit(&window.ready, memory_order_acquire)) return 0;
    const struct os_thermal_report *h = &window.header; *total = h->bytes;
    if ((expected && expected != h->recognition_generation) || offset > *total || bytes > *total - offset) return -1;
    size_t head = offset < sizeof(*h) ? sizeof(*h) - offset : 0;
    if (head > bytes) head = bytes;
    if (head) memcpy(out, (const uint8_t *)h + offset, head);
    const size_t ring = (size_t)readings.capacity * sizeof(*readings.rows);
    size_t at = ((size_t)(window.first % readings.capacity) * sizeof(*readings.rows) + (offset + head - sizeof(*h))) % ring;
    for (size_t done = head; done < bytes;) {
        size_t run = bytes - done < ring - at ? bytes - done : ring - at;
        memcpy(out + done, (const uint8_t *)readings.rows + at, run);
        done += run; at = 0;
    }
    *copied = bytes;
    return 1;
}

static uint64_t deadline(void) { return a733_smp_counter() / 24 + A733_THERMAL_STALE_US; }

static int live(void)
{
    return board_live(NULL) && !atomic_load_explicit(&providers.shared.clocks.failed, memory_order_acquire) &&
        !atomic_load_explicit(&thermal.failed, memory_order_acquire);
}

static int owner(void)
{ return thermal.handle && xTaskGetCurrentTaskHandle() == thermal.handle && live(); }

static const struct a733_mapping_rule device_rule = {A733_MAPPING_WRITE, 1, {{A733_MAIR_DEVICE_NGNRNE, A733_SH_OUTER}}, 0, 1};
static int device(uintptr_t a) { return a733_mapping_check(aarch64_device_translate, a, a, &device_rule); }
static int mappings(void)
{
    static const uintptr_t a[] = {0x02002000, 0x02002518, 0x02002fc0, 0x02002fe4, 0x02522000, 0x03006244, 0x03006248,
        0x0300624c, 0x07090160, 0x03400000, 0x03400108};
    for (unsigned i = 0; i < sizeof(a) / sizeof(*a); ++i) if (!device(a[i])) return 0;
    /* The CPU-L, CPU-B and DSU PLL pages that os_cpu_admit reads. */
    static const uintptr_t cpu[] = {0x08871000, 0x08872000, 0x08873000};
    for (unsigned i = 0; i < 3; ++i) if (!device(cpu[i])) return 0;
    return 1;
}

/* Private THS register RMW with exact readback; no global lock. */
static int ths_update(unsigned offset, uint32_t mask, uint32_t value)
{
    const uintptr_t a = THS_BASE + offset;
    const uint32_t old = os_owner_rd(a);
    const uint32_t next = (old & ~mask) | (value & mask);
    if (old == next) return 1;
    os_owner_wr(a, next);
    return os_owner_rd(a) == next;
}

/* Gate THS and assert its reset (reverse of startup). Close GPADC0_24M only while this owner
 * still holds it exclusively (before a733_clock_publish_stable); once shared, GPADC0 may use it. */
static void ths_contain(void)
{
    if (!os_owner_update(THS_CCU + 0xfe4, 1u, 0) ||
        !os_owner_update(THS_CCU + 0xfe4, THS_BIT(16), 0))
        return;
    if ((thermal.token.exclusive & A733_CLOCK_GPADC24M) &&
        !os_owner_update(THS_CCU + 0xfc0, THS_BIT(31), 0))
        return;
    thermal.contained = 1;
}

static int ths_fail(unsigned stage, unsigned line)
{
    if (!thermal.hw_fault) {
        thermal.fault_site = (stage << 16) | (line & 0xffffu);
        (void)a733_fault_order_take(&thermal.fault_order);
        if (stage >= THS_STAGE_START) ths_contain();
        else thermal.contained = 1;
        thermal.hw_fault = 1;
    }
    if (thermal.token.id &&
        a733_clock_retain(&providers.shared.clocks, &thermal.token) != A733_CLOCK_BUSY)
        thermal.token = (struct a733_clock_token){0};
    return 0;
}
#define THS_CHECK(stage, expr) ((expr) || ths_fail((stage), __LINE__))

/* Bring up the five THS sensors once on the owner task. Shared CCU writes go through os_owner_update;
 * once GPADC0_24M is enabled (if boot left it off), publish it shared so GPADC0 can open. */
static int ths_start(void)
{
    if (!THS_CHECK(THS_STAGE_ADMIT, a733_clock_token_status(&providers.shared.clocks, &thermal.token) == A733_CLOCK_OK))
        return 0;
    const uint32_t osc = os_owner_rd(THS_XO);
    const uint32_t ref = os_owner_rd(THS_CCU);
    if (!THS_CHECK(THS_STAGE_ADMIT, a733_clock_ref24_valid(osc, ref)) ||
        !THS_CHECK(THS_STAGE_ADMIT, (os_owner_rd(THS_CCU + 0x518) & UINT32_C(0x0300001f)) == thermal.apb1))
        return 0;
    if (thermal.apb1 >> 24 == 3) {
        if (!THS_CHECK(THS_STAGE_ADMIT, a733_clock_peri0_valid(os_owner_rd(THS_CCU + 0xa0))) ||
            !THS_CHECK(THS_STAGE_ADMIT, (os_owner_rd(THS_CCU + 0xa8) & THS_BIT(31)) == 0) ||
            !THS_CHECK(THS_STAGE_ADMIT, (os_owner_rd(THS_CCU + 0xac) & UINT32_C(0x8e000000)) == 0) ||
            !THS_CHECK(THS_STAGE_ADMIT, (os_owner_rd(THS_CCU + 0x1908) & UINT32_C(0x0a000a00)) == UINT32_C(0x0a000a00)) ||
            !THS_CHECK(THS_STAGE_ADMIT, (os_owner_rd(THS_CCU + 0x1988) & UINT32_C(0x0a000000)) == UINT32_C(0x0a000000)))
            return 0;
    }
    const uint32_t gpadc = os_owner_rd(THS_CCU + 0xfc0);
    if (thermal.configure_adc_clock) {
        if (!THS_CHECK(THS_STAGE_ADMIT, !(gpadc & THS_BIT(31)))) return 0;
    } else {
        if (!THS_CHECK(THS_STAGE_ADMIT, a733_clock_gpadc24m_valid(gpadc, osc))) return 0;
    }
    uint32_t words[3];
    for (unsigned i = 0; i < 3; ++i) words[i] = os_owner_rd(THS_SID + 4 * i);
    struct a733_thermal_calibration cal;
    if (!THS_CHECK(THS_STAGE_ADMIT, a733_thermal_calibrate(words, &cal))) return 0;

    if (thermal.configure_adc_clock) {
        /* SYS_CLK24M (mux 0) is normalized through PLL_REF; direct DCXO (mux 1) is valid on a 24 MHz crystal. */
        const uint32_t cold_source = a733_clock_dcxo_hz(osc) == 24000000u ? THS_BIT(24) : 0;
        if (!THS_CHECK(THS_STAGE_START, os_owner_update(THS_CCU + 0xfc0, UINT32_C(0x0700001f), cold_source)) ||
            !THS_CHECK(THS_STAGE_START, os_owner_update(THS_CCU + 0xfc0, THS_BIT(31), THS_BIT(31))))
            return 0;
    }
    if (!THS_CHECK(THS_STAGE_START, os_owner_update(THS_CCU + 0xfe4, THS_BIT(16), THS_BIT(16))) ||
        !THS_CHECK(THS_STAGE_START, os_owner_update(THS_CCU + 0xfe4, 1u, 1u)))
        return 0;
    /* Refuse an inherited running thermal service instead of clearing it. */
    if (!THS_CHECK(THS_STAGE_START, (os_owner_rd(THS_BASE + 0x04) & THS_MASK) == 0) ||
        !THS_CHECK(THS_STAGE_START, (os_owner_rd(THS_BASE + 0x10) & THS_MASK) == 0) ||
        !THS_CHECK(THS_STAGE_START, (os_owner_rd(THS_BASE + 0x14) & THS_MASK) == 0) ||
        !THS_CHECK(THS_STAGE_START, (os_owner_rd(THS_BASE + 0x18) & THS_MASK) == 0))
        return 0;
    for (unsigned i = 0; i < 3; ++i) {
        const uint32_t mask = i == 2 ? 4095u : UINT32_C(0x0fff0fff);
        uint32_t val = cal.correction[2 * i];
        if (i < 2) val |= (uint32_t)cal.correction[2 * i + 1] << 16;
        if (!THS_CHECK(THS_STAGE_START, ths_update(0xa0 + 4 * i, mask, val))) return 0;
    }
    /* A733 source acquisition, period and filter words (sun60iw2_thermal_init). */
    if (!THS_CHECK(THS_STAGE_START, ths_update(0x00, UINT32_MAX, UINT32_C(0x01df002f))) ||
        !THS_CHECK(THS_STAGE_START, ths_update(0x08, UINT32_C(0xfffff000), 28u << 12)) ||
        !THS_CHECK(THS_STAGE_START, ths_update(0x30, 7u, 5u)))
        return 0;
    static const uint16_t lim[3] = A733_BOARD_THERMAL_LIMITS;
    for (unsigned i = 0; i < A733_THERMAL_SENSORS; ++i) {
        if ((A733_BOARD_THERMAL_ALARM_MASK & THS_BIT(i)) &&
            !THS_CHECK(THS_STAGE_START, ths_update(0x40 + 4 * i, UINT32_C(0x0fff0fff), ((uint32_t)lim[0] << 16) | lim[1])))
            return 0;
        const unsigned shift = (i % 2) * 16;
        if ((A733_BOARD_THERMAL_CRITICAL_MASK & THS_BIT(i)) &&
            !THS_CHECK(THS_STAGE_START, ths_update(0x80 + 4 * (i / 2), 4095u << shift, (uint32_t)lim[2] << shift)))
            return 0;
    }
    os_owner_wr(THS_BASE + 0x20, THS_MASK);
    os_owner_wr(THS_BASE + 0x24, THS_MASK);
    os_owner_wr(THS_BASE + 0x28, THS_MASK);
    os_owner_wr(THS_BASE + 0x2c, THS_MASK);
    /* Keep THS_DATA_INTC clear until board qualification confirms data-ready IRQs; arm shutdown and alarm IRQs. */
    if (!THS_CHECK(THS_STAGE_START, ths_update(0x14, THS_MASK, A733_BOARD_THERMAL_CRITICAL_MASK)) ||
        !THS_CHECK(THS_STAGE_START, ths_update(0x18, THS_MASK, A733_BOARD_THERMAL_ALARM_MASK)) ||
        !THS_CHECK(THS_STAGE_START, ths_update(0x04, THS_MASK, THS_MASK)) ||
        !THS_CHECK(THS_STAGE_START, a733_clock_gpadc24m_valid(os_owner_rd(THS_CCU + 0xfc0), osc)) ||
        !THS_CHECK(THS_STAGE_START, (os_owner_rd(THS_CCU + 0xfe4) & UINT32_C(0x10001)) == UINT32_C(0x10001)))
        return 0;
    if (thermal.token.exclusive & A733_CLOCK_GPADC24M) {
        struct a733_clock_token stable;
        if (!THS_CHECK(THS_STAGE_START, a733_clock_publish_stable(&providers.shared.clocks, &thermal.token,
                A733_CLOCK_GPADC24M, deadline(), &stable) == A733_CLOCK_OK))
            return 0;
        thermal.token = stable;
    }
    return 1;
}

static enum a733_thermal_result ths_read(struct a733_thermal_sample *out)
{
    if (!THS_CHECK(THS_STAGE_ACTIVE, (os_owner_rd(THS_BASE + 0x04) & THS_MASK) == THS_MASK))
        return A733_THERMAL_RETAINED;
    const uint32_t flags = os_owner_rd(THS_BASE + 0x20) & THS_MASK;
    const uint32_t crit = os_owner_rd(THS_BASE + 0x24) & THS_MASK;
    const uint32_t off = os_owner_rd(THS_BASE + 0x28) & THS_MASK;
    const uint32_t alarm = os_owner_rd(THS_BASE + 0x2c) & THS_MASK;
    struct a733_thermal_sample sample = {.critical = (uint8_t)crit, .alarm = (uint8_t)alarm, .alarm_off = (uint8_t)off};
    for (unsigned i = 0; i < A733_THERMAL_SENSORS; ++i) if (flags & THS_BIT(i)) {
        sample.code[i] = (uint16_t)(os_owner_rd(THS_BASE + 0xc0 + 4 * i) & 4095u);
        if (a733_thermal_temperature(sample.code[i], &sample.millicelsius[i]))
            sample.valid |= (uint8_t)THS_BIT(i);
    }
    if (flags) os_owner_wr(THS_BASE + 0x20, flags);
    if (crit) os_owner_wr(THS_BASE + 0x24, crit);
    if (off) os_owner_wr(THS_BASE + 0x28, off);
    if (alarm) os_owner_wr(THS_BASE + 0x2c, alarm);
    if (!(sample.valid | crit | alarm | off)) return A733_THERMAL_AGAIN;
    if (!THS_CHECK(THS_STAGE_ACTIVE, thermal.sequence != UINT32_MAX) ||
        !THS_CHECK(THS_STAGE_ACTIVE, a733_counter_clock_now(&providers.shared.counter, &sample.observed_us) == 1))
        return A733_THERMAL_RETAINED;
    sample.sequence = ++thermal.sequence;
    *out = sample;
    return A733_THERMAL_SAMPLE;
}

/* Disable converters and local interrupt enables on an OS stop; kept out of line for linked stop checks. */
static __attribute__((noinline)) int ths_stop(void)
{
    return THS_CHECK(THS_STAGE_STOPPED, (os_owner_rd(THS_BASE + 0x10) & THS_MASK) == 0) &&
        THS_CHECK(THS_STAGE_STOPPED, ths_update(0x14, THS_MASK, 0)) &&
        THS_CHECK(THS_STAGE_STOPPED, ths_update(0x18, THS_MASK, 0)) &&
        THS_CHECK(THS_STAGE_STOPPED, ths_update(0x04, THS_MASK, 0)) &&
        THS_CHECK(THS_STAGE_STOPPED, (os_owner_rd(THS_BASE + 0x04) & THS_MASK) == 0) &&
        THS_CHECK(THS_STAGE_STOPPED, (os_owner_rd(THS_BASE + 0x14) & THS_MASK) == 0) &&
        THS_CHECK(THS_STAGE_STOPPED, (os_owner_rd(THS_BASE + 0x18) & THS_MASK) == 0);
}

static void publish_critical(void)
{
    atomic_store_explicit(&load_state, A733_THERMAL_CRITICAL, memory_order_release);
    /* Admission ends immediately. Keep the reading's own deadline in failure
     * snapshots so a fresh overtemperature trip does not look stale. */
    uint64_t until = thermal.policy.critical ? fresh_until() : 0;
    publish_status((until << 2) | A733_THERMAL_CRITICAL);
}

static void cancel_from(uint32_t site, const void *here)
{
    OS_WITH_NPU(os_npu_thermal(0, 1, 0, a733_smp_counter() / 24, OS_NPU_STOP_THERMAL_CANCEL);)
    publish_critical();
    atomic_store_explicit(&thermal.failed, 1, memory_order_release);
    uint32_t value = thermal.critical_word ? thermal.critical_word : thermal.fault_site;
    if (!os_quiesce_fault_at(&thermal_quiesce, thermal.fault_order, site, value, here))
        board_fail_at(site, value, here);
    /* Wake admission waiters after the registry publishes the permanent failure. */
    os_application_wake_main();
}
#define cancel() cancel_from(SUNSTONE_CRUMB_FAIL_SITE(THERMAL), SUNSTONE_CRUMB_HERE())

static void publish_load(enum a733_thermal_level level)
{
    if (level == A733_THERMAL_NORMAL && a733_thermal_policy_seen(&thermal.policy) != 31)
        level = A733_THERMAL_THROTTLE;
    uint64_t next=(fresh_until()<<2)|level;
    uint64_t previous = atomic_exchange_explicit(&load_state, next, memory_order_release);
    publish_status(next);
    uint64_t now=a733_smp_counter()/24;
    if ((previous & 3) != (next & 3) || ((now > (previous >> 2)) != (now > (next >> 2))))
        os_application_wake_main();
}

static int policy(void *v, enum a733_thermal_level level)
{
    if (v != &thermal) return -1;
    return level == A733_THERMAL_CRITICAL ? 0 : 1;
}

/* IRQ callbacks share the SMP kernel critical section with task rearm. They
 * never inspect THS status or enter the platform register lock. */
void os_thermal_irq(void)
{
    UBaseType_t saved = taskENTER_CRITICAL_FROM_ISR();
    if (!thermal.masked) {
        thermal.masked = 1;
        if (!gicv3_spi_mask(&thermal.irq)) atomic_store_explicit(&thermal.failed, 1, memory_order_release);
    }
    atomic_store_explicit(&thermal.pending, 1, memory_order_release);
    taskEXIT_CRITICAL_FROM_ISR(saved);
    BaseType_t woken = pdFALSE;
    if (thermal.handle) vTaskNotifyGiveFromISR(thermal.handle, &woken);
    portYIELD_FROM_ISR(woken);
}

static int mask(void)
{
    taskENTER_CRITICAL();
    int ok = 1;
    if (!thermal.masked) { thermal.masked = 1; ok = gicv3_spi_mask(&thermal.irq); }
    taskEXIT_CRITICAL();
    return ok;
}

static int rearm(void)
{
    int ok = 1;
    taskENTER_CRITICAL();
    if (live() && !atomic_load_explicit(&thermal.pending, memory_order_acquire) && thermal.masked) {
        uint64_t now = a733_smp_counter() / 24;
        if (thermal.rearm_deadline && now >= thermal.rearm_deadline) ok = 0;
        else {
            int r = gicv3_spi_rearm(&thermal.irq);
            if (r == 1) { thermal.masked = 0; thermal.rearm_deadline = 0; }
            else if (r < 0) ok = 0;
            /* Preserve the GIC propagation availability budget in elapsed time. */
            else if (!thermal.rearm_deadline) thermal.rearm_deadline = now + 100000;
        }
    }
    taskEXIT_CRITICAL();
    return ok;
}

/* Failure record value (RTC word 0x11c) for a CRITICAL stop: bit 31 set; bit 30 stale;
 * bits 26:24 lowest critical channel; bits 23:0 millicelsius clamped to 0..0xffffff. */
static uint32_t critical_reading(void)
{
    unsigned m = thermal.policy.critical ? thermal.policy.critical : (1u << thermal.policy.sensor), i = 0;
    while (i < 4 && !(m & (1u << i))) ++i;
    int32_t c = thermal.policy.millicelsius[i];
    if (c < 0) c = 0;
    if (c > 0xffffff) c = 0xffffff;
    return UINT32_C(0x80000000) | ((thermal.policy.stale & (1u << i)) ? UINT32_C(0x40000000) : 0) |
        ((uint32_t)i << 24) | (uint32_t)c;
}

/* Owner lost liveness without a reading or hardware fault behind it: 0x20000000 | failed terms of live(). */
static uint32_t lost_liveness(void)
{
    return UINT32_C(0x20000000) | (board_live(NULL) ? 0u : 1u) |
        (atomic_load_explicit(&providers.shared.clocks.failed, memory_order_acquire) ? 4u : 0u) |
        (atomic_load_explicit(&thermal.failed, memory_order_acquire) ? 8u : 0u) |
        ((atomic_load_explicit(&providers.shared.locks.retained, memory_order_acquire) & 1u) ? 32u : 0u) |
        (((board_live_refusal() >> 28) & 7u) << 8);
}

static int fault_from(uint32_t site, const void *here)
{ cancel_from(site, here); thermal.retaining = 1; (void)mask(); return -1; }
#define fault() fault_from(SUNSTONE_CRUMB_FAIL_SITE(THERMAL), SUNSTONE_CRUMB_HERE())

/* A CRITICAL reading stops the OS (reset to FEL). This task is the CPU clock owner's only caller, so it keeps
 * stepping the CPU clock close until the supervisor authorizes THS shutdown. */
static int critical_from(uint32_t site, const void *here)
{
    thermal.critical_word = critical_reading();
    if (!os_stop_critical(site, thermal.critical_word, here)) {
        board_fail_at(site, thermal.critical_word, here);
        return fault_from(site, here);
    }
    OS_WITH_NPU(os_npu_thermal(0, 1, 0, a733_smp_counter() / 24, OS_NPU_STOP_THERMAL_CRITICAL);)
    publish_critical();
    os_application_wake_main();
    thermal.critical_close = 1;
    return 1;
}
#define critical() critical_from(SUNSTONE_CRUMB_FAIL_SITE(THERMAL), SUNSTONE_CRUMB_HERE())

/* The oldest channel determines both deadlines. Once stale, wait for loss
 * instead of repeatedly waking at an expired admission deadline. */
static uint64_t admission_end(void)
{
    if (!thermal.policy.updated) return thermal.policy.start_us + A733_THERMAL_STALE_US + 1;
    return (atomic_load_explicit(&load_state, memory_order_relaxed) >> 2) + 1;
}

static uint64_t policy_deadline(void)
{
    return admission_end() + (thermal.policy.stale ? A733_THERMAL_LOST_US - A733_THERMAL_STALE_US : 0);
}

static int sample_sensors(int closing)
{
    unsigned notified = atomic_exchange_explicit(&thermal.pending, 0, memory_order_acq_rel);
    uint64_t n = a733_smp_counter() / 24;
    int read = closing || notified || n >= thermal.next_read;
    if (read || n >= policy_deadline()) {
        struct a733_thermal_sample sample;
        enum a733_thermal_result r = A733_THERMAL_AGAIN;
        uint64_t t = n;
        if (read) {
            if (!thermal.next_read) thermal.next_read = n;
            r = ths_read(&sample);
            if (!a733_counter_clock_now(&providers.shared.counter, &t)) return fault();
            /* Keep the 25 ms phase even after an early IRQ. */
            if (t >= thermal.next_read)
                thermal.next_read+=(1+(t-thermal.next_read)/25000)*25000;
        }
        /* A delayed read can replace the oldest channel on the expiry pass.
         * Apply the overdue policy before accepting the replacement. */
        if (r == A733_THERMAL_SAMPLE && sample.observed_us >= policy_deadline()) {
            enum a733_thermal_level overdue = a733_thermal_policy_update(&thermal.policy,
                sample.observed_us, A733_THERMAL_AGAIN, NULL);
            if (overdue == A733_THERMAL_CRITICAL) {
                record_reading(t, overdue);
                return critical();
            }
        }
        enum a733_thermal_level level = a733_thermal_policy_update(&thermal.policy, t,
            thermal.hw_fault ? A733_THERMAL_INVALID : r, &sample);
        record_reading(t, level);
        if (thermal.hw_fault) { thermal.critical_word = 0; return fault(); }
        if (level == A733_THERMAL_CRITICAL) return critical();
        if (closing) return 1;
        publish_load(level);
        /* Passive throttling admits work. Staleness suspends admission until
         * all channels recover, keeping the original deadline for the NPU watchdog. */
        OS_WITH_NPU(os_npu_thermal(thermal.policy.seen == THS_MASK && !thermal.policy.stale, 0,
            admission_end(), t, OS_NPU_STOP_THERMAL_LEVEL);)
    }
    return 1;
}

/* Owner task only. 1 after a completed bounded step, -1 once failed. */
static int step(void)
{
    if (thermal.critical_close) {
        if (!mask() || !live() || os_cpu_clock_step(&thermal.policy) < 0) return fault();
        return 1;
    }
    if (!owner() && !thermal.retaining) {
        thermal.critical_word = thermal.hw_fault ? 0 : lost_liveness();
        cancel();
        thermal.retaining = 1;
    }
    if (thermal.retaining) { (void)mask(); return -1; }
    if (!thermal.active) {
        if (!ths_start()) return fault();
        uint64_t t;
        if (!a733_counter_clock_now(&providers.shared.counter, &t) ||
            !a733_thermal_policy_init(&thermal.policy, t, policy, &thermal) ||
            !a733_thermal_policy_cpu_limit(&thermal.policy, thermal.cpu_critical_millicelsius))
            return fault();
#ifdef SUNSTONE_THERMAL_PERF_PASSIVE_MC
        if (!a733_thermal_policy_cpu_passive(&thermal.policy, SUNSTONE_THERMAL_PERF_PASSIVE_MC))
            return fault();
#endif
        thermal.active = 1;
        return 1;
    }
    int result = sample_sensors(0);
    if (result < 0 || thermal.critical_close) return result;
    if (!THS_CHECK(THS_STAGE_ACTIVE, rearm())) return fault();
    /* Snapshot the cached policy at its own 125 ms deadline, including passes with no THS read. */
    record_reading(a733_smp_counter() / 24, a733_thermal_policy_level(&thermal.policy));
    /* After the thermal step so CRITICAL stops the OS first. A CPU clock fault stays with apps/os/cpu.c. */
    (void)os_cpu_clock_step(&thermal.policy);
    return 1;
}

static uint64_t idle_deadline(void)
{
    uint64_t now = a733_smp_counter() / 24, until = thermal.next_read;
    if (!thermal.active || thermal.retaining || thermal.critical_close || !live() ||
        atomic_load_explicit(&thermal_stop_authorized, memory_order_acquire)) return now + 1000;
    /* A clock or GIC retry must never postpone a scheduled sensor read. */
    if (thermal.masked || os_cpu_clock_busy()) {
        if (!until || now + 1000 < until) until = now + 1000;
        if (thermal.rearm_deadline && thermal.rearm_deadline < until) until = thermal.rearm_deadline;
    }
    if (readings.next && readings.next < until) until = readings.next;
    uint64_t expiry = policy_deadline();
    if (expiry < until) until = expiry;
    return until;
}

/* One stop operation per pass; keep sampling until earlier classes have drained. */
static unsigned stop_masked;
static void thermal_stop_step(void)
{
    if (!live()) { cancel(); return; }
    if (!stop_masked) { if (!mask()) { cancel(); return; } stop_masked = 1; return; }
    if (*(volatile uint32_t *)(uintptr_t)thermal.irq.distributor & (UINT32_C(1) << 31)) return;
    /* The stop request can overtake an IRQ. Check the last available conversion
     * after masking so a critical reading still supersedes a card reboot. */
    if (thermal.policy.initialized && !thermal.critical_close && sample_sensors(1) < 0) return;
    if (!ths_stop() || !live()) { cancel(); return; }
    sunstone_crumb(SUNSTONE_CRUMB_THERMAL_DONE, 0);
    os_quiesce_complete(&thermal_quiesce);
}

/* Retain the THS clock token (setting no_temperature so CPU clocks return to their boot points) and step the
 * CPU clock owner until that return finishes. */
static void end(void)
{
    if (thermal.token.id) {
        while (a733_clock_retain(&providers.shared.clocks, &thermal.token) == A733_CLOCK_BUSY) vTaskDelay(1);
        thermal.token = (struct a733_clock_token){0};
    }
    while (os_cpu_clock_busy() && os_cpu_clock_step(&thermal.policy) > 0) vTaskDelay(1);
    for (;;) vTaskSuspend(NULL);
}

void os_thermal_task(void *unused)
{
    (void)unused;
    if (!sunstone_deadline_register()) { (void)fault(); end(); }
    os_thermal_wake_record.begin_us = a733_smp_counter() / 24;
    for (;;) {
        if (atomic_load_explicit(&thermal_stop_authorized, memory_order_acquire) &&
            os_quiesce_result(&thermal_quiesce) != OS_QUIESCE_FAULT) {
            thermal_stop_step();
            if (os_quiesce_result(&thermal_quiesce) == OS_QUIESCE_DONE) for (;;) vTaskSuspend(NULL);
        } else if (step() == 1) BOARD_PROGRESS(OS_TASK_THERMAL);
        if (thermal.retaining) end();
        int result=sunstone_deadline_wait_until(idle_deadline());
        os_thermal_wake_record.last_us = a733_smp_counter() / 24;
        ++os_thermal_wake_record.waits;
        if (result == SUNSTONE_DEADLINE_NOTIFIED) ++os_thermal_wake_record.notifications;
        else if (result == SUNSTONE_DEADLINE_EXPIRED) ++os_thermal_wake_record.deadlines;
        else { ++os_thermal_wake_record.errors; (void)fault(); end(); }
    }
}

/* Optional lower CPU-only CRITICAL trip for test images (0 keeps the vendor 110 C trip). */
#ifndef SUNSTONE_THERMAL_TEST_CRITICAL_MC
#define SUNSTONE_THERMAL_TEST_CRITICAL_MC 0
#endif
_Static_assert(SUNSTONE_THERMAL_TEST_CRITICAL_MC >= 0 && SUNSTONE_THERMAL_TEST_CRITICAL_MC <= 110000, "test CRITICAL trip");

static int construct(void)
{
    if (!board_live(NULL) || !mappings()) return 0;
    thermal.cpu_critical_millicelsius = SUNSTONE_THERMAL_TEST_CRITICAL_MC;
    thermal.irq = (struct gicv3_spi){0x03400000, A733_THERMAL_INTID};
    thermal.masked = 1;
    atomic_init(&thermal.failed, 0);
    atomic_init(&thermal.pending, 0);
    /* APB1 and GPADC0_24M are adopted as boot left them (FEL leaves APB1 at PERI0/6, boot0 at SYS24M/1);
     * GPADC0_24M is configured exclusively on first run when found off, then published shared for GPADC0. */
    const uint32_t apb1 = os_owner_rd(THS_CCU + 0x518) & UINT32_C(0x0300001f);
    const uint32_t gpadc = os_owner_rd(THS_CCU + 0xfc0);
    const uint32_t osc = os_owner_rd(THS_XO);
    const unsigned parent = apb1 >> 24, div = (apb1 & 31u) + 1u;
    const uint32_t hz = parent == 0 ? 24000000u : parent == 3 ? 600000000u : 0;
    if (!hz || hz % div) return 0;
    if (a733_clock_gpadc24m_valid(gpadc, osc)) thermal.configure_adc_clock = 0;
    else if (!(gpadc >> 31)) thermal.configure_adc_clock = 1;
    else return 0;
    thermal.apb1 = apb1;
    a733_clock_mask_t shared = A733_CLOCK_FABRIC | A733_CLOCK_REF | A733_CLOCK_OSC;
    a733_clock_mask_t exclusive = A733_CLOCK_THS;
    if (thermal.configure_adc_clock) exclusive |= A733_CLOCK_GPADC24M;
    else shared |= A733_CLOCK_GPADC24M;
    if (parent == 3) shared |= A733_CLOCK_PERI0;
    return a733_clock_acquire(&providers.shared.clocks, A733_BOARD_THERMAL_OWNER,
        shared, exclusive, deadline(), &thermal.token) == A733_CLOCK_OK;
}

int os_thermal_pins(struct a733_pin_handoff *pins) { return pins != NULL; }

/* Ring capacity: the largest report readable in one 16-bit reply page (65535 bytes: 1168 rows, 146 s at 125 ms). */
#define OS_THERMAL_ROWS ((UINT16_MAX - sizeof(struct os_thermal_report)) / sizeof(struct os_thermal_reading))

int os_thermal_memory(void)
{
    if (readings.rows) return 1;
    readings.rows = os_owner_memory(OS_THERMAL_ROWS * sizeof(*readings.rows), 0, OS_MEMORY_CACHED);
    if (!readings.rows) return 0;
    readings.capacity = (unsigned)OS_THERMAL_ROWS;
    return 1;
}

int os_thermal_start(void)
{
    if (!os_cpu_quiesce_register() || !os_quiesce_register(&thermal_quiesce)) return 0;
    if (!os_thermal_memory() || !construct()) return 0;
    if (!os_cpu_admit()) return 0;
    thermal.handle = os_guarded_task_create(os_thermal_task, "os-thermal", 2048, NULL, OS_PRIORITY_THERMAL, &thermal.task);
    return thermal.handle != NULL;
}

TaskHandle_t os_thermal_task_handle(void) { return thermal.handle; }
