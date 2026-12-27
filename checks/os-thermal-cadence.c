/* Execute the real owner step, THS register sequence and report writer (apps/os/thermal.c)
 * on the real FreeRTOS kernel under the host shim (checks/host/). The owner is the test task,
 * its critical sections are the kernel's, and the counter is the shim's A733 counter set by
 * each command. The THS/CCU registers, GIC, CPU clock step and boot record are modeled at the
 * hardware boundary. checks/os-thermal-cadence.py drives it over a pipe: one command per line. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "host_rtos.h"
#ifndef THERMAL_SOURCE
#define THERMAL_SOURCE "../apps/os/thermal.c"
#endif
#include THERMAL_SOURCE

struct board_application board;
struct board_provider providers;
uint64_t cadence_state[12], cadence_read_times[256];
/* The reading table, which os_thermal_start takes from the ledger on the board. */
#define CADENCE_ROWS (60u * 10u + 2u)
static struct os_thermal_reading cadence_rows[CADENCE_ROWS];
uint8_t cadence_report[sizeof(struct os_thermal_report) + CADENCE_ROWS * sizeof(struct os_thermal_reading)];
static uint64_t read_delay;
#define model_time host_time_us()
static unsigned reads, clocks, failures, valid_mask, read_fault, hw_stops;
static int rearm_ok;
static uint32_t distributor;
static int32_t temperature;
static uint32_t reg_ths_en, reg_ths_intc, reg_ths_shut, reg_ths_alarm, reg_ccu_fe4, reg_ccu_fc0;

/* Inverse of a733_thermal_temperature: high codes below 63 C, low codes at or above 63 C. */
static uint16_t code_for(int32_t mc)
{
    if (mc >= 63000) {
        int32_t c = 2835 - mc / 59;
        return (uint16_t)(c < 1 ? 1 : c > 1769 ? 1769 : c);
    }
    int32_t c = 2822 - mc / 62;
    return (uint16_t)(c < 1770 ? 1770 : c > 4094 ? 4094 : c);
}

int a733_counter_clock_now(void *v, uint64_t *out) { (void)v; *out = model_time; return 1; }
int board_live(void *v) { (void)v; return 1; }
uint32_t board_live_refusal(void) { return 0; }
int os_stop_requested(void) { return 0; }
int os_stop_critical(uint32_t site, uint32_t value, const void *caller)
{ (void)site; (void)value; (void)caller; return stop_masked && !hw_stops; }
unsigned os_application_activity_generation(void) { return 7; }
static int failure_wake_pending;
static unsigned wake_count;
void os_service_absent(enum os_service s) { assert(s == OS_SERVICE_THERMAL); failure_wake_pending = 1; }
void os_application_wake_main(void) { ++wake_count; failure_wake_pending = 0; }
/* The CPU clocks' return to their boot points takes `closing` steps once the thermal token is retained. */
static unsigned clock_busy, closing;
int os_cpu_clock_step(const struct a733_thermal_policy *p)
{
    (void)p; ++clocks;
    if (closing && atomic_load_explicit(&providers.shared.clocks.no_temperature, memory_order_acquire)) --closing;
    return 1;
}
int os_cpu_clock_busy(void)
{ return clock_busy || (closing && atomic_load_explicit(&providers.shared.clocks.no_temperature, memory_order_acquire)); }
static unsigned npu_allow, npu_stop, npu_changes;
static uint64_t npu_until;
void os_npu_thermal(int allow, int stop, uint64_t until, uint64_t now, enum os_npu_stop_issuer issuer)
{
    (void)now; (void)issuer;
    if (npu_stop) return;
    if (stop || npu_allow != (unsigned)allow) ++npu_changes;
    npu_allow = allow;
    npu_stop = stop;
    npu_until = until;
}
static uint32_t last_fail_value;
void board_fail_at(uint32_t site, uint32_t value, const void *caller)
{ (void)site; (void)caller; last_fail_value = value; ++failures; }
int gicv3_spi_mask(const struct gicv3_spi *irq) { (void)irq; return 1; }
int gicv3_spi_rearm(const struct gicv3_spi *irq) { (void)irq; return rearm_ok; }
/* The registry sets no_temperature on THS token retain (drivers/clock/a733_clock_leases.c). */
enum a733_clock_result a733_clock_retain(struct a733_clock_leases *c, const struct a733_clock_token *t)
{
    (void)c; (void)t;
    atomic_store_explicit(&providers.shared.clocks.no_temperature, 1, memory_order_release);
    return A733_CLOCK_OK;
}
enum a733_clock_result a733_clock_token_status(struct a733_clock_leases *c, const struct a733_clock_token *t)
{ (void)c; return t && t->id ? A733_CLOCK_OK : A733_CLOCK_INVALID; }
enum a733_clock_result a733_clock_publish_stable(struct a733_clock_leases *c, const struct a733_clock_token *t,
    a733_clock_mask_t s, uint64_t d, struct a733_clock_token *out)
{ (void)c; (void)d; *out = *t; out->shared |= s; out->exclusive &= ~s; return A733_CLOCK_OK; }

