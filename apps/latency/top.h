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
void latency_top_capture_irqs(void);
#else
_Static_assert(sizeof(struct latency_top_report) == 128, "top session trailer");
#endif
void latency_top_init(const struct ss_grant *grant, struct latency_top_report *report);
int latency_top_enabled(void);
void latency_top_run(void);
void latency_top_stop(void);
#endif
