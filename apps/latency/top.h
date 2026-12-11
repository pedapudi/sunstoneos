#ifndef LATENCY_TOP_H
#define LATENCY_TOP_H

#include "sunstone_app.h"

struct latency_top_report {
    uint64_t magic, period_us, scans;
    uint64_t first_start, last_start, last_end, scan_ticks, rendered_bytes;
    uint64_t cpu_rows_min, task_rows_min, irq_rows_min, cpu_sampled_twice;
    uint64_t first_idle_ticks, last_idle_ticks, first_idle_at, last_idle_at;
#ifdef SUNSTONE_ACCOUNT_IRQ_COMPARE
    uint64_t count[8], outer_ticks[8];
#endif
};
#ifdef SUNSTONE_ACCOUNT_IRQ_COMPARE
_Static_assert(sizeof(struct latency_top_report) == 256, "IRQ comparison trailer");
#else
_Static_assert(sizeof(struct latency_top_report) == 128, "top session trailer");
#endif

struct latency_idle_sample { uint64_t at, idle, timer_irqs; };
#endif