uint32_t os_owner_rd(uintptr_t a)
{
    if (a == THS_BASE + 0x04) return read_fault ? 0u : reg_ths_en;
    if (a == THS_BASE + 0x10) return reg_ths_intc;
    if (a == THS_BASE + 0x14) return reg_ths_shut;
    if (a == THS_BASE + 0x18) return reg_ths_alarm;
    if (a == THS_BASE + 0x20) {
        if (reads < 256) cadence_read_times[reads] = model_time;
        ++reads;
        host_advance_us(read_delay);
        return valid_mask;
    }
    if (a == THS_BASE + 0x24 || a == THS_BASE + 0x28 || a == THS_BASE + 0x2c) return 0;
    if (a >= THS_BASE + 0xc0 && a < THS_BASE + 0xc0 + 4 * A733_THERMAL_SENSORS) return code_for(temperature);
    if (a == THS_CCU + 0xfe4) return reg_ccu_fe4;
    if (a == THS_CCU + 0xfc0) return reg_ccu_fc0;
    return 0;
}
void os_owner_wr(uintptr_t a, uint32_t v)
{
    if (a == THS_BASE + 0x04) {
        if (reg_ths_en && !(v & THS_MASK)) ++hw_stops;
        reg_ths_en = v;
    } else if (a == THS_BASE + 0x14) reg_ths_shut = v;
    else if (a == THS_BASE + 0x18) reg_ths_alarm = v;
}
int os_owner_update(uintptr_t a, uint32_t mask, uint32_t value)
{
    if (a == THS_CCU + 0xfe4) { reg_ccu_fe4 = (reg_ccu_fe4 & ~mask) | (value & mask); return 1; }
    if (a == THS_CCU + 0xfc0) { reg_ccu_fc0 = (reg_ccu_fc0 & ~mask) | (value & mask); return 1; }
    return 0;
}

#define NEVER(name) static void never_##name(void) { fprintf(stderr, "FAIL %s called\n", #name); abort(); }
NEVER(translate) NEVER(cpu_admit) NEVER(memory)
int aarch64_device_translate(uintptr_t a, int w, struct aarch64_translation *t)
{ (void)a; (void)w; (void)t; never_translate(); return 0; }
int os_cpu_admit(void) { never_cpu_admit(); return 0; }
static struct os_boot boot;
const struct os_boot *os_boot(void) { return &boot; }
void *os_owner_memory_below(uint64_t b, uint64_t a, unsigned at, uint64_t l)
{ (void)b; (void)a; (void)at; (void)l; never_memory(); return NULL; }

/* Operations: reset, step, begin/end window, delay, temperature, retaining,
 * rearm refusal, inactive startup. All production branches execute normally. */
