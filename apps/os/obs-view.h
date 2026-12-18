#ifndef SUNSTONE_OS_OBS_VIEW_H
#define SUNSTONE_OS_OBS_VIEW_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* One reader's walk and, for a rate display, its preceding observations. A
 * successful next consumes at most one registry entry. The line belongs to
 * the view until the next call. A zero-byte line asks the caller to continue
 * its walk (e.g. a retired object or an initial sample for top). */
struct os_obs_view;
struct os_obs_scan {
    uint64_t first_ticks, last_ticks;
    size_t cpu_rows, task_rows, irq_rows;
    unsigned cpu_mask;
    uint64_t cpu0_idle_ticks, cpu0_sample_ticks;
    bool cpu0_idle_valid;
};
struct os_obs_view *os_obs_view_open(const char *command, const char *path_filter);
/* Count the socket rows and show the totals instead of the rows, for the net command. Select it before the first sample. */
void os_obs_view_summarize(struct os_obs_view *);
/* Use the single-record cursor even for a periodic command. Select it before
 * the first sample to compare inventory strategies on the same workload. */
void os_obs_view_use_cursor(struct os_obs_view *);
void os_obs_view_begin(struct os_obs_view *);
/* Supply the shell clock to evaluate published freshness deadlines. */
void os_obs_view_now(struct os_obs_view *, uint64_t now_us);
int os_obs_view_next(struct os_obs_view *, const char **line, size_t *bytes);
const struct os_obs_scan *os_obs_view_scan(const struct os_obs_view *);
void os_obs_view_close(struct os_obs_view *);
bool os_ssh_info_complete(void *ctx, const char *command, const char *prefix,
                          void (*emit)(void *, const char *), void *emit_ctx);

#endif
