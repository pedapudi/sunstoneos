/* SPDX-License-Identifier: MIT */
#include "a733_gpu_vulkan_space.h"
#include "pvr_internal.h"
#include "sunstone_app.h"
#include <string.h>

struct vk_vm_record {
    struct vk_vm_record *next;
    struct umem_buf buffer;
    union {
        uint64_t pm_id;
        struct {
            struct ss_gpu_vk_map range;
            size_t pins;
        } bo;
        struct {
            void *cpu;
            struct vk_vm_record *dirty_next;
            unsigned first, end;
        } table;
    };
};

/* Host-only bookkeeping uses ledger pages independently of the GPU table
 * pages. Unmapping returns the record to this space for its next BO. */
struct vk_vm_metadata {
    struct vk_vm_metadata *next;
    struct umem_buf buffer;
    struct vk_vm_record records[];
};
static void *cpu_address(struct umem *u, uint64_t pa)
{
    return u->hooks.phys_to_virt ? u->hooks.phys_to_virt(u->hooks.ctx, pa) : (void *)(uintptr_t)pa;
}
static int status(int result)
{
    if (result == UMEM_OK) return SS_GPU_VK_OK;
    if (result == UMEM_NO_SPACE || result == UMEM_NO_META) return SS_GPU_VK_NO_MEMORY;
    return result == UMEM_HW ? SS_GPU_VK_LOST : SS_GPU_VK_REFUSED;
}
static int get_page(struct a733_vk_vm *vm, unsigned devices, struct umem_buf *out)
{
    struct umem *u = vm->space.ledger;
    const struct umem_request request = {.bytes = UMEM_PAGE, .owner = UMEM_OWNER_KERNEL,
        .policy = UMEM_WB, .device_mask = devices, .flags = UMEM_RAW};
    int r = umem_alloc(u, &request, out);
    if (r == UMEM_OK) r = umem_touch(u, out);
    if (r != UMEM_OK) vm->allocation_status = status(r);
    return r == UMEM_OK;
}
static struct vk_vm_record *record_get(struct a733_vk_vm *vm)
{
    if (!vm->available) {
        struct umem_buf b;
        if (!get_page(vm, 0, &b)) return NULL;
        struct vk_vm_metadata *p = cpu_address(vm->space.ledger, b.base);
        p->buffer = b;
        p->next = vm->metadata;
        vm->metadata = p;
        const size_t count = (b.bytes - offsetof(struct vk_vm_metadata, records)) / sizeof(*p->records);
        for (size_t i = 0; i < count; ++i) {
            p->records[i].next = vm->available;
            vm->available = &p->records[i];
        }
    }
    struct vk_vm_record *record = vm->available;
    vm->available = record->next;
    *record = (struct vk_vm_record){0};
    return record;
}
static void record_put(struct a733_vk_vm *vm, struct vk_vm_record *record)
{
    record->next = vm->available;
    vm->available = record;
}
static uint64_t table_get(void *context)
{
    struct a733_vk_vm *vm = context;
    struct vk_vm_record *r = record_get(vm);
    if (!r) return 0;
    if (!get_page(vm, UMEM_DEV_GPU, &r->buffer)) {
        record_put(vm, r);
        return 0;
    }
    r->table.cpu = cpu_address(vm->space.ledger, r->buffer.base);
    r->next = vm->tables;
    vm->tables = r;
    return r->buffer.base;
}
static void *table_cpu(void *context, uint64_t physical)
{
    struct a733_vk_vm *vm = context;
    return cpu_address(vm->space.ledger, physical);
}
static int contains(const struct vk_vm_record *r, uintptr_t cpu, size_t bytes)
{
    uintptr_t offset = cpu - (uintptr_t)r->table.cpu;
    return offset < UMEM_PAGE && bytes <= UMEM_PAGE - offset;
}
/* Track table edits in CPU memory until the whole range operation commits.
 * A single clean per changed table also avoids cleaning the same cache line
 * after every PTE. The worker serializes edits and GPU MMU flushes. */