int cadence_control(unsigned op, uint64_t at, uint64_t value)
{
    int result = 1;
    host_reset_time_us(at);
    if (op == 0) {
        memset(&thermal, 0, sizeof(thermal));
        memset(&readings, 0, sizeof(readings));
        readings.rows = cadence_rows; readings.capacity = CADENCE_ROWS;
        memset(&window, 0, sizeof(window));
        memset(&providers, 0, sizeof(providers));
        memset(&board, 0, sizeof(board));
        memset(cadence_state, 0, sizeof(cadence_state));
        memset(cadence_report, 0, sizeof(cadence_report));
        thermal_record_origin_us = 0;
        stop_masked = 0;
        npu_allow = npu_stop = npu_changes = 0;
        npu_until = 0;
        atomic_store_explicit(&thermal_quiesce.result, OS_QUIESCE_PENDING, memory_order_relaxed);
        atomic_store_explicit(&thermal_quiesce.fault_state, 0, memory_order_relaxed);
        thermal_quiesce.visited = 0;
        clock_busy = 0; reads = clocks = failures = read_fault = hw_stops = 0;
        last_fail_value = 0; read_delay = 0; rearm_ok = 1; temperature = 40000; valid_mask = 31;
        reg_ths_en = THS_MASK; reg_ths_intc = 0; reg_ths_shut = THS_MASK; reg_ths_alarm = THS_MASK;
        reg_ccu_fe4 = UINT32_C(0x10001); reg_ccu_fc0 = UINT32_C(0x80000000);
        thermal.handle = xTaskGetCurrentTaskHandle();
        thermal.active = 1; thermal.masked = 1;
        thermal.token = (struct a733_clock_token){.id = 1, .owner = A733_BOARD_THERMAL_OWNER,
            .shared = A733_CLOCK_GPADC24M, .exclusive = A733_CLOCK_THS};
        boot.epoch = 11; boot.generation = 12;
        a733_thermal_policy_init(&thermal.policy, at, policy, &thermal);
        a733_thermal_policy_cpu_limit(&thermal.policy, 70000);
        atomic_store(&status_generation, 0);
        atomic_store_explicit(&load_state, A733_THERMAL_THROTTLE, memory_order_relaxed);
    } else if (op == 1) {
        result = step();
        if (result < 0 && rearm_ok <= 0) {
            assert(thermal.masked && thermal.contained && !reg_ccu_fe4);
            assert(reg_ccu_fc0 == UINT32_C(0x80000000) && !thermal.token.id);
            assert(atomic_load(&providers.shared.clocks.no_temperature));
        }
    }
    else if (op == 2) os_thermal_record_begin();
    else if (op == 3) {
        os_thermal_record_end((int)value);
        uint32_t total = window.header.bytes;
        for (uint32_t off = 0; off < total;) {
            size_t copied = 0, n = total - off;
            if (n > 1024) n = 1024;
            uint32_t extent = 0;
            if (os_thermal_report_copy(7, off, n, cadence_report + off, &copied, &extent) != 1 ||
                copied != n || extent != total) return -2;
            off += (uint32_t)copied;
        }
        cadence_state[6] = total;
    } else if (op == 4) read_delay = value;
    else if (op == 5) temperature = (int32_t)value;
    else if (op == 6) thermal.retaining = (unsigned)value;
    else if (op == 7) { rearm_ok = -1; thermal.masked = 1; }
    else if (op == 8) { thermal.active = 0; }
    else if (op == 9) valid_mask = (unsigned)value;
    else if (op == 10) thermal.hw_fault = (unsigned)value;
    else if (op == 11) atomic_store_explicit(&thermal.pending, 1, memory_order_release);
    else if (op == 12) result = (int)idle_deadline();
    else if (op == 13) clock_busy = (unsigned)value;
    else if (op == 14) { rearm_ok = 0; thermal.masked = 1; }
    else if (op == 15) read_fault = (unsigned)value;
    else if (op == 19) {
        thermal.irq.distributor = (uintptr_t)&distributor;
        thermal_stop_step();
        result = thermal.critical_close && hw_stops == 1 && thermal.masked &&
            os_quiesce_result(&thermal_quiesce) == OS_QUIESCE_DONE;
    }
    else if (op == 17) {
        thermal.hw_fault = 1;
        thermal.fault_site = (uint32_t)value;
        atomic_store_explicit(&providers.shared.clocks.failed, 1, memory_order_release);
    }
    else if (op == 18) result = a733_thermal_policy_cpu_passive(&thermal.policy, (uint32_t)value);
    /* The failure value: the thermal service's own record where the registry holds one, else the board's. */
    else if (op == 16) result = (int)(os_quiesce_recorded(&thermal_quiesce) ? thermal_quiesce.value : last_fail_value);
    assert(!failure_wake_pending);
    cadence_state[0] = atomic_load_explicit(&readings.count, memory_order_acquire);
    cadence_state[1] = readings.next; cadence_state[2] = reads; cadence_state[3] = clocks;
    cadence_state[4] = failures; cadence_state[5] = thermal.active;
    cadence_state[7] = thermal.policy.sequence;
    cadence_state[8] = (uint64_t)os_thermal_throttled();
    cadence_state[9] = thermal.next_read; cadence_state[10] = thermal_record_origin_us;
    cadence_state[11] = model_time;
    if (op != 19 && (os_quiesce_requested(&thermal_quiesce) || os_quiesce_result(&thermal_quiesce) != OS_QUIESCE_PENDING ||
        atomic_load_explicit(&thermal_stop_authorized, memory_order_acquire))) abort();
    return result;
}

