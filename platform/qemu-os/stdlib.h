#ifndef SUNSTONE_QEMU_STDLIB_H
#define SUNSTONE_QEMU_STDLIB_H

#include <stddef.h>

/* The storage-enable fixtures link the FAT32 writer and stop before opening
 * files. The QEMU SD provider traps unexpected reservation allocation. */
void *realloc(void *memory, size_t bytes);
void free(void *memory);

#endif
