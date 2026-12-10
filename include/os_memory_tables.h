#ifndef SUNSTONE_OS_MEMORY_TABLES_H
#define SUNSTONE_OS_MEMORY_TABLES_H
#include "a733_cpu_continue.h"
/* A virtual address in the hole below 2 GiB. The lower entries of this
 * level-3 table alias page tables. The EL1 stacks lie below the last two aliases. */
#define OS_KERNEL_TABLE_ALIAS_BASE 0x79e00000
#define OS_KERNEL_TABLE_ALIAS_BYTES 0x200000
#define OS_KERNEL_AREA_ALIAS_COUNT 2
#define OS_EL1_STACK_PAGE 4096
#define OS_EL1_STACK_CORES 8
#define OS_EL1_STACK_STRIDE (OS_EL1_STACK_PAGE + A733_CONTINUE_STACK_BYTES)
#define OS_EL1_STACK_BASE (OS_KERNEL_TABLE_ALIAS_BASE + OS_KERNEL_TABLE_ALIAS_BYTES - \
                          OS_KERNEL_AREA_ALIAS_COUNT * OS_EL1_STACK_PAGE - OS_EL1_STACK_CORES * OS_EL1_STACK_STRIDE)
                          OS_EL1_STACK_CORES * OS_EL1_STACK_STRIDE)
#define OS_EL1_STACK_WATERMARK 0xa733e11ed15c0ffe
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
#ifdef SUNSTONE_A733_OS_STACK_WATERMARK
/* Read at EL1 after the core has entered the scheduler. Returns the span
 * above the lowest changed word, or UINT32_MAX for an invalid core index. */
uint32_t os_el1_stack_used_bytes(unsigned core);
#endif
#endif
#endif