#ifdef SUNSTONE_SYSINFO
/* Model expiry during status publication and refresh during a reader's clock sample. */
static unsigned sensor_level;
static int expire_on_status, refresh_on_clock;
void os_obs_thermal(const struct a733_thermal_policy *p, unsigned level)
{
    assert(p == &thermal.policy);
    sensor_level = level;
    if (expire_on_status) host_advance_us(1);
}
uint64_t __wrap_a733_smp_counter(void)
{
    if (refresh_on_clock) {
        refresh_on_clock = 0;
        publish_load(A733_THERMAL_NORMAL);
    }
    return host_counter();
}
static void check_readiness(void)
{
    struct ss_thermal_status s;
    const uint64_t expiry = A733_THERMAL_STALE_US;
    cadence_control(0, 0, 0);
    host_reset_time_us(1); /* The initial zero deadline has expired. */
    wake_count = 0;
    publish_load(A733_THERMAL_NORMAL);
    ss_thermal_status(&s);
    assert(wake_count == 1 && s.level == A733_THERMAL_THROTTLE && s.deadline_us == expiry);
    assert(sensor_level == A733_THERMAL_NORMAL);
    publish_load(A733_THERMAL_NORMAL);
    assert(wake_count == 1);
    thermal.policy.seen = THS_MASK;
    atomic_store(&thermal.policy.published_seen, THS_MASK);
    publish_load(A733_THERMAL_NORMAL);
    assert(wake_count == 2 && !os_thermal_throttled());

    /* A new deadline alone needs no wake. Crossing the old one does. */
    for (unsigned i = 0; i < A733_THERMAL_SENSORS; ++i) thermal.policy.seen_us[i] = 1;
    publish_load(A733_THERMAL_NORMAL);
    assert(wake_count == 2);
    host_reset_time_us(expiry + 1);
    assert(!os_thermal_throttled());
    for (unsigned i = 0; i < A733_THERMAL_SENSORS; ++i) thermal.policy.seen_us[i] = expiry;
    expire_on_status = 1;
    publish_load(A733_THERMAL_NORMAL);
    expire_on_status = 0;
    assert(wake_count == 3 && !os_thermal_throttled());

    host_reset_time_us(2 * expiry + 1);
    assert(os_thermal_throttled());
    for (unsigned i = 0; i < A733_THERMAL_SENSORS; ++i) thermal.policy.seen_us[i] = 2 * expiry;
    refresh_on_clock = 1;
    assert(!os_thermal_throttled() && wake_count == 4);
    publish_load(A733_THERMAL_THROTTLE);
    publish_load(A733_THERMAL_THROTTLE);
    assert(wake_count == 5);
    publish_load(A733_THERMAL_CRITICAL);
    ss_thermal_status(&s);
    assert(wake_count == 6 && s.level == A733_THERMAL_CRITICAL && sensor_level == A733_THERMAL_CRITICAL);
}
#endif

static void commands(void *unused)
{
    (void)unused;
#ifdef SUNSTONE_SYSINFO
    check_readiness();
#endif
    char line[256];
    while (fgets(line, sizeof line, stdin)) {
        unsigned op; unsigned long long at, value;
        if (sscanf(line, "call %u %llu %llu", &op, &at, &value) == 3) {
            int r = cadence_control(op, at, value);
            printf("%u", (unsigned)r);
            for (unsigned i = 0; i < 12; ++i) printf(" %llu", (unsigned long long)cadence_state[i]);
            puts("");
        } else if (!strncmp(line, "status", 6)) {
            struct ss_thermal_status s;
            ss_thermal_status(&s);
            printf("%u %u %u %u %u %u %u %llu\n", s.cause, s.stale, s.passive,
                a733_thermal_policy_cooling(&thermal.policy), npu_allow, npu_stop, npu_changes,
                (unsigned long long)npu_until);
        } else if (!strncmp(line, "report", 6)) {
            for (uint64_t i = 0; i < cadence_state[6]; ++i) printf("%02x", cadence_report[i]);
            puts("");
        } else if (!strncmp(line, "times", 5)) {
            for (uint64_t i = 0; i < cadence_state[2] && i < 256; ++i) printf("%llu ", (unsigned long long)cadence_read_times[i]);
            puts("");
        } else abort();
        fflush(stdout);
    }
}

static int count_levels(void *cookie, enum a733_thermal_level level)
{
    ++((unsigned *)cookie)[level];
    return 1;
}

static enum a733_thermal_level cooling_sample(struct a733_thermal_policy *p,
    int32_t big, int32_t ddr, int32_t little, int32_t gpu, enum a733_thermal_cooling expected)
{
    struct a733_thermal_sample sample = {
        .observed_us = p->last_us + 25000, .sequence = p->sequence + 1, .valid = 31,
        .millicelsius = {big, ddr, 40000, little, gpu}
    };
    enum a733_thermal_level level = a733_thermal_policy_update(p, sample.observed_us, A733_THERMAL_SAMPLE, &sample);
    assert(a733_thermal_policy_cooling(p) == expected);
    assert((level == A733_THERMAL_THROTTLE) == (expected != A733_THERMAL_COOL_NONE));
    return level;
}

