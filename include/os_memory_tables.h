#ifndef SUNSTONE_OS_MEMORY_TABLES_H
#define SUNSTONE_OS_MEMORY_TABLES_H
/* A virtual address in the unmapped hole below 2 GiB. Only the kernel's EL1
 * table pages are mapped here, write-back, EL1-only and execute-never. */
#define OS_KERNEL_TABLE_ALIAS_BASE 0x79e00000
#ifndef __ASSEMBLER__
#include <stdint.h>
uint64_t *os_kernel_l1_mutable(void);
uint64_t *os_kernel_l2_mutable(void);
/* The level-2 page of level-1 slot 2 or 3 when the application image area lies in it (docs/designs/
 * application-memory-layout.md, "Application image area"): the table builder maps such a slot with 2 MiB blocks from boot
 * and aliases its page at the last two pages of the alias block. */
#define OS_KERNEL_AREA_ALIAS_INDEX(slot) (508u + (slot))
static inline uint64_t *os_kernel_area_l2_mutable(unsigned slot)
{ return (uint64_t *)(uintptr_t)(OS_KERNEL_TABLE_ALIAS_BASE + (uint64_t)OS_KERNEL_AREA_ALIAS_INDEX(slot) * 4096); }
#endif
#endif