static int dirty(void *context, void *cpu, size_t bytes)
{
    struct a733_vk_vm *vm = context;
    struct vk_vm_record *r = vm->dirty;
    if (!r || !contains(r, (uintptr_t)cpu, bytes)) {
        for (r = vm->tables; r && !contains(r, (uintptr_t)cpu, bytes); r = r->next) {}
    }
    if (!r) { vm->lost = 1; return 0; }
    const unsigned off = (unsigned)((uintptr_t)cpu - (uintptr_t)r->table.cpu);
    if (!r->table.end) {
        r->table.dirty_next = vm->dirty;
        vm->dirty = r;
        r->table.first = off;
    } else if (off < r->table.first) r->table.first = off;
    if (off + bytes > r->table.end) r->table.end = (unsigned)(off + bytes);
    return 1;
}
static int publish(struct a733_vk_vm *vm)
{
    struct umem *u = vm->space.ledger;
    while (vm->dirty) {
        struct vk_vm_record *r = vm->dirty;
        const unsigned begin = r->table.first & ~63u, end = (r->table.end + 63u) & ~63u;
        if (u->hooks.maintain(u->hooks.ctx, UMEM_OP_CLEAN, r->buffer.base + begin, end - begin)) {
            vm->lost = 1;
            return SS_GPU_VK_LOST;
        }
        vm->dirty = r->table.dirty_next;
        r->table.end = 0;
    }
    return vm->lost ? SS_GPU_VK_LOST : SS_GPU_VK_OK;
}

int a733_vk_vm_init(struct a733_vk_vm *vm, struct umem *ledger, uint16_t owner, void *fw_vm_context)
{
    if (!vm || vm->space.ledger || !ledger || !ledger->hooks.maintain || !owner ||
        owner == UMEM_OWNER_KERNEL || owner == UMEM_OWNER_MIXED || !fw_vm_context) return SS_GPU_VK_REFUSED;
    const struct pvr_gpu_vm_pages pages = {vm, table_get, table_cpu, dirty};
    if (!a733_gpu_space_init(&vm->space, ledger, owner, &pages, fw_vm_context)) {
        int result = vm->allocation_status ? vm->allocation_status : SS_GPU_VK_LOST;
        if (a733_vk_vm_reset_stopped(vm) != SS_GPU_VK_OK) return SS_GPU_VK_LOST;
        return result;
    }
    return publish(vm);
}

/* One service worker issues these handles across all of its GPU VMs. */
static uint64_t next_pm_id;
static struct vk_vm_record **pm_slot(struct a733_vk_vm *vm, uint64_t id)
{
    struct vk_vm_record **link = &vm->pm_objects;
    while (*link && (*link)->pm_id != id) link = &(*link)->next;
    return link;
}
int a733_vk_vm_pm_create(struct a733_vk_vm *vm, uint64_t bytes, uint64_t *id)
{
    if (vm && vm->lost) return SS_GPU_VK_LOST;
    if (!vm || !vm->space.ledger || !id || !bytes || bytes % UMEM_PAGE || bytes >= (UINT64_C(1)<<36))
        return SS_GPU_VK_REFUSED;
    *id = 0;
    struct vk_vm_record *r = vm->pm_preparing;
    if (r) {
        if (r->buffer.bytes != bytes) return SS_GPU_VK_REFUSED;
    } else {
        if (next_pm_id == UINT64_MAX) return SS_GPU_VK_NO_MEMORY;
        vm->allocation_status = SS_GPU_VK_OK;
        r = record_get(vm);
        if (!r) return vm->allocation_status;
        const struct umem_request req = {.bytes=bytes, .owner=UMEM_OWNER_KERNEL, .policy=UMEM_NC,
            .device_mask=UMEM_DEV_GPU, .phys_max=UINT64_C(1)<<36, .access=SS_ACCESS_GPU_READ|SS_ACCESS_GPU_WRITE};
        int rc = umem_alloc(vm->space.ledger, &req, &r->buffer);
        if (rc != UMEM_OK) { record_put(vm,r); return status(rc); }
        r->next = vm->pm_objects;
        vm->pm_objects = vm->pm_preparing = r;
    }
    const int ready = umem_prepare_step(vm->space.ledger, &r->buffer, 65536);
    if (ready < 0) { vm->lost = 1; return SS_GPU_VK_LOST; }
    if (!ready) return SS_GPU_VK_PENDING;
    vm->pm_preparing = NULL;
    *id = r->pm_id = ++next_pm_id;
    return SS_GPU_VK_OK;
}
int a733_vk_vm_pm_drop(struct a733_vk_vm *vm, uint64_t id)
{
    if (vm && vm->lost) return SS_GPU_VK_LOST;
    if (!vm || !id || !vm->space.ledger) return SS_GPU_VK_REFUSED;
    struct vk_vm_record **link = pm_slot(vm,id), *r = *link;
    if (!r) return SS_GPU_VK_REFUSED;
    const int rc = umem_free(vm->space.ledger, &r->buffer);
    if (rc != UMEM_OK) return status(rc);
    *link = r->next;
    record_put(vm,r);
    return SS_GPU_VK_OK;
}

