/* The latency fixture runs the SSH shell's top scanner on its pinned CPU0
 * worker. Only the session input differs between the two reader settings. */
#include "top.h"
#include "obs-view.h"
#include "sunstone_latency.h"
#ifdef SUNSTONE_ACCOUNT_IRQ_COMPARE
#include "ss_account.h"
#endif
#include "FreeRTOS.h"
#include "task.h"
#include <stdatomic.h>
#include <string.h>

static struct latency_top_report *result;
static atomic_bool stopped;
static TickType_t period;
static unsigned cpus_seen;

void latency_top_init(const struct ss_grant *grant, struct latency_top_report *report)
{
    struct {
        uint64_t period_us;
#ifdef SUNSTONE_ACCOUNT_IRQ_COMPARE
        uint64_t original_irq_writer;
#endif
    } options;
    if (grant->region_count != 1 || grant->regions[0].bytes != sizeof(options))
        ss_fail(0xb10);
    memcpy(&options, grant->regions[0].base, sizeof(options));
    result = report;
#ifdef SUNSTONE_ACCOUNT_IRQ_COMPARE
    if (options.original_irq_writer > 1) ss_fail(0xb12);
    ss_account_benchmark_irq_mode(options.original_irq_writer != 0);
    result->magic = UINT64_C(0x5353495251415430) + options.original_irq_writer;
#else
    result->magic = UINT64_C(0x5353544f50524e31);
#endif
    result->period_us = options.period_us;
    if (result->period_us > SUNSTONE_LATENCY_RUN_US)
        ss_fail(0xb11);
    period = (result->period_us * configTICK_RATE_HZ + 999999) / 1000000;
}

int latency_top_enabled(void)
{
    return period != 0;
}

static void record_scan(const struct os_obs_scan *scan, uint64_t start, uint64_t end, uint64_t bytes)
{
    if (!result->scans) {
        result->first_start = start;
        result->cpu_rows_min = scan->cpu_rows;
        result->task_rows_min = scan->task_rows;
        result->irq_rows_min = scan->irq_rows;
    }
    result->scans++;
    result->last_start = start;
    result->last_end = end;
    result->scan_ticks += end - start;
    result->rendered_bytes += bytes;
    result->cpu_sampled_twice |= cpus_seen & scan->cpu_mask;
    cpus_seen |= scan->cpu_mask;
    if (scan->cpu_rows < result->cpu_rows_min) result->cpu_rows_min = scan->cpu_rows;
    if (scan->task_rows < result->task_rows_min) result->task_rows_min = scan->task_rows;
    if (scan->irq_rows < result->irq_rows_min) result->irq_rows_min = scan->irq_rows;
    if (scan->cpu0_idle_valid) {
        if (!result->first_idle_at) {
            result->first_idle_ticks = scan->cpu0_idle_ticks;
            result->first_idle_at = scan->cpu0_sample_ticks;
        }
        result->last_idle_ticks = scan->cpu0_idle_ticks;
        result->last_idle_at = scan->cpu0_sample_ticks;
    }
}

void latency_top_run(void)
{
    struct os_obs_view *view = os_obs_view_open("top", NULL);
    if (!view) ss_fail(0xb12);
    TickType_t next = xTaskGetTickCount();
    while (!atomic_load_explicit(&stopped, memory_order_acquire)) {
        const uint64_t start = ss_latency_now();
        uint64_t bytes = 0;
        int status;
        os_obs_view_begin(view);
        size_t n;
        const char *line;
        while ((status = os_obs_view_next(view, &line, &n)) > 0) bytes += n;
        if (status < 0) ss_fail_value(0xb13, (uint32_t)-status);
        const uint64_t end = ss_latency_now();
        if (atomic_load_explicit(&stopped, memory_order_acquire)) break;
        record_scan(os_obs_view_scan(view), start, end, bytes);

        /* Advance on the original schedule and skip any periods spent scanning.
         * Tick subtraction is safe across wrap for this fixture's run budget. */
        const TickType_t now = xTaskGetTickCount();
        next += ((now - next) / period + 1) * period;
        (void)ulTaskNotifyTake(pdTRUE, next - now);
    }
    os_obs_view_close(view);
}

void latency_top_stop(void)
{
    atomic_store_explicit(&stopped, true, memory_order_release);
}
