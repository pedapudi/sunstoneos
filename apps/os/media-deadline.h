#ifndef SUNSTONE_OS_MEDIA_DEADLINE_H
#define SUNSTONE_OS_MEDIA_DEADLINE_H
/* Deadlines of the media services' jobs (G2D, the video decoder and encoder). A job is bounded by the deadline its
 * caller gives; a caller that gives none (0, or a time beyond what the counter can express) waits for the engine's
 * completion interrupt, and a stop ends that wait (each owner's wait also ends on its quiesce request). */
#include "cpu-return.h"
#include "os.h"

static inline uint64_t os_media_job_deadline(uint64_t requested)
{
    return requested && requested < OS_NO_DEADLINE_US ? requested : OS_NO_DEADLINE_US;
}

/* How long past the owner's own bound (device-owner.h os_owner_call_for) a call with this job deadline may take: until the
 * deadline when its caller gave one, and no time that can be named when it gave none (the engine's completion interrupt
 * ends it). */
static inline uint64_t os_media_job_extra_us(uint64_t deadline,uint64_t now)
{
    return deadline>=OS_NO_DEADLINE_US?UINT64_MAX:deadline>now?deadline-now:0;
}
/* A close: within the stop's bound once a stop runs; otherwise the interval a failure's recovery is given
 * (OS_FAILURE_RETURN_US, apps/os/cpu-return.h). */
static inline uint64_t os_media_close_deadline(uint64_t now)
{
    const uint64_t limit = os_stop_deadline_us();
    if (limit) return limit;
    return now > UINT64_MAX - OS_FAILURE_RETURN_US ? UINT64_MAX : now + OS_FAILURE_RETURN_US;
}
#endif