int a733_vk_vm_map(struct a733_vk_vm *vm, const struct ss_gpu_vk_map *m)
{
    if (vm && vm->lost) return SS_GPU_VK_LOST;
    if (!vm || !vm->space.ledger || vm->unmapping || !m || !m->bytes ||
        (!m->block || (m->offset | m->bytes | m->va) % UMEM_PAGE) ||
        (m->flags & ~(SS_GPU_VK_BYPASS_CACHE | SS_GPU_VK_PM_PROTECT)) ||
        m->va >= (UINT64_C(1) << 40) || m->bytes > (UINT64_C(1) << 40) - m->va) return SS_GPU_VK_REFUSED;
    struct umem *u = vm->space.ledger;
    struct umem_buf b;
    const int pm = !!(m->flags & SS_GPU_VK_PM_PROTECT);
    if (pm) {
        struct vk_vm_record *private = *pm_slot(vm, m->block);
        if (!private) return SS_GPU_VK_REFUSED;
        b = private->buffer;
    } else {
        struct umem_extent e;
        int state;
        const unsigned rw = SS_ACCESS_READ | SS_ACCESS_WRITE | SS_ACCESS_GPU_READ | SS_ACCESS_GPU_WRITE;
        if (umem_lookup(u, m->block, &b) || umem_describe(u, &b, &e, &state) || state != UMEM_CPU ||
            e.owner != vm->space.owner || e.policy != UMEM_NC || (e.access & rw) != rw) return SS_GPU_VK_REFUSED;
        b.bytes = e.bytes;
    }
    if (m->offset > b.bytes || m->bytes > b.bytes - m->offset) return SS_GPU_VK_REFUSED;
    const uint64_t pa = b.base + m->offset;
    if (!pvr_phys_page36_valid(pa) || m->bytes > (UINT64_C(1) << 36) - pa) return SS_GPU_VK_REFUSED;
    for (struct vk_vm_record *p = vm->maps; p; p = p->next) {
        const struct ss_gpu_vk_map *other = &p->bo.range;
        if (a733_extents_intersect(m->va, m->bytes, other->va, other->bytes) ||
            (p->buffer.base == b.base && other->flags != m->flags &&
             a733_extents_intersect(m->offset, m->bytes, other->offset, other->bytes))) return SS_GPU_VK_REFUSED;
    }

    vm->allocation_status = SS_GPU_VK_OK;
    struct vk_vm_record *r = record_get(vm);
    if (!r) return vm->allocation_status;
    /* Mesa pvr_drm_bo.c:166-179, drm/imagination pvr_mmu.c:2602-2604. */
    const unsigned flags = (m->flags & SS_GPU_VK_BYPASS_CACHE ? PVR_GPU_VM_SLC_BYPASS : 0) |
                           (m->flags & SS_GPU_VK_PM_PROTECT ? PVR_GPU_VM_FW_PROTECT : 0);
    int result = pm ? a733_gpu_space_map_pm(&vm->space, &b, m->offset, m->bytes, m->va, flags) :
                      a733_gpu_space_map(&vm->space, &b, m->offset, m->bytes, m->va, 12, flags);
    if (result == UMEM_OK) {
        r->bo.range = *m;
        r->buffer = b;
        r->next = vm->maps;
        vm->maps = r;
    } else record_put(vm, r);
    /* A failed table allocation can still have installed empty tables.
     * On any uncertain publication the buffer record and all table backing
     * stay owned until reset_stopped. */
    if (publish(vm) == SS_GPU_VK_LOST) return SS_GPU_VK_LOST;
    return vm->allocation_status ? vm->allocation_status : status(result);
}

