#include "a733_npu_memory.h"
#include "sunstone_stack_callbacks.h"
#include "a733_range.h"
#include "a733_mapping_check.h"

#define PAGE 4096u
#define PA_LIMIT (UINT64_C(1) << 40)
#define VA_LIMIT (UINT64_C(1) << 32)

/* Write-back, inner shareable, at the expected physical address. The walk
 * keeps its own loop because translation goes through the callback cookie. */
static const struct a733_mapping_rule private_memory = {A733_MAPPING_READ_WRITE, 1,
    {{A733_MAIR_NORMAL_WB, A733_SH_INNER}}, 0, 1};
static int translated(const struct a733_npu_memory *m, uintptr_t cpu,
                       uint64_t pa, size_t bytes, int write)
{
    for (size_t offset = 0; offset < bytes; offset += PAGE) {
        struct aarch64_translation t;
        if (!SS_STACK_CALL(npu_memory_ops.translate, m->ops.translate)(m->cookie, cpu + offset, 0, &t) ||
            !a733_mapping_translation_ok(&t, pa + offset, &private_memory))
            return 0;
        if (write && (!SS_STACK_CALL(npu_memory_ops.translate, m->ops.translate)(m->cookie, cpu + offset, 1, &t) ||
            !a733_mapping_translation_ok(&t, pa + offset, &private_memory)))
            return 0;
    }
    return 1;
}
static unsigned shift_of(const struct a733_npu_buffer *b) { return b->page_shift ? b->page_shift : 12u; }
static int device_writes(const struct a733_npu_buffer *b)
{ return b->role == A733_NPU_BUFFER_WRITE || b->role == A733_NPU_BUFFER_SCRATCH; }
/* Every page of the tables and buffers at initialization and around the
 * bootstrap; around a job, only the READ and WRITE buffers that the job's
 * cache maintenance touches. The vendor maps buffers once and maintains only
 * the input and output per run (examples/vpm_run/vpm_run.c:2628, :2672-2704). */
static int live_mappings(const struct a733_npu_memory *m, int all)
{
    if (all && !translated(m, m->arena, m->image.physical, m->capacity, 1)) return 0;
    for (size_t i = 0; i < m->count; ++i) {
        const struct a733_npu_buffer *b = &m->buffers[i];
        if (!all && b->role != A733_NPU_BUFFER_READ && b->role != A733_NPU_BUFFER_WRITE) continue;
        if (!translated(m, b->cpu, b->physical, b->bytes, device_writes(b))) return 0;
    }
    return 1;
}

size_t a733_npu_memory_tables_bytes(size_t count)
{
    if (count > (SIZE_MAX - 64) / (sizeof(struct a733_npu_buffer) + sizeof(struct a733_npu_region) + 1)) return 0;
    return A733_NPU_MEMORY_TABLES_BYTES(count);
}

enum address_space { DEVICE, CPU, PHYSICAL };

static uint64_t buffer_base(const struct a733_npu_buffer *b, enum address_space space)
{
    switch (space) {
    case CPU: return b->cpu;
    case PHYSICAL: return b->physical;
    default: return b->device;
    }
}

static void sift_down(struct a733_npu_buffer *buffers, size_t count, size_t parent,
                      enum address_space space)
{
    const struct a733_npu_buffer saved = buffers[parent];
    const uint64_t base = buffer_base(&saved, space);
    while (parent < count / 2) {
        size_t child = 2 * parent + 1;
        if (child + 1 < count && buffer_base(&buffers[child], space) < buffer_base(&buffers[child + 1], space))
            ++child;
        if (base >= buffer_base(&buffers[child], space)) break;
        buffers[parent] = buffers[child];
        parent = child;
    }
    buffers[parent] = saved;
}

/* Heapsort bounds work for arbitrary input order and uses constant stack space. */
static void sort_buffers(struct a733_npu_buffer *buffers, size_t count, enum address_space space)
{
    for (size_t parent = count / 2; parent; --parent)
        sift_down(buffers, count, parent - 1, space);
    for (size_t last = count - 1; last; --last) {
        struct a733_npu_buffer saved = buffers[last];
        buffers[last] = buffers[0];
        buffers[0] = saved;
        sift_down(buffers, last, 0, space);
    }
}

