/* Joined command sequences of the resident runtime (npu_runtime.h, npu_runtime_sequence_build). The streams of resident slots
 * are copied, in execution order, into a command allocation reserved for the sequence at prepare and mapped readable by the NPU
 * like a slot's commands; a733_npu_sequence_prepare keeps each part's final flush and stall and only the last part's
 * completion event. The sequence's jobs read and write the parts' own buffers through the parts' mappings, so it adds no
 * mapping and changes no part. */
#include "npu_runtime.h"
#include "aarch64_device_memory.h"

int npu_runtime_sequence_build(struct npu_runtime *rt, unsigned index, const unsigned *slots, size_t count)
{
    if (!rt || !rt->prepared || atomic_load_explicit(&rt->service.signals->runtime_failed, memory_order_acquire) ||
        index >= rt->sequences || !slots || !count || count > rt->slots || rt->sequence[index].stream_bytes) return 0;
    /* Each part is a distinct slot that holds a loaded graph: a sequence names a resident graph at most once, which bounds its
     * parts by the declared slots. */
    for (size_t i = 0; i < count; ++i) {
        if (slots[i] >= rt->slots ||
            atomic_load_explicit(&rt->slot[slots[i]].state, memory_order_acquire) != NPU_RUNTIME_READY) return 0;
        for (size_t j = 0; j < i; ++j) if (slots[j] == slots[i]) return 0;
    }
    /* A part whose address-bearing bytes or fetch tail changed since its load is a fault of the runtime, not a refusal. */
    for (size_t i = 0; i < count; ++i) {
        struct npu_runtime_slot *s = &rt->slot[slots[i]];
        if (!npu_runtime_stream_intact(rt, s)) {
            atomic_store_explicit(&rt->service.signals->runtime_failed, 1, memory_order_release);
            return -1;
        }
        rt->sequence_parts[i] = (struct a733_npu_sequence_part){(const void *)s->command.cpu, s->stream_bytes};
    }
    struct npu_runtime_sequence *q = &rt->sequence[index];
    size_t bytes = 0;
    /* Every check precedes the first write: a refusal (a stream longer than one fetch, a part without the standard footer)
     * leaves the allocation all END pairs. */
    if (!a733_npu_sequence_prepare((void *)q->command.cpu, q->command.bytes, rt->sequence_parts, count, &bytes) ||
        bytes > UINT32_MAX) return 0;
    q->crc = npu_runtime_crc32c(UINT32_MAX, (const void *)q->command.cpu, bytes);
    /* The NPU reads the allocation from memory: clean all of it (the builder rewrote the END pairs after the stream too). */
    if (!aarch64_device_cache(AARCH64_CACHE_CLEAN, q->command.cpu, q->command.bytes)) {
        atomic_store_explicit(&rt->service.signals->runtime_failed, 1, memory_order_release);
        return -1;
    }
    q->stream_bytes = (uint32_t)bytes;
    return 1;
}
