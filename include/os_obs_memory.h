#ifndef SUNSTONE_OS_OBS_MEMORY_H
#define SUNSTONE_OS_OBS_MEMORY_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Unrelated EL0 tasks register, read and retire these objects in different
 * address spaces. The FreeRTOS heap is part of the shared OS image. Newlib's
 * heap can grow into pages belonging only to the linked application. */
#if !__STDC_HOSTED__ || defined(SS_OBS_TEST_PORT_HEAP)
#include "FreeRTOS.h"
static inline void *os_obs_alloc(size_t bytes) { return pvPortMalloc(bytes); }
static inline void os_obs_free(void *p) { vPortFree(p); }
static inline void *os_obs_calloc(size_t count, size_t bytes)
{
    if (!bytes || count > SIZE_MAX / bytes) return NULL;
    size_t total = count * bytes;
    void *p = os_obs_alloc(total);
    if (p) memset(p, 0, total);
    return p;
}
#else
#include <stdlib.h>
static inline void *os_obs_alloc(size_t bytes) { return malloc(bytes); }
static inline void os_obs_free(void *p) { free(p); }
static inline void *os_obs_calloc(size_t count, size_t bytes) { return calloc(count, bytes); }
#endif
#endif