/* For increasing bases, every overlap includes an adjacent pair. Subtraction
 * also works for a range whose last byte is UINTPTR_MAX. */
static int ordered_and_disjoint(const struct a733_npu_buffer *buffers, size_t count,
                                enum address_space space)
{
    uint64_t previous = buffer_base(&buffers[0], space);
    for (size_t i = 1; i < count; ++i) {
        const uint64_t base = buffer_base(&buffers[i], space);
        if (base < previous || base - previous < buffers[i - 1].bytes) return 0;
        previous = base;
    }
    return 1;
}

static int order_buffers(struct a733_npu_buffer *buffers, size_t count)
{
    sort_buffers(buffers, count, DEVICE);
    if (!ordered_and_disjoint(buffers, count, DEVICE)) return 0;
    /* The OS places its CPU, physical and device ranges in the same order.
     * Other callers can supply independent layouts in each address space. */
    if (ordered_and_disjoint(buffers, count, CPU) && ordered_and_disjoint(buffers, count, PHYSICAL))
        return 1;
    sort_buffers(buffers, count, CPU);
    if (!ordered_and_disjoint(buffers, count, CPU)) return 0;
    sort_buffers(buffers, count, PHYSICAL);
    if (!ordered_and_disjoint(buffers, count, PHYSICAL)) return 0;
    sort_buffers(buffers, count, DEVICE);
    return 1;
}

