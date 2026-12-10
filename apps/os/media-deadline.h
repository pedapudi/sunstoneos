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
    if (session_end <= OS_CPU_RETURN_RESERVE_US) return 0;
    uint64_t cutoff = session_end - OS_CPU_RETURN_RESERVE_US;
    return deadline < cutoff ? deadline : cutoff;
}
#endif
