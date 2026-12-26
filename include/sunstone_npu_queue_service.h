#ifndef SUNSTONE_APP_NPU_QUEUE_SERVICE_H
#define SUNSTONE_APP_NPU_QUEUE_SERVICE_H
#include "sunstone_npu_queue.h"
#include <stdatomic.h>
/* start returns this only before issuing work. The active ring keeps the
 * descriptor and its buffer leases until the owner retries progress. */
enum { SS_NPU_QUEUE_DEFER = 2, SS_NPU_QUEUE_MORE = 3 };
/* Fixed trusted backend; descriptors contain handle IDs, never callbacks or
 * addresses. open/close run in the privileged owner task. start/finish run
 * masked on the route core in the doorbell, completion IRQ or owner retry. */
struct ss_npu_queue_backend {
    uintptr_t (*identity)(void *);
    int (*on_core)(void *);
    void (*request)(void *);
    int (*open)(void *, unsigned);
    int (*close)(void *);
    int (*start)(void *, unsigned, uint64_t);
    int (*finish)(void *);
    /* The producer issues all cache ranges for a group, then completes
     * them once before changing ownership. Empty transfers call neither. */
    void (*cache)(void *, uintptr_t, size_t);
    void (*cache_complete)(void *);
    int (*doorbell)(void *);
    void (*notify)(void *, uintptr_t, int);
    int (*wait)(void *, uint64_t until_us);
    /* Optional, in the privileged owner task while the ring is ready and before its first submit: join the listed resident
     * handles (one-based) into the next handle. The list is in the ring's tables, which the application can write: copy it
     * before checking it. 1 registered, 0 refused with nothing changed, -1 retained. Without it every registration is refused. */
    int (*sequence)(void *, const ss_npu_handle *, size_t);
    /* Remote task wake must bypass the interrupt core's masked dispatch. */
    void (*wake)(uintptr_t producer);
};
struct ss_npu_cache_span { uintptr_t cpu; size_t bytes; };
struct ss_npu_dirty_range { size_t first, end; };
/* The tables of one queue, in memory the OS gives it (ss_npu_queue_service_tables): sized by the handles, the tensors of
 * all of them and the links the application may ask for. A handle's tensors, dirty ranges and aliases are carved from the
 * tables as ss_npu_queue_service_handle adds it. */
struct ss_npu_queue_alias { unsigned handle, output; };
struct ss_npu_queue_handle {
    struct ss_npu_tensor *input, *output;
    unsigned inputs, outputs;
    struct ss_npu_dirty_range *dirty[2];
    struct ss_npu_cache_span read, write;
    unsigned group, next;
    /* One-based producer handle for an aliased input; zero for own read. */
    struct ss_npu_queue_alias *alias;
};
/* Each group shares a DMA lease. first and next are one-based handles in
 * ascending order. Zero ends the list. */
struct ss_npu_queue_group { unsigned first, device_owned; uint64_t last_use; enum ss_accel_priority priority; };
struct ss_npu_queue_entry {
    unsigned handle;
    int result; /* Written only on retirement, even when publication reuses this slot. */
    uint64_t after, timeout, not_after_us;
};
struct ss_npu_lane {
    struct ss_npu_queue_entry *entry;
    unsigned depth;
    atomic_uint_fast64_t published, completed, released, waiter;
};
struct ss_npu_queue {
    struct ss_npu_queue_backend backend;
    void *context;
    uintptr_t producer;
    unsigned depth, handles, edges_admitted;
    unsigned sequences;                      /* the joined sequences the application asked for at open */
    /* Edges the application asked for at open (ss_npu_queue_open_linked); the backend copies and checks them. */
    size_t requested_links;
    struct ss_npu_queue_edge *requested;
    size_t requested_capacity;               /* the links the declaration allows */
    /* A joined sequence being registered (ss_npu_queue_register_sequence): its parts, copied once from the application's list
     * into the tables (handle_capacity entries), and the state of the registration: 0 none, 1 asked, 2 registered, 3 refused. */
    ss_npu_handle *sequence_parts;
    size_t sequence_count;
    atomic_uint registration;
    atomic_uint state, active, inbox;
    struct ss_npu_lane lane[3];
    struct ss_npu_lane *consuming;
    struct ss_npu_queue_handle *handle;      /* handle_capacity entries, in the tables */
    struct ss_npu_queue_group *group;
    unsigned handle_capacity, tensor_capacity, tensors_used;
    uint8_t *tables, *at; size_t table_bytes; /* the tables and the cursor of the next carve */
    struct ss_npu_queue_entry *entry;        /* entry_capacity entries, in the tables: one for each job declared in flight */
    unsigned entry_capacity;
    /* Completions whose event came before all NPU units were idle: how many, the counter ticks waited in all and at most, and
     * the idle-word bits seen busy. EL1 only adds to these; the application may clear them while no job is in flight. */
    struct ss_npu_queue_idle_wait { uint64_t waits, ticks, max_ticks; uint32_t busy_bits, reserved; } idle_wait;
    /* In an image built with SUNSTONE_NPU_TRAFFIC_COUNTERS: the jobs measured from doorbell to completion and their NPU bus
     * reads and writes (units of 8 bytes), cycles and idle cycles in all (struct npu_runtime_queue, traffic). EL1 only adds
     * to these; the application may clear them while no job is in flight. */
    struct ss_npu_queue_traffic { uint64_t jobs, read8, write8, cycles, idle_cycles; } traffic;
    /* In an image built with SUNSTONE_NPU_OP_TIMING: the application asks that the jobs of slot slot_plus_one - 1 run the graph's
     * first operations operations only (0, or the graph's count or more: all of them). At the start of each job of that slot
     * EL1 writes the graph's operation count and the command bytes the job runs when it was cut (0 when it was not). */
    struct ss_npu_queue_cut { uint32_t slot_plus_one, operations, slot_operations, cut_bytes; } cut;
    /* In an image built with SUNSTONE_NPU_WAKE_TIMING: the virtual counter (CNTVCT, 24 MHz) at the entry of the NPU interrupt
     * handler whose completion last notified the waiting producer (irq, which EL1 writes), and at the return of the producer's
     * blocking wait after a notification that completed its fence (resumed, which ss_npu_queue_wait writes; the wait zeroes it
     * on entry, so it stays zero when the fence was complete without blocking). These are the GPU's definitions
     * (gpu_queue_last_irq_counter and gpu_queue_last_wake_counter), on the same counter. */
    struct ss_npu_queue_wake { uint64_t irq, resumed; } wake;
    /* In an image built with SUNSTONE_ACCEL_PLL_WATCH: PLL_NPU's control word (CCU 0x2a0) read before and after every
     * PLL_GPU0 write and at the first NPU completion after one. reference is the first word read with the ring open, diff
     * the OR of every later word XOR reference, last the latest word, unlocked the reads with LOCK (bit 28) clear. writes
     * counts PLL_GPU0 writes seen with the ring open, in_flight those made while a job was in flight, completions the reads
     * at completion. first_site is 1 (before a write), 2 (after it) or 3 (at a completion) for the first read that differs
     * from reference or is unlocked, with that word in first_word; 0 when none has. EL1 only writes these. */
    struct ss_npu_queue_pll_watch {
        uint32_t reference, diff, last, unlocked;
        uint64_t writes, in_flight, completions;
        uint32_t first_site, first_word;
    } pll;
};
/* Every tensor has one dirty range. Reserve an alias for each because the
 * input count is unknown until admission. Only the sequence part IDs need
 * padding to keep the next table eight-byte aligned. */
