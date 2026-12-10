/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_PERCPU_H
#define SUNSTONE_PERCPU_H

#ifdef SS_PERCPU_SHIFT
#define SS_CPU_SHIFT(fallback) SS_PERCPU_SHIFT
#define SS_CPU_ALIGN(fallback)
#else
#define SS_CPU_SHIFT(fallback) fallback
#define SS_CPU_ALIGN(fallback) _Alignas(fallback)
#endif

#ifndef __ASSEMBLER__
#ifdef SS_PERCPU_SHIFT
#include <stdint.h>

/* Each declaration contributes one zero-initialized object to each CPU.
 * The linker orders contributions by group and name within every block.
 * Use integer address arithmetic between the separately linked objects. */
#define SS_CPU_OBJECT(storage, type, name, cpu, group, member) \
    storage type member[1] __attribute__((used, section(".percpu." #cpu "." #group "." #name)))
#define SS_CPU_DEFINE(storage, type, name, count, group) \
    _Static_assert((count) == 8, "the A733 image links eight CPU blocks"); \
    SS_CPU_OBJECT(storage, type, name, 0, group, name); \
    SS_CPU_OBJECT(storage, type, name, 1, group, name##__cpu1); \
    SS_CPU_OBJECT(storage, type, name, 2, group, name##__cpu2); \
    SS_CPU_OBJECT(storage, type, name, 3, group, name##__cpu3); \
    SS_CPU_OBJECT(storage, type, name, 4, group, name##__cpu4); \
    SS_CPU_OBJECT(storage, type, name, 5, group, name##__cpu5); \
    SS_CPU_OBJECT(storage, type, name, 6, group, name##__cpu6); \
    SS_CPU_OBJECT(storage, type, name, 7, group, name##__cpu7)
#define SS_CPU_AT(name, cpu) \
    (*(__typeof__(&(name)[0]))((uintptr_t)&(name)[0] + ((uintptr_t)(cpu) << SS_PERCPU_SHIFT)))
#else
#define SS_CPU_DEFINE(storage, type, name, count, group) storage type name[count]
#define SS_CPU_AT(name, cpu) ((name)[(cpu)])
#endif
#endif
#endif