static struct vk_vm_record *mapping(struct a733_vk_vm *vm, uint64_t va, size_t bytes)
{
    for (struct vk_vm_record *r = vm ? vm->maps : NULL; r; r = r->next)
        if (r != vm->unmapping && bytes && va >= r->bo.range.va && bytes <= r->bo.range.bytes &&
            va - r->bo.range.va <= r->bo.range.bytes - bytes) return r;
    return NULL;
}
void *a733_vk_vm_cpu(struct a733_vk_vm *vm, uint64_t va, size_t bytes, unsigned required_flags)
{
    struct vk_vm_record *r = mapping(vm, va, bytes);
    if (!r || vm->lost || (r->bo.range.flags & required_flags) != required_flags) return NULL;
    return cpu_address(vm->space.ledger, r->buffer.base + r->bo.range.offset + (va - r->bo.range.va));
}
int a733_vk_vm_pin(struct a733_vk_vm *vm, uint64_t va, size_t bytes)
{
    struct vk_vm_record *r = mapping(vm, va, bytes);
    if (vm && vm->lost) return SS_GPU_VK_LOST;
    if (!r || r->bo.pins == SIZE_MAX) return SS_GPU_VK_REFUSED;
    ++r->bo.pins;
    return SS_GPU_VK_OK;
}
int a733_vk_vm_unpin(struct a733_vk_vm *vm, uint64_t va, size_t bytes)
{
    struct vk_vm_record *r = mapping(vm, va, bytes);
    if (vm && vm->lost) return SS_GPU_VK_LOST;
    if (!r || !r->bo.pins) return SS_GPU_VK_REFUSED;
    --r->bo.pins;
    return SS_GPU_VK_OK;
}
int a733_vk_vm_unmap_begin(struct a733_vk_vm *vm, const struct ss_gpu_vk_map *m)
{
    if (vm && vm->lost) return SS_GPU_VK_LOST;
    if (!vm || !m || vm->unmapping) return SS_GPU_VK_REFUSED;
    struct vk_vm_record *r = mapping(vm, m->va, m->bytes);
    if (!r || r->bo.pins || r->bo.range.va != m->va || r->bo.range.bytes != m->bytes) return SS_GPU_VK_REFUSED;
    vm->unmapping = r;
    if (a733_gpu_space_unmap_begin(&vm->space, m->va, m->bytes)) {
        vm->lost = 1;
        return SS_GPU_VK_LOST;
    }
    return publish(vm);
}
int a733_vk_vm_unmap_end(struct a733_vk_vm *vm)
{
    if (vm && vm->lost) return SS_GPU_VK_LOST;
    if (!vm || !vm->unmapping) return SS_GPU_VK_REFUSED;
    struct vk_vm_record *r = vm->unmapping;
    a733_gpu_space_flushed(&vm->space);
    if (a733_gpu_space_unmap_end(&vm->space, &r->buffer, r->bo.range.va)) {
        vm->lost = 1;
        return SS_GPU_VK_LOST;
    }
    struct vk_vm_record **at = &vm->maps;
    while (*at != r) at = &(*at)->next;
    *at = r->next;
    record_put(vm, r);
    vm->unmapping = NULL;
    return SS_GPU_VK_OK;
}

int a733_vk_vm_reset_stopped(struct a733_vk_vm *vm)
{
    if (!vm || !vm->space.ledger) return SS_GPU_VK_REFUSED;
    struct umem *u = vm->space.ledger;
    vm->lost = 1;
    a733_gpu_space_flushed(&vm->space);
    while (vm->maps) {
        struct vk_vm_record *r = vm->maps;
        if (a733_gpu_space_unmap_end(&vm->space, &r->buffer, r->bo.range.va)) return SS_GPU_VK_LOST;
        vm->maps = r->next;
    }
    while (vm->pm_objects) {
        struct vk_vm_record *r = vm->pm_objects;
        if (umem_free(u, &r->buffer)) return SS_GPU_VK_LOST;
        vm->pm_objects = r->next;
    }
    while (vm->tables) {
        struct vk_vm_record *r = vm->tables;
        if (umem_free(u, &r->buffer)) return SS_GPU_VK_LOST;
        vm->tables = r->next;
    }
    while (vm->metadata) {
        struct vk_vm_metadata *p = vm->metadata, *next = p->next;
        struct umem_buf b = p->buffer;
        if (umem_free(u, &b)) return SS_GPU_VK_LOST;
        vm->metadata = next;
    }
    *vm = (struct a733_vk_vm){0};
    return SS_GPU_VK_OK;
}
int a733_vk_vm_finish(struct a733_vk_vm *vm)
{
    if (vm && vm->lost) return SS_GPU_VK_LOST;
    if (!vm || vm->maps || vm->pm_objects) return SS_GPU_VK_REFUSED;
    return a733_vk_vm_reset_stopped(vm);
}
