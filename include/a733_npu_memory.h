#ifndef SUNSTONE_A733_NPU_MEMORY_H
#define SUNSTONE_A733_NPU_MEMORY_H
#include "a733_npu_controller.h"
#include "aarch64_device_memory.h"

/* The registered buffers have no fixed count: the caller gives init a table, sized by a733_npu_memory_tables_bytes for the
 * buffers it registers, and the page-table builder's region list lives in it. */
/* READ buffers may change between jobs and are cleaned at every publication.
 * CONSTANT buffers are device-read data, such as weights and descriptors,
 * that the CPU must not write after the bootstrap publication; like tables
 * and command streams they are cleaned only by that publication. SCRATCH
 * buffers, such as a graph's intermediate pool, are device-read and -written
 * memory that the CPU neither reads nor writes after the bootstrap
 * publication, which cleans and invalidates them once; no job maintains or
 * invalidates them. */
enum a733_npu_buffer_role {
    A733_NPU_BUFFER_READ, A733_NPU_BUFFER_WRITE,
    A733_NPU_BUFFER_COMMAND, A733_NPU_BUFFER_BOOTSTRAP,
    A733_NPU_BUFFER_CONSTANT, A733_NPU_BUFFER_SCRATCH
};
enum a733_npu_memory_state {
    A733_NPU_MEMORY_EMPTY, A733_NPU_MEMORY_IDLE,
    A733_NPU_MEMORY_DEVICE, A733_NPU_MEMORY_FAULT
};
struct a733_npu_buffer {
    uintptr_t cpu;
    uint64_t physical;
    size_t bytes;
    uint32_t device;
    enum a733_npu_buffer_role role;
    /* The NPU MMU page that maps the buffer: 0 or 12 for 4 KiB, 16 for 64 KiB, 20 for 1 MiB. Its CPU and physical address, size
     * and device address are multiples of the page, and every buffer in one 16 MiB device range uses the same page. */
    unsigned page_shift;
};
struct a733_npu_memory_ops {
    int (*translate)(void *, uintptr_t, int write, struct aarch64_translation *);
    int (*cache)(void *, enum aarch64_cache_op, uintptr_t, size_t);
    void (*barrier)(void *);
};
struct a733_npu_memory {
    struct a733_npu_buffer *buffers;      /* count entries, sorted by device address, in the caller's table */
    size_t count;
    uintptr_t arena;
    size_t capacity;
    struct a733_npu_mmu_image image;
    struct a733_npu_memory_ops ops;
    void *cookie;
    struct a733_npu_command active;
    enum a733_npu_memory_state state;
    unsigned booted;
    uint8_t *groups;                      /* Parallel to buffers; 0 is shared. */
    size_t active_index;
    struct a733_npu_region *scratch_regions; /* init's list for the page-table builder */
};
/* The bytes of the table a733_npu_memory_init needs for count buffers: the sorted buffers, their groups and the builder's
 * region list. The caller supplies them (8-byte aligned); on the OS path they come from the NPU pool. */
#define A733_NPU_MEMORY_TABLES_BYTES(count) \
    (((count) * sizeof(struct a733_npu_buffer) + 7u) / 8u * 8u + ((count) + 7u) / 8u * 8u + \
     (count) * sizeof(struct a733_npu_region))
size_t a733_npu_memory_tables_bytes(size_t count);

/* Privileged, serialized memory policy; no allocation or MMIO. Zero once.
 * Caller supplies dedicated pinned RAM with stable mappings, no other CPU or
 * device aliases, and 64-byte exclusive cache ownership. translate must check
 * current EL1 read/write permission and return PA, MAIR byte, and shareability.
 * cache must complete to the point of coherency with a supported stride and
 * barriers. All callbacks must be bounded; native callbacks remain separate.
 *
 * init copies and sorts the buffers into tables (a733_npu_memory_tables_bytes; they must not overlap any buffer, the arena
 * or this object and stay private for the lifetime), checks CPU mappings, and builds
 * private 4 KiB NPU page tables. Exactly one bootstrap allocation is required.
 * CPU/PA/device bases and lengths of buffers must be 4 KiB aligned. All CPU,
 * physical, and device ranges are disjoint; SRAM VA 0x400000..0x47ffff is
 * excluded. Arena requirements match a733_npu_mmu_build. Failure leaves both
 * this object and the arena unchanged. Input metadata is not retained.
 *
 * This object, tables, command streams, and allocation identities must remain
 * private and immutable from initialization through successful controller
 * close. Payload bytes may change only when controller ownership permits it.
 * All buffers stay reserved until the controller closes. Fault retains everything;
 * only external recovery proving quiescence permits disposal of a faulted
 * instance. This policy does not validate command semantics or SRAM remaps. */
int a733_npu_memory_init(struct a733_npu_memory *, void *arena, size_t capacity,
                         uint64_t physical, const struct a733_npu_buffer *, size_t,
                         const struct a733_npu_memory_ops *, void *cookie,
                         void *tables, size_t table_bytes);
/* Look up a command by device base, returning a stable internal resource token.
 * The entire registered allocation is the readable prefetch span. */
int a733_npu_memory_command(const struct a733_npu_memory *, uint32_t device,
                            struct a733_npu_command *);
/* Optional client grouping for a service that runs several clients' commands.
 * Assign the buffer whose device base is device to group 1..255 after init and
 * before the bootstrap publication; every buffer starts in shared group 0 and
 * the bootstrap stream stays there. A job publication and its finish then
 * maintain only READ/WRITE buffers of group 0 and of the command buffer's own
 * group, so one client's completion never invalidates lines that another
 * client's CPU owner is still writing. The bootstrap publication and finish
 * keep maintaining every buffer. Refusal leaves the object unchanged. */
int a733_npu_memory_group(struct a733_npu_memory *, uint32_t device, unsigned group);
/* Controller callback adapters pass their memory object here. publish checks
 * the selected image, canonical table contents, all live CPU translations,
 * command identity, and role before any cache maintenance. The bootstrap
 * publication cleans the tables and every buffer, and clean+invalidates WRITE
 * buffers. A job publication requires an earlier successful bootstrap
 * publication and maintains only READ (clean) and WRITE (clean+invalidate)
 * buffers of the command's group and group 0; tables, commands, bootstrap
 * and CONSTANT buffers are immutable.
 * finish is legal only after the controller proves event/cancel completion
 * AND bus idle. IDLE denotes completed cache transfer, not permission to
 * bypass reap/close. Failure latches MEMORY_FAULT and ends further callbacks. */
int a733_npu_memory_publish(struct a733_npu_memory *, const struct a733_npu_mmu_image *,
                            const struct a733_npu_command *, int bootstrap);
int a733_npu_memory_finish(struct a733_npu_memory *, const struct a733_npu_command *);
#endif
