#ifndef SUNSTONE_RELAXED_MEMORY_H
#define SUNSTONE_RELAXED_MEMORY_H
/* Force-included (-include) into the units that cmake/codegen-align.cmake lists as relaxed. Their calls to the memory routines
 * link runtime/memory_unaligned.c, which reads and writes with unaligned 8-byte accesses. The strict runtime/memory.c and
 * runtime/memmove.c stay for the code that runs with the MMU off or touches Device memory. A call the compiler makes by
 * itself (the copy of a large structure, say) names memcpy and links the strict routine, which is correct and slower.
 *
 * A copy of a constant size up to 64 bytes, or a fill up to 32, is the compiler's own. The units build with -fno-builtin, so
 * a plain memcpy is always a call, and the idiom for an unaligned load (memcpy(&word, p, 8)) cost a call each: TCP's fused
 * checksum and copy made four calls per 16 bytes. Inlined, such a copy is a load and a store; on the board the checksum and
 * copy of a 1,448-byte segment fell from 2.95 to 0.80 us and the parse of a receive aggregate from 29 to 13 us (profile
 * runs 1796900355297467133-0802358b and 1796900731975304885-d143524d). Above 64 and 32 bytes checks/memory-unaligned.py
 * requires the routines to store in address order, which an inline expansion does not promise, so those stay calls. */
#include <stddef.h>
#ifdef __cplusplus
/* A C++ unit names the routines through the library's declarations (std::memcpy is ::memcpy, and <cstring> undefines a macro
 * of that name), so the symbols are redirected instead: every call in the unit binds to the unaligned routines. There is no
 * inline expansion of a small constant copy as in C; C++ units build with -fno-builtin too and had none. */
extern "C" {
void *memcpy(void *__restrict dest, const void *__restrict src, size_t count) __asm__("ss_memcpy_unaligned");
void *memmove(void *dest, const void *src, size_t count) __asm__("ss_memmove_unaligned");
void *memset(void *dest, int value, size_t count) __asm__("ss_memset_unaligned");
}
#else
void *ss_memcpy_unaligned(void *restrict dest, const void *restrict src, size_t count);
void *ss_memmove_unaligned(void *dest, const void *src, size_t count);
void *ss_memset_unaligned(void *dest, int value, size_t count);
/* Inline functions, not function-like macros, so that a unit's own declaration of memcpy (string.h, or a port header's)
 * still reads as one: it redeclares the inline function, which keeps its internal linkage. The size test is decided
 * after inlining, where a constant count is known. */
#define SS_MEMORY_INLINE_BYTES 64u
#define SS_MEMORY_INLINE_FILL_BYTES 32u
static inline __attribute__((always_inline)) void *ss_memcpy_relaxed(void *restrict dest, const void *restrict src, size_t count)
{
    if (__builtin_constant_p(count) && count <= SS_MEMORY_INLINE_BYTES) return __builtin_memcpy(dest, src, count);
    return ss_memcpy_unaligned(dest, src, count);
}
static inline __attribute__((always_inline)) void *ss_memmove_relaxed(void *dest, const void *src, size_t count)
{
    if (__builtin_constant_p(count) && count <= SS_MEMORY_INLINE_BYTES) return __builtin_memmove(dest, src, count);
    return ss_memmove_unaligned(dest, src, count);
}
static inline __attribute__((always_inline)) void *ss_memset_relaxed(void *dest, int value, size_t count)
{
    if (__builtin_constant_p(count) && count <= SS_MEMORY_INLINE_FILL_BYTES) return __builtin_memset(dest, value, count);
    return ss_memset_unaligned(dest, value, count);
}
#define memcpy ss_memcpy_relaxed
#define memmove ss_memmove_relaxed
#define memset ss_memset_relaxed
#endif
#endif
