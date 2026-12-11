#ifndef SUNSTONE_OS_MEDIA_DEADLINE_H
#define SUNSTONE_OS_MEDIA_DEADLINE_H

#include "cpu-return.h"
#include "sunstone_app.h"

static inline uint64_t os_media_job_deadline(const struct ss_grant *grant, uint64_t requested)
{
    uint64_t deadline = grant->finish_by_us;
    return requested && (!deadline || requested < deadline) ? requested : deadline;
}

/* Keep the supervisor's CPU/device return interval available after a timeout. */
static inline uint64_t os_media_return_clip(uint64_t deadline, uint64_t session_end)
{
    uint64_t reserve = os_returning() ? OS_CPU_RETURN_RESERVE_US : 10000u;
    if (session_end <= reserve) return 0;
    uint64_t cutoff = session_end - reserve;
    return deadline < cutoff ? deadline : cutoff;
}

/* A manually requested close gets the same recovery interval as a supervised
 * failure. Once return starts, the supervisor supplies the shared cutoff. */
static inline uint64_t os_media_close_deadline(uint64_t now, uint64_t session_guard)
{
    uint64_t limit = os_cpu_return_deadline_us();
    if (!limit)
        limit = now > UINT64_MAX - OS_FAILURE_RETURN_US ? UINT64_MAX : now + OS_FAILURE_RETURN_US;
    return limit < session_guard ? limit : session_guard;
}
#endif