static inline size_t ss_npu_queue_tables_bytes(unsigned handles, size_t tensors, size_t links, unsigned depth)
{
    const size_t parts = ((size_t)handles * sizeof(ss_npu_handle) + 7u) & ~(size_t)7;
    return parts + (size_t)handles * (sizeof(struct ss_npu_queue_handle) + sizeof(struct ss_npu_queue_group)) +
           tensors * (sizeof(struct ss_npu_tensor) + sizeof(struct ss_npu_dirty_range) + sizeof(struct ss_npu_queue_alias)) +
           links * sizeof(struct ss_npu_queue_edge) + (size_t)depth * sizeof(struct ss_npu_queue_entry);
}
/* What the runtime reserves for the queue of handles handles (its slots and its joined sequences) holding tensors tensors in
 * all, with image_links edges in the image's constant table and links more the application may ask for. The ring's tables,
 * which EL0 writes by design, come from the pool (ss_npu_queue_tables_bytes). The adapter's edge table (image + requested),
 * the private copy of the requested edges, one hardware command record for each handle (at most 64 bytes: apps/os/npu-queue.c
 * checks it) and the private copy of a sequence's parts (a word for each handle) are trusted by EL1 and come from the metadata
 * allocator (ss_npu_queue_meta_bytes). */
static inline size_t ss_npu_queue_meta_bytes(unsigned handles, size_t image_links, size_t links)
{
    return (((image_links + links) * sizeof(struct ss_npu_queue_edge) + 63u) & ~(size_t)63) +
           ((links * sizeof(struct ss_npu_queue_edge) + 63u) & ~(size_t)63) + (size_t)handles * 64u +
           (((size_t)handles * 4u + 63u) & ~(size_t)63);
}
/* After bind, before the ring opens: take memory for handles handles of up to tensors tensors in all, links requested edges
 * and a ring of depth entries. 0, leaving the queue unchanged, when the memory is too small (the open is refused and says so)
 * or the queue is not waiting to open. */
int ss_npu_queue_service_tables(struct ss_npu_queue *, unsigned handles, size_t tensors, size_t links, unsigned depth,
                                void *memory, size_t bytes);
/* Bind once before application startup. Zero queue storage once. */
int ss_npu_queue_service_bind(struct ss_npu_queue *, const struct ss_npu_queue_backend *, void *);
/* Called only by backend.open before ready is published. Spans cover the
 * complete private DMA allocation sets (including device scratch/padding).
 * Output windows must lie inside write. Inputs lie inside read or exactly
 * alias an output admitted by service_edges. All windows are EL0 RW WB.
 * Admission proves cache stride, mapping and exclusive 64-byte ownership. */
int ss_npu_queue_service_handle(struct ss_npu_queue *,
    const struct ss_npu_tensor *, unsigned, const struct ss_npu_tensor *, unsigned,
    struct ss_npu_cache_span, struct ss_npu_cache_span);
/* Final slow admission after every handle. Undeclared/partial aliases and
 * overlapping private allocation sets are refused. Connected handles share
 * one DMA lease and last-use fence; no graph traversal occurs in the IRQ. */
int ss_npu_queue_service_edges(struct ss_npu_queue *, const struct ss_npu_queue_edge *, size_t);
int ss_npu_queue_service_step(struct ss_npu_queue *);
/* Task SVC entry or IRQ hook, serialized with local IRQ masking. completed
 * means the direct driver has already processed this one hardware completion.
 * At most one finish and one new start occur per call. MORE asks the owner
 * to continue retiring skipped jobs outside this interrupt. */
int ss_npu_queue_service_progress(struct ss_npu_queue *, int completed, int in_isr);
void ss_npu_queue_service_fail(struct ss_npu_queue *, int in_isr);
#endif
