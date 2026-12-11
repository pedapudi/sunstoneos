#ifndef SUNSTONE_MESA_SCHED_H
#define SUNSTONE_MESA_SCHED_H
#include_next <sched.h>

/* The bare-metal newlib header gates this declaration on POSIX scheduling. */
#ifdef __cplusplus
extern "C" {
#endif
int sched_yield(void);
#ifdef __cplusplus
}
#endif
#endif