/* A refusal after the object was built on: it is zero again, as before the call. */
static int refused(struct a733_npu_memory *m)
{
    for (volatile unsigned char *zero = (volatile unsigned char *)m, *end = zero + sizeof(*m); zero != end; ++zero) *zero = 0;
    return 0;
}
int a733_npu_memory_init(struct a733_npu_memory *m, void *arena, size_t capacity,
                         uint64_t physical, const struct a733_npu_buffer *buffers,
                         size_t count, const struct a733_npu_memory_ops *ops, void *cookie,
                         void *tables, size_t table_bytes)
{
    if (!a733_span_incl_nonempty(m, sizeof(*m)) || m->state != A733_NPU_MEMORY_EMPTY ||
        !count || !a733_npu_memory_tables_bytes(count) || table_bytes < a733_npu_memory_tables_bytes(count) ||
        ((uintptr_t)tables & 7u) || !a733_span_incl_nonempty(tables, table_bytes) ||
        !a733_span_incl_nonempty(buffers, count * sizeof(*buffers)) ||
        !a733_span_incl_nonempty(ops, sizeof(*ops)) ||
        !ops->translate || !ops->cache || !ops->barrier || !a733_span_incl_nonempty(arena, capacity) ||
        ((uintptr_t)arena & (PAGE - 1)) || (physical & (PAGE - 1)) ||
        capacity < PAGE || capacity > A733_NPU_MMU_MAX_BYTES || (capacity & 63u) ||
        physical >= PA_LIMIT || capacity > PA_LIMIT - physical ||
        (physical >> 32) != ((physical + capacity - 1) >> 32)) return 0;
    size_t input_bytes = count * sizeof(*buffers);
    if (a733_extents_intersect((uintptr_t)m, sizeof(*m), (uintptr_t)arena, capacity) ||
        a733_extents_intersect((uintptr_t)m, sizeof(*m), (uintptr_t)buffers, input_bytes) ||
        a733_extents_intersect((uintptr_t)m, sizeof(*m), (uintptr_t)ops, sizeof(*ops)) ||
        a733_extents_intersect((uintptr_t)arena, capacity, (uintptr_t)buffers, input_bytes) ||
        a733_extents_intersect((uintptr_t)arena, capacity, (uintptr_t)ops, sizeof(*ops)) ||
        a733_extents_intersect((uintptr_t)tables, table_bytes, (uintptr_t)m, sizeof(*m)) ||
        a733_extents_intersect((uintptr_t)tables, table_bytes, (uintptr_t)arena, capacity) ||
        a733_extents_intersect((uintptr_t)tables, table_bytes, (uintptr_t)buffers, input_bytes) ||
        a733_extents_intersect((uintptr_t)tables, table_bytes, (uintptr_t)ops, sizeof(*ops))) return 0;

    /* A refusal leaves the memory object zero. The caller supplies backing
     * storage for the copied buffers and the page-table builder's regions. */
    struct a733_npu_memory *const next_ = m;
    for (volatile unsigned char *zero = (volatile unsigned char *)m, *end = zero + sizeof(*m); zero != end; ++zero) *zero = 0;
    for (volatile unsigned char *zero = tables, *end = zero + a733_npu_memory_tables_bytes(count); zero != end; ++zero) *zero = 0;
    next_->buffers = tables;
    next_->groups = (uint8_t *)tables + (count * sizeof(struct a733_npu_buffer) + 7u) / 8u * 8u;
    next_->scratch_regions = (struct a733_npu_region *)(next_->groups + (count + 7u) / 8u * 8u);
    struct a733_npu_region *const regions = next_->scratch_regions;
    next_->count = count; next_->arena = (uintptr_t)arena; next_->capacity = capacity;
    next_->image.physical = physical; next_->ops = *ops; next_->cookie = cookie;
    unsigned bootstraps = 0;
    for (size_t i = 0; i < count; ++i) {
        const struct a733_npu_buffer *b = &buffers[i];
        if (b->page_shift && b->page_shift != 12 && b->page_shift != 16 && b->page_shift != 20) return refused(m);
        const uint64_t page = UINT64_C(1) << shift_of(b);
        if (!a733_span_incl_nonempty((void *)b->cpu, b->bytes) || !b->device ||
            ((b->cpu | b->physical | b->bytes | b->device) & (page - 1)) ||
            (unsigned)b->role > A733_NPU_BUFFER_SCRATCH ||
            b->physical >= PA_LIMIT || b->bytes > PA_LIMIT - b->physical ||
            b->bytes > VA_LIMIT - b->device ||
            a733_extents_intersect(b->cpu, b->bytes, (uintptr_t)m, sizeof(*m)) ||
            a733_extents_intersect(b->cpu, b->bytes, (uintptr_t)arena, capacity) ||
            a733_extents_intersect(b->cpu, b->bytes, (uintptr_t)tables, table_bytes) ||
            a733_extents_intersect(b->physical, b->bytes, physical, capacity) ||
            a733_extents_intersect(b->device, b->bytes, 0x400000, 0x80000)) return refused(m);
        if (b->role == A733_NPU_BUFFER_BOOTSTRAP) ++bootstraps;
        if ((b->role == A733_NPU_BUFFER_COMMAND || b->role == A733_NPU_BUFFER_BOOTSTRAP) &&
            b->bytes < A733_NPU_MIN_COMMAND_BYTES) return refused(m);
        next_->buffers[i] = *b;
    }
    if (bootstraps != 1 || !order_buffers(next_->buffers, count) || !live_mappings(next_, 1)) return refused(m);
    for (size_t i = 0; i < count; ++i) {
        const struct a733_npu_buffer *b = &next_->buffers[i];
        regions[i] = (struct a733_npu_region){b->physical, b->bytes, b->device,
            (enum a733_npu_page_size)shift_of(b), device_writes(b)};
    }
    /* The sweep proved that the physical ranges in regions are disjoint. */
    if (!a733_npu_mmu_build_disjoint(arena, capacity, physical, regions, count, &next_->image)) return refused(m);
    next_->state = A733_NPU_MEMORY_IDLE;
    return 1;
}

