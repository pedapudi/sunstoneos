#ifndef SUNSTONE_A733_NPU_SEQUENCE_H
#define SUNSTONE_A733_NPU_SEQUENCE_H
#include <stddef.h>
#include <stdint.h>
/* Loader-only preparation of a resident sequence. Each part is an already
 * admitted native command stream with the standard flush/stall, event-zero
 * and END footer. Buffers, descriptors and mappings referenced by every part
 * remain resident for the sequence's lifetime. This is not a command validator
 * or a dependency planner; callers choose compatible buffer dependencies.
 *
 * Preserve each part's final device flush/stall, omit its CPU event/END and
 * append the next part. Rebase each part's links in its copy and add links
 * between parts when the next part would exceed the current fetch. Only the
 * final part emits completion. Sources must stay immutable and disjoint from
 * destination and result. The destination's CPU and device addresses are
 * 64-byte aligned. Its unused words are filled with END pairs. Refusal
 * leaves the destination and result unchanged. */
struct a733_npu_sequence_part { const void *cpu; size_t bytes; uint32_t device; };
int a733_npu_sequence_prepare(void *destination, uint32_t device, size_t capacity,
    const struct a733_npu_sequence_part *, size_t count, size_t *stream_bytes);
#endif
