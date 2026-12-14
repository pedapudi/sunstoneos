/* SPDX-License-Identifier: GPL-2.0-only */
/* Exercise the real sensor → policy → CPU/PMIC owner path during a bounded load. The trips are the policy's own
 * (the vendor's 90 C passive and 110 C critical, or the build's SUNSTONE_THERMAL_PERF_PASSIVE_MC): the heat runs until
 * the policy reports a CPU passive crossing or for the length that /input/heat-us gives (a soak). */
#include "FreeRTOS.h"
#include "task.h"
#include "sunstone_app.h"
#include "sunstone_task_capacity.h"
#include "result.h"
#include "../cpu-npu-concurrency/gemm.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

void thermal_perf_init(void);
void thermal_perf_main(void);

static struct thermal_trial trial = {.workers = HEAT_MASK};
const uint32_t ss_result_bytes = sizeof(struct thermal_trial);
static StaticTask_t worker_tcb[HEAT_WORKERS];
SS_LINKED_TASKS(heat, worker_tcb);
static StackType_t worker_stack[HEAT_WORKERS][1024];
static TaskHandle_t workers[HEAT_WORKERS];
static const unsigned cores[HEAT_WORKERS] = {1, 2, 3, 4, 5, 7};
static struct cpu_npu_matrix matrices[HEAT_WORKERS];
static uint64_t completed_iterations[HEAT_WORKERS];
enum heat_state { WAIT, HEAT, STOP };
static atomic_uint heat, joined, errors;

