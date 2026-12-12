#ifndef SUNSTONE_NET_MEMORY_H
#define SUNSTONE_NET_MEMORY_H
#include <stddef.h>

/* Task-context allocation for radio and network state. */
void *sunstone_net_memory(size_t bytes);
void sunstone_net_memory_release(void *memory);

#endif
