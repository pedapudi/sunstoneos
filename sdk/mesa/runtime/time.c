/* Time calls used by Mesa's src/c11/impl/time.c and src/util/os_time.c. */
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include "FreeRTOS.h"
#include "task.h"
#include "sunstone_app.h"
#include "sunstone_deadline.h"

/* ss_counter_ticks() and ss_wait_until() share the A733 24 MHz counter. */
#define COUNTER_HZ UINT64_C(24000000)
#define NS_PER_SEC UINT64_C(1000000000)

int clock_gettime(clockid_t id, struct timespec *ts)
{
    if (!ts) { errno = EFAULT; return -1; }
    if (id != CLOCK_MONOTONIC && id != CLOCK_MONOTONIC_RAW) {
        /* GPU sessions supply elapsed time only. They have no UTC epoch. */
        errno = id == CLOCK_REALTIME ? ENOTSUP : EINVAL;
        return -1;
    }
    uint64_t ticks = ss_counter_ticks();
    ts->tv_sec = (time_t)(ticks / COUNTER_HZ);
    ts->tv_nsec = (long)((ticks % COUNTER_HZ) * NS_PER_SEC / COUNTER_HZ);
    return 0;
}

int nanosleep(const struct timespec *request, struct timespec *remaining)
{
    (void)remaining; /* SunstoneOS has no asynchronous POSIX signal delivery. */
    if (!request) { errno = EFAULT; return -1; }
    if (request->tv_sec < 0 || (unsigned long)request->tv_nsec >= NS_PER_SEC) {
        errno = EINVAL;
        return -1;
    }
    uint64_t now = ss_counter_ticks();
    const uint64_t fraction = ((uint64_t)request->tv_nsec * COUNTER_HZ + NS_PER_SEC - 1) / NS_PER_SEC;
    const uint64_t seconds = request->tv_sec;
    if (fraction > UINT64_MAX - now || seconds > (UINT64_MAX - now - fraction) / COUNTER_HZ) {
        errno = EOVERFLOW;
        return -1;
    }
    const uint64_t end = now + seconds * COUNTER_HZ + fraction;
    if (end == now) return 0;
    if (xTaskGetSchedulerState() != taskSCHEDULER_RUNNING) { errno = EAGAIN; return -1; }
    if (sunstone_deadline_registered()) {
        /* The main task's precise OS wait also publishes its supervision deadline.
         * A device completion may return early. */
        const uint64_t until_us = end / 24 + (end % 24 != 0);
        do { ss_wait_until(until_us); } while (ss_counter_ticks() < end);
    } else {
        /* Worker tasks have no reserved deadline slots. Round up a FreeRTOS
         * relative delay past the deadline even at the end of the current tick. */
        _Static_assert(COUNTER_HZ % configTICK_RATE_HZ == 0, "A733 counter ticks per scheduler tick");
        do {
            uint64_t delta = (end - now) / (COUNTER_HZ / configTICK_RATE_HZ) + 1;
            vTaskDelay(delta < portMAX_DELAY ? (TickType_t)delta : portMAX_DELAY - 1);
            now = ss_counter_ticks();
        } while (now < end);
    }
    return 0;
}

int usleep(useconds_t us)
{
    const struct timespec delay = {.tv_sec = us / 1000000, .tv_nsec = (long)(us % 1000000) * 1000};
    return nanosleep(&delay, NULL);
}

int sched_yield(void)
{
    taskYIELD();
    return 0;
}

int pthread_sigmask(int how, const sigset_t *set, sigset_t *old)
{
    /* Mesa's optional utility worker masks signals during creation on POSIX
     * hosts. Newlib on this target has no OS facility for per-task signals. */
    (void)how; (void)set; (void)old;
    return ENOTSUP;
}
