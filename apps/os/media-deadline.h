#ifndef SUNSTONE_OS_MEDIA_DEADLINE_H
#define SUNSTONE_OS_MEDIA_DEADLINE_H

#include "cpu-return.h"
#include "sunstone_app.h"

/* The deadline an application asked for, or none (UINT64_MAX) when it passed zero. A session has no time bound, so a job
 * without a deadline of its own runs until it completes or a stop (`reboot usb`, a CRITICAL reading) quiesces its owner. */
static inline uint64_t os_media_requested_deadline(uint64_t requested)
{
    return requested ? requested : UINT64_MAX;
}

/* A job's deadline, short of the session's end by the 10 ms every session bound keeps. */
static inline uint64_t os_media_return_clip(uint64_t deadline, uint64_t session_end)
{
    if (session_end <= 10000u) return 0;
    uint64_t cutoff = session_end - 10000u;
    return deadline < cutoff ? deadline : cutoff;
}

/* A manually requested close gets the same recovery interval as a supervised
 * failure. Once return starts, the supervisor supplies the shared cutoff. */
static inline uint64_t os_media_close_deadline(uint64_t now, uint64_t session_guard)
{
    uint64_t limit = os_stop_deadline_us();
    if (!limit)
        limit = now > UINT64_MAX - OS_FAILURE_RETURN_US ? UINT64_MAX : now + OS_FAILURE_RETURN_US;
    return limit < session_guard ? limit : session_guard;
}
#endif
