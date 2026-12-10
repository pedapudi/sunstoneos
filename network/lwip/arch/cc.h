/* lwIP's compiler and platform definitions for the SunstoneOS network task. */
#ifndef SUNSTONE_LWIP_ARCH_CC_H
#define SUNSTONE_LWIP_ARCH_CC_H

#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* lwIP takes a missing SSIZE_MAX to mean the C library has no ssize_t and defines its own (lwip/arch.h). newlib, the
 * OS image's library, defines ssize_t in <sys/types.h> without SSIZE_MAX; its ssize_t is long. */
#ifndef SSIZE_MAX
#define SSIZE_MAX LONG_MAX
#define LWIP_NO_UNISTD_H 1
#endif

void net_lwip_assert(const char *message, const char *file, int line);
void *net_lwip_malloc(size_t size);
void *net_lwip_calloc(size_t count, size_t size);
void net_lwip_free(void *p);

#define LWIP_PLATFORM_DIAG(x) do { } while (0)
#define LWIP_PLATFORM_ASSERT(x) net_lwip_assert((x), __FILE__, __LINE__)
#define LWIP_RAND() ((u32_t)net_lwip_random())
uint32_t net_lwip_random(void);

#endif