static void compute(void *arg)
{
    unsigned i = (unsigned)(uintptr_t)arg, core = cores[i], cell;
    uint64_t digest = 0, iterations = 0;
    float got, want;
    while (atomic_load_explicit(&heat, memory_order_acquire) == WAIT)
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    cpu_npu_matrix_init(&matrices[i], core);
    while (atomic_load_explicit(&heat, memory_order_acquire) == HEAT) {
        if (portGET_CORE_ID() != core || !cpu_npu_gemm(&matrices[i], core, &digest, &cell, &got, &want)) {
            atomic_fetch_or_explicit(&errors, SS_CORE(core), memory_order_release);
            break;
        }
        ++iterations;
    }
    completed_iterations[i] = iterations;
    atomic_fetch_or_explicit(&joined, SS_CORE(core), memory_order_acq_rel);
    for (;;) (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
}

void thermal_perf_init(void)
{
    if (ss_main_task(2, 8192, SS_CORE(6))) ss_fail(0xaa01);
    for (unsigned i = 0; i < HEAT_WORKERS; ++i) {
        workers[i] = ss_task_create_static_affinity_set(compute, "heat", 1024, (void *)(uintptr_t)i,
                        2, worker_stack[i], &worker_tcb[i], SS_CORE(cores[i]));
        if (!workers[i]) ss_fail_value(0xaa03, cores[i]);
    }
}

/* The CPU owner's SDK line carries its PLL and PMIC readbacks, including the DSU. */
static int number(const char *line, const char *name, uint32_t *out)
{
    const char *p = strstr(line, name);
    if (!p) return 0;
    p += strlen(name);
    char *end;
    unsigned long v = strtoul(p, &end, 10);
    if (end == p || (*end != ' ' && *end != '\n') || v > UINT32_MAX) return 0;
    *out = (uint32_t)v;
    return 1;
}

static int observe(struct trial_sample *s)
{
    struct ss_thermal_status t;
    char line[256]; /* Same full CLOCK line as the DRAM bandwidth fixture. */
    ss_thermal_status(&t);
    s->us = t.now_us;
    s->sequence = t.sequence;
    s->level = t.level;
    s->seen = t.seen;
    s->passive = t.passive;
    s->stale = t.stale;
    s->cause = t.cause;
    memcpy(s->temperature, t.millicelsius, sizeof(s->temperature));
    struct observed_point *p = &s->point;
    return ss_clock_info(line, sizeof(line)) > 0 &&
        number(line," cpu_l_mhz=",&p->little_mhz) && number(line," cpu_b_mhz=",&p->big_mhz) &&
        number(line," cpu_l_mv=",&p->little_mv) && number(line," cpu_b_mv=",&p->big_mv) &&
        number(line," transitions=",&p->transitions) && number(line," dsu_mhz=",&p->dsu_mhz);
}

static int at_point(const struct observed_point *p, int middle)
{
    return middle ? p->little_mhz==1196 && p->big_mhz==1404 && p->dsu_mhz==910 &&
                        p->little_mv==800 && p->big_mv==800 :
                    p->little_mhz==1794 && p->big_mhz==2002 && p->dsu_mhz==1274 &&
                        p->little_mv==1000 && p->big_mv==1050;
}
/* The CPU channels (CPUB 0, CPUL 3) at or past the policy's passive trip, and those clear of its hysteresis. */
static unsigned hot(const struct trial_sample *s) { return s->passive & 9u; }
static int cleared(const struct trial_sample *s, unsigned cpus) { return !(s->passive & cpus); }
static void remember(enum thermal_step step)
{
    trial.steps[step] = trial.last;
    trial.recorded |= 1u << step;
}
static void set_heat(enum heat_state state)
{
    atomic_store_explicit(&heat, state, memory_order_release);
    for (unsigned i = 0; i < HEAT_WORKERS; ++i) xTaskNotifyGive(workers[i]);
}

/* The heat's length from its input file; the application fails (0xaa04) without one. */
static uint64_t heat_us(void)
{
    uint64_t us = 0;
    int fd;
    if (ss_storage_files(1, 512) || (fd = ss_file_open(THERMAL_PERF_INPUT, SS_FILE_READ)) < 0) ss_fail(0xaa04);
    const long got = ss_file_read(fd, 0, &us, sizeof us);
    (void)ss_file_close(fd);
    if (got != (long)sizeof us || !us) ss_fail_value(0xaa04, (uint32_t)got);
    return us;
}

void thermal_perf_main(void)
{
    /* 5 s cool baseline, heat for the input's length, then cooling, join and report. */
    const uint64_t heat_length = heat_us();
    uint64_t now = ss_counter_ticks()/24, cutoff = now + 5000000;
    enum thermal_step stage = TOP_BEFORE;
    unsigned crossed = 0;
    memcpy(trial.magic, THERMAL_PERF_MAGIC, sizeof(trial.magic));
    while (stage < STEP_COUNT) {
        if (!observe(&trial.last)) { trial.status = CLOCK_LINE; break; }
        struct trial_sample *s = &trial.last;
        now = s->us;
        if (ss_stop_requested()) { trial.status = NO_BUDGET; break; }
        if (now >= cutoff) {
            trial.status = stage == TOP_BEFORE ? START_TIMEOUT : stage == PASSIVE ? SOAKED :
                           stage == MIDDLE ? HEAT_TIMEOUT : COOL_TIMEOUT;
            break;
        }
        if (atomic_load_explicit(&errors, memory_order_acquire)) { trial.status = WORK_ERROR; break; }
        int fresh = s->seen == 31 && !s->stale && !(s->cause & 6u);
        if (s->level >= 2 || (!fresh && stage != TOP_BEFORE)) { trial.status = UNAVAILABLE; break; }
        if (stage == TOP_BEFORE && fresh && !s->level && ss_clock_ready() &&
            cleared(s,9) && at_point(&s->point,0)) {
            /* The report needs a fresh row before the declared window. */
            ss_activity_begin();
            remember(stage++); cutoff = now + heat_length; set_heat(HEAT);
        } else if (stage == PASSIVE && s->level == 1 && hot(s)) {
            crossed = s->passive & 9u;
            remember(stage++);
        }
        if (stage == MIDDLE) {
            crossed |= s->passive & 9u;
            if (s->level == 1 && (s->passive & 9u) && at_point(&s->point,1)) {
                remember(stage++); set_heat(STOP); cutoff = now + COOL_US;
            }
        }
        if (stage == CLEARED && !s->level && !s->passive && cleared(s,crossed) &&
            atomic_load_explicit(&joined, memory_order_acquire) == HEAT_MASK) remember(stage++);
        if (stage == TOP_AFTER && !s->level && !s->passive && at_point(&s->point,0)) remember(stage++);
        ss_progress();
        if (stage < STEP_COUNT) vTaskDelay(pdMS_TO_TICKS(5)); /* observe faster than the 25 ms thermal owner */
    }
    if (atomic_load_explicit(&heat, memory_order_acquire) != STOP) set_heat(STOP);
    cutoff = ss_counter_ticks()/24 + 2000000;
    while ((trial.joined = atomic_load_explicit(&joined,memory_order_acquire)) != HEAT_MASK) {
        now = ss_counter_ticks()/24;
        if (now >= cutoff) { trial.status = JOIN_TIMEOUT; break; }
        ss_progress();
        vTaskDelay(1);
    }
    /* The join publishes only completed workers' counts, including on a timed-out return. */
    for (unsigned i = 0; i < HEAT_WORKERS; ++i) {
        if (trial.joined & SS_CORE(cores[i])) trial.iterations[i] = completed_iterations[i];
        if ((!trial.status || trial.status == SOAKED) && !trial.iterations[i]) trial.status = WORK_ERROR;
    }
    if ((!trial.status || trial.status == SOAKED) && atomic_load_explicit(&errors, memory_order_acquire))
        trial.status = WORK_ERROR;
    ss_activity_end(!trial.status || trial.status == SOAKED);
    ss_finish(&trial,sizeof(trial));
}