static void check_cooling(void)
{
    struct a733_thermal_policy p = {0};
    unsigned notifications[3] = {0};
    assert(a733_thermal_policy_init(&p, 0, count_levels, notifications));
    cooling_sample(&p, 90000, 40000, 40000, 40000, A733_THERMAL_COOL_STEP);
    cooling_sample(&p, 99999, 40000, 40000, 40000, A733_THERMAL_COOL_STEP);
    cooling_sample(&p, 100000, 40000, 40000, 40000, A733_THERMAL_COOL_FLOOR);
    cooling_sample(&p, 40000, 40000, 90000, 40000, A733_THERMAL_COOL_FLOOR);
    cooling_sample(&p, 40000, 40000, 88000, 40000, A733_THERMAL_COOL_FLOOR);
    cooling_sample(&p, 40000, 40000, 87999, 40000, A733_THERMAL_COOL_NONE);
    assert(notifications[A733_THERMAL_THROTTLE] == 1 && notifications[A733_THERMAL_NORMAL] == 1);
    cooling_sample(&p, 40000, 40000, 40000, 90034, A733_THERMAL_COOL_STEP);
    cooling_sample(&p, 40000, 40000, 40000, 86730, A733_THERMAL_COOL_STEP);
    cooling_sample(&p, 40000, 40000, 40000, 86671, A733_THERMAL_COOL_NONE);
    cooling_sample(&p, 40000, 40000, 40000, 100000, A733_THERMAL_COOL_FLOOR);
    cooling_sample(&p, 40000, 40000, 40000, 40000, A733_THERMAL_COOL_NONE);
    cooling_sample(&p, 40000, 85000, 40000, 40000, A733_THERMAL_COOL_FLOOR);
    cooling_sample(&p, 40000, 83000, 40000, 40000, A733_THERMAL_COOL_FLOOR);
    cooling_sample(&p, 40000, 82999, 40000, 40000, A733_THERMAL_COOL_NONE);
    assert(a733_thermal_policy_update(&p, p.last_us + 1000001, A733_THERMAL_AGAIN, NULL) == A733_THERMAL_THROTTLE);
    assert(a733_thermal_policy_cooling(&p) == A733_THERMAL_COOL_FLOOR);
    cooling_sample(&p, 40000, 40000, 90000, 40000, A733_THERMAL_COOL_FLOOR);
    cooling_sample(&p, 40000, 40000, 40000, 40000, A733_THERMAL_COOL_NONE);

    struct a733_thermal_policy lower_stop = {0};
    assert(a733_thermal_policy_init(&lower_stop, 0, count_levels, notifications));
    assert(a733_thermal_policy_cpu_limit(&lower_stop, 104000));
    cooling_sample(&lower_stop, 40000, 40000, 96999, 40000, A733_THERMAL_COOL_STEP);
    cooling_sample(&lower_stop, 40000, 40000, 97000, 40000, A733_THERMAL_COOL_FLOOR);

    struct a733_thermal_policy exercise = {0};
    assert(a733_thermal_policy_init(&exercise, 0, count_levels, notifications));
    assert(a733_thermal_policy_cpu_limit(&exercise, 70000));
    assert(!a733_thermal_policy_cpu_passive(&exercise, 70000));
    assert(!a733_thermal_policy_cpu_passive(&exercise, 2000));
    assert(!a733_thermal_policy_cpu_passive(&exercise, 90001));
    assert(a733_thermal_policy_cpu_passive(&exercise, 0));
    assert(a733_thermal_policy_cpu_passive(&exercise, 50000));
    cooling_sample(&exercise, 40000, 40000, 49999, 40000, A733_THERMAL_COOL_NONE);
    assert(!a733_thermal_policy_cpu_passive(&exercise, 52000));
    cooling_sample(&exercise, 40000, 40000, 50000, 40000, A733_THERMAL_COOL_STEP);
    cooling_sample(&exercise, 69999, 40000, 40000, 40000, A733_THERMAL_COOL_STEP);
    assert(cooling_sample(&exercise, 70000, 40000, 40000, 40000, A733_THERMAL_COOL_NONE) == A733_THERMAL_CRITICAL);
    assert(cooling_sample(&exercise, 40000, 40000, 40000, 40000, A733_THERMAL_COOL_NONE) == A733_THERMAL_CRITICAL);
}

int main(void)
{
    check_cooling();
    if (!os_quiesce_register(&thermal_quiesce)) abort();
    host_rtos_run(commands, NULL, 2, 1000000);
    return 0;
}