static int output_private(const struct a733_npu_memory *m, const void *p, size_t n)
{
    if (!a733_span_incl_nonempty(p, n) || a733_extents_intersect((uintptr_t)p, n, (uintptr_t)m, sizeof(*m)) ||
        a733_extents_intersect((uintptr_t)p, n, m->arena, m->capacity)) return 0;
    for (size_t i = 0; i < m->count; ++i)
        if (a733_extents_intersect((uintptr_t)p, n, m->buffers[i].cpu, m->buffers[i].bytes)) return 0;
    return 1;
}
int a733_npu_memory_command(const struct a733_npu_memory *m, uint32_t device,
                            struct a733_npu_command *cmd)
{
    if (!m || m->state != A733_NPU_MEMORY_IDLE || !output_private(m, cmd, sizeof(*cmd))) return 0;
    for (size_t i = 0; i < m->count; ++i) {
        const struct a733_npu_buffer *b = &m->buffers[i];
        if (b->device != device || (b->role != A733_NPU_BUFFER_COMMAND &&
            b->role != A733_NPU_BUFFER_BOOTSTRAP)) continue;
        *cmd = (struct a733_npu_command){device, b->bytes, (void *)b};
        return 1;
    }
    return 0;
}
int a733_npu_memory_group(struct a733_npu_memory *m, uint32_t device, unsigned group)
{
    if (!m || m->state != A733_NPU_MEMORY_IDLE || m->booted || !group || group > UINT8_MAX)
        return 0;
    for (size_t i = 0; i < m->count; ++i) {
        if (m->buffers[i].device != device) continue;
        if (m->buffers[i].role == A733_NPU_BUFFER_BOOTSTRAP) return 0;
        m->groups[i] = (uint8_t)group;
        return 1;
    }
    return 0;
}
/* Job maintenance scope: shared group 0 plus the active command's group. */
static int maintained(const struct a733_npu_memory *m, size_t i, size_t command)
{
    return !m->groups[i] || m->groups[i] == m->groups[command];
}
static uint32_t word(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static int canonical(const struct a733_npu_memory *m)
{
    /* Independently inspect every hardware-visible byte, including unused
     * entries and root padding. Do not trust a hash or an image descriptor. */
    const uint8_t *arena = (const void *)m->arena;
    size_t used = PAGE, region = 0;
    unsigned tables = 0;
    for (unsigned root = 0; root < 256; ++root) {
        uint64_t first = (uint64_t)root << 24, end = first + (1u << 24);
        while (region < m->count &&
               (uint64_t)m->buffers[region].device + m->buffers[region].bytes <= first) ++region;
        if (region == m->count || m->buffers[region].device >= end) {
            if (word(arena + root * 4u) != 2) return 0;
            continue;
        }
        /* The range's page is its first buffer's (the builder refuses a range of mixed pages): the directory entry names its
         * mode and the leaf table has one entry per page of 16 MiB. */
        const unsigned shift = shift_of(&m->buffers[region]);
        const size_t entries = (size_t)1 << (24u - shift), table = entries * 4u < 64u ? 64u : entries * 4u;
        if (used > m->capacity || table > m->capacity - used ||
            word(arena + root * 4u) != ((uint32_t)(m->image.physical + used) | ((shift - 12u) / 4u) << 2 | 1u)) return 0;
        for (unsigned slot = 0; slot < entries; ++slot) {
            uint64_t va = first + ((uint64_t)slot << shift);
            while (region < m->count &&
                   (uint64_t)m->buffers[region].device + m->buffers[region].bytes <= va) ++region;
            uint32_t expected = 2;
            if (region < m->count && m->buffers[region].device <= va) {
                const struct a733_npu_buffer *b = &m->buffers[region];
                uint64_t pa = b->physical + va - b->device;
                expected = (uint32_t)pa | (uint32_t)((pa >> 32) << 4) | 3u |
                           (device_writes(b) ? 4u : 0);
            }
            if (word(arena + used + slot * 4u) != expected) return 0;
        }
        for (size_t at = entries * 4u; at < table; ++at) if (arena[used + at]) return 0;
        used += table; ++tables;
    }
    for (size_t i = 1024; i < PAGE; ++i) if (arena[i]) return 0;
    return m->image.bytes == used && m->image.tables == tables &&
        m->image.pd_entry == ((uint32_t)((m->image.physical >> 12) << 4) | 1u);
}
static int same_command(const struct a733_npu_command *a, const struct a733_npu_command *b)
{
    return a && b && a->device == b->device && a->readable_bytes == b->readable_bytes &&
           a->token == b->token;
}
static int fault(struct a733_npu_memory *m)
{
    m->state = A733_NPU_MEMORY_FAULT;
    return 0;
}
int a733_npu_memory_publish(struct a733_npu_memory *m, const struct a733_npu_mmu_image *image,
                            const struct a733_npu_command *cmd, int bootstrap)
{
    if (!m || m->state == A733_NPU_MEMORY_EMPTY || m->state == A733_NPU_MEMORY_FAULT) return 0;
    if (m->state != A733_NPU_MEMORY_IDLE || !image || !cmd ||
        (bootstrap != 0 && bootstrap != 1) || image->physical != m->image.physical ||
        image->bytes != m->image.bytes || image->pd_entry != m->image.pd_entry ||
        image->tables != m->image.tables) return fault(m);
    size_t found = m->count;
    for (size_t i = 0; i < m->count; ++i)
        if (cmd->token == &m->buffers[i]) { found = i; break; }
    if (found == m->count) return fault(m);
    const struct a733_npu_buffer *b = &m->buffers[found];
    if (b->role != (bootstrap ? A733_NPU_BUFFER_BOOTSTRAP : A733_NPU_BUFFER_COMMAND) ||
        cmd->device != b->device || cmd->readable_bytes != b->bytes ||
        (!bootstrap && !m->booted) || !live_mappings(m, bootstrap) || !canonical(m)) return fault(m);
    m->active = *cmd; m->active_index = found; m->state = A733_NPU_MEMORY_DEVICE;
    /* Validate everything before publishing any range. A partial failure
     * retains the complete session even if the controller never triggers.
     * Immutable tables, streams and CONSTANT data were cleaned by the
     * bootstrap publication; canonical() still checks the tables per job. */
    if (bootstrap && !SS_STACK_CALL(npu_memory_ops.cache, m->ops.cache)(m->cookie, AARCH64_CACHE_CLEAN, m->arena, m->image.bytes))
        return fault(m);
    for (size_t i = 0; i < m->count; ++i) {
        b = &m->buffers[i];
        if (!bootstrap && ((b->role != A733_NPU_BUFFER_READ && b->role != A733_NPU_BUFFER_WRITE) ||
                           !maintained(m, i, found)))
            continue;
        enum aarch64_cache_op op = device_writes(b) ?
            AARCH64_CACHE_CLEAN_INVALIDATE : AARCH64_CACHE_CLEAN;
        if (!SS_STACK_CALL(npu_memory_ops.cache, m->ops.cache)(m->cookie, op, b->cpu, b->bytes)) return fault(m);
    }
    SS_STACK_CALL(npu_memory_ops.barrier, m->ops.barrier)(m->cookie);
    if (bootstrap) m->booted = 1;
    return 1;
}
int a733_npu_memory_finish(struct a733_npu_memory *m, const struct a733_npu_command *cmd)
{
    if (!m || m->state == A733_NPU_MEMORY_EMPTY || m->state == A733_NPU_MEMORY_FAULT) return 0;
    if (m->state != A733_NPU_MEMORY_DEVICE || !same_command(cmd, &m->active)) return fault(m);
    const struct a733_npu_buffer *active = m->active.token;
    int bootstrap = active->role == A733_NPU_BUFFER_BOOTSTRAP;
    if (!live_mappings(m, bootstrap)) return fault(m);
    for (size_t i = 0; i < m->count; ++i) {
        const struct a733_npu_buffer *b = &m->buffers[i];
        if (b->role == A733_NPU_BUFFER_WRITE && (bootstrap || maintained(m, i, m->active_index)) &&
            !SS_STACK_CALL(npu_memory_ops.cache, m->ops.cache)(m->cookie, AARCH64_CACHE_INVALIDATE, b->cpu, b->bytes)) return fault(m);
    }
    SS_STACK_CALL(npu_memory_ops.barrier, m->ops.barrier)(m->cookie);
    m->active = (struct a733_npu_command){0}; m->state = A733_NPU_MEMORY_IDLE;
    return 1;
}
