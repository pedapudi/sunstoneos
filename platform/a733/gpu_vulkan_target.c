/* SPDX-License-Identifier: MIT */
#include "a733_gpu_vulkan_target.h"
#include "a733_gpu_vulkan_space.h"
#include "pvr_fw_state.h"
#include "pvr_gpu_service.h"
#include "pvr_render_context.h"
#include "pvr_render_target.h"
#include "pvr_replay.h"
#include "pvr_internal.h"
#include <stdatomic.h>
#include <string.h>

enum { PAGE = 4096, RING = 2048 };
enum { IDLE, INITIAL_PAGES, CLEANUP, PUBLISH, FLUSH, FAILED };
struct fw_target {
    _Alignas(64) unsigned char context[PVR_RENDER_CONTEXT_BYTES];
    _Alignas(64) unsigned char geom_state[PVR_RENDER_GEOM_STATE_BYTES];
    _Alignas(8) unsigned char frag_state[PVR_RENDER_FRAG_STATE_BYTES];
    _Alignas(8) unsigned char control[2][PVR_CCCB_CONTROL_BYTES];
    _Alignas(64) unsigned char ring[2][RING], timeline[2][64];
    _Alignas(64) unsigned char common[88];
    _Alignas(64) unsigned char data[2][384];
};
struct pm_block { struct umem_buf storage; struct pm_block *next; };
struct a733_vk_list {
    struct a733_vk_list *next, *grow_next;
    struct umem_buf storage, preparing;
    struct pm_block *blocks;
    struct pvr_fw_object fw;
    struct pvr_replay_free_list cfg;
    uint32_t *entries, active, ready, inserted;
    unsigned queued, staged;
    unsigned bank_known, next_bank;
    struct a733_vk_target *unfinished;
    uint64_t refs, deadline;
    unsigned char response[PVR_CCB_COMMAND_BYTES];
};

static void *kernel_ptr(const struct umem *u, uint64_t pa)
{
    return u->hooks.phys_to_virt ? u->hooks.phys_to_virt(u->hooks.ctx, pa) : (void *)(uintptr_t)pa;
}
static void *new_metadata(struct umem *u, size_t bytes, struct umem_buf *buf)
{
    const struct umem_request req = {.bytes = bytes, .flags = UMEM_RAW, .owner = UMEM_OWNER_KERNEL, .policy = UMEM_WB};
    if (umem_alloc(u, &req, buf) != UMEM_OK) return NULL;
    void *cpu = kernel_ptr(u, buf->base);
    if (!cpu || umem_touch(u, buf) != UMEM_OK) { umem_free(u, buf); return NULL; }
    memset(cpu, 0, bytes);
    return cpu;
}
static struct a733_vk_list *list_lookup(struct a733_vk_targets *o, uint64_t id)
{
    for (struct a733_vk_list *l = o->lists; l; l = l->next)
        if (id && l->fw.id == id && !l->fw.retiring) return l;
    return NULL;
}
struct a733_vk_target *a733_vk_target_lookup(struct a733_vk_targets *o, uint64_t id)
{
    for (struct a733_vk_target *t = o->targets; t; t = t->next)
        if (id && t->fw.id == id && !t->fw.retiring) return t;
    return NULL;
}
int a733_vk_target_hwrt_accept(struct a733_vk_target *t, uint32_t index, int has_fragment)
{
    if (!t || !t->lists[0] || index > 1) return 0;
    /* Mesa owns a local free list per dataset (pvr_arch_job_render.c:661).
     * pvr_arch_job_render.c:1497–1507 advances the bank after a successful
     * final fragment. Contexts using that dataset share the same index. */
    struct a733_vk_list *local = t->lists[0];
    if ((local->bank_known && index != local->next_bank) ||
        (local->unfinished && local->unfinished != t)) return 0;
    local->bank_known = 1;
    local->next_bank = has_fragment ? index ^ 1u : index;
    local->unfinished = has_fragment ? NULL : t;
    return 1;
}
static int ring_now(void *ctx, uint64_t *t)
{
    return pvr_gpu_service_now(((struct a733_vk_target *)ctx)->service, t);
}
static int ring_io(void *ctx, unsigned bank, enum pvr_cccb_region region, uint32_t offset,
                   const void *src, void *dst, size_t bytes)
{
    struct fw_target *fw = ((struct a733_vk_target *)ctx)->fw.cpu;
    if (!fw || (region != PVR_CCCB_CONTROL && region != PVR_CCCB_COMMANDS)) return 0;
    const size_t size = region == PVR_CCCB_CONTROL ? sizeof(fw->control[0]) : sizeof(fw->ring[0]);
    if (!bytes || ((offset | bytes) & 3) || offset > size || bytes > size - offset) return 0;
    unsigned char *base = (region == PVR_CCCB_CONTROL ? fw->control[bank] : fw->ring[bank]) + offset;
    for (size_t i = 0; i < bytes; i += 4) {
        uint32_t v;
        if (src) {
            memcpy(&v, (const char *)src + i, 4);
            __atomic_store_n((uint32_t *)(base+i), v, __ATOMIC_RELAXED);
        } else {
            v = __atomic_load_n((const uint32_t *)(base+i), __ATOMIC_ACQUIRE);
            memcpy((char *)dst + i, &v, 4);
        }
    }
    return 1;
}
static int geom_read(void *c, enum pvr_cccb_region r, uint32_t o, void *p, size_t n)
{ return ring_io(c, 0, r, o, NULL, p, n); }
static int geom_write(void *c, enum pvr_cccb_region r, uint32_t o, const void *p, size_t n)
{ return ring_io(c, 0, r, o, p, NULL, n); }
static int frag_read(void *c, enum pvr_cccb_region r, uint32_t o, void *p, size_t n)
{ return ring_io(c, 1, r, o, NULL, p, n); }
static int frag_write(void *c, enum pvr_cccb_region r, uint32_t o, const void *p, size_t n)
{ return ring_io(c, 1, r, o, p, NULL, n); }
static int ring_barrier(void *ctx, enum pvr_ccb_barrier kind)
{
    (void)ctx;
#ifdef __aarch64__
    if (kind == PVR_CCB_RELEASE) __asm__ volatile("dmb oshst" ::: "memory");
    else if (kind == PVR_CCB_ACQUIRE) __asm__ volatile("dmb oshld" ::: "memory");
    else __asm__ volatile("dsb sy" ::: "memory");
#else
    atomic_thread_fence(kind == PVR_CCB_RELEASE ? memory_order_release : memory_order_acquire);
#endif
    return 1;
}
static int release_list(struct a733_vk_targets *o, struct a733_vk_list *l)
{
    struct umem *u = o->heap->ledger;
    if (l->preparing.cell && umem_free(u, &l->preparing) != UMEM_OK) return 0;
    l->preparing = (struct umem_buf){0};
    while (l->blocks) {
        struct pm_block block = *l->blocks;
        if (umem_free(u, &block.storage) != UMEM_OK) return 0;
        l->blocks = block.next;
    }
    if (l->entries && a733_vk_vm_unpin(o->vm, l->cfg.address, (uint64_t)l->cfg.maximum * 4) != SS_GPU_VK_OK) return 0;
    l->entries = NULL;
    struct umem_buf storage = l->storage;
    return umem_free(u, &storage) == UMEM_OK;
}
static int release_target(struct a733_vk_targets *o, struct a733_vk_target *t)
{
    while (t->pin_count) {
        const unsigned i = t->pin_count - 1;
        if (a733_vk_vm_unpin(o->vm, t->pins[i].va, t->pins[i].bytes) != SS_GPU_VK_OK) return 0;
        --t->pin_count;
    }
    if (t->lists[0] && t->lists[0]->unfinished == t) t->lists[0]->unfinished = NULL;
    for (unsigned i = 0; i < 2; ++i)
        if (t->lists[i]) { --t->lists[i]->refs; t->lists[i] = NULL; }
    struct umem_buf storage = t->storage;
    return umem_free(o->heap->ledger, &storage) == UMEM_OK;
}
static int pin(struct a733_vk_targets *o, struct a733_vk_target *t, uint64_t va,
               size_t bytes, unsigned alignment, unsigned flags)
{
    if (!va || (va & (alignment-1)) || !bytes || t->pin_count >= sizeof(t->pins)/sizeof(*t->pins)) return 0;
    void *cpu = a733_vk_vm_cpu(o->vm,va,bytes,flags);
    if (!cpu || (!flags && a733_vk_vm_cpu(o->vm,va,bytes,SS_GPU_VK_PM_PROTECT))) return 0;
    /* Firmware uses protected list entry words as physical page numbers.
     * A writable context or HWRT suballocation must not alias those words,
     * even via another VA of the same BO. The first nine target inputs are
     * mutable backing spans; the remaining pins are read-only PDS programs. */
    for (const struct a733_vk_list *l = o->lists; l; l = l->next)
        if (!a733_extents_disjoint_prechecked((uintptr_t)cpu,bytes,(uintptr_t)l->entries,
                                              (uint64_t)l->cfg.maximum*4)) return 0;
    for (unsigned i = 0; i < t->pin_count && i < 1 + PVR_RENDER_REGIONS + 2; ++i) {
        const size_t n = t->pins[i].bytes;
        void *other = a733_vk_vm_cpu(o->vm,t->pins[i].va,n,0);
        if (!other || !a733_extents_disjoint_prechecked((uintptr_t)cpu,bytes,(uintptr_t)other,n)) return 0;
    }
    if (a733_vk_vm_pin(o->vm,va,bytes) != SS_GPU_VK_OK) return 0;
    t->pins[t->pin_count].va = va;
    t->pins[t->pin_count++].bytes = bytes;
    return 1;
}
static int target_inputs(struct a733_vk_targets *o, struct a733_vk_target *t, const struct ss_gpu_vk_target *r)
{
    const uint8_t *a = r->hwrt;
    struct pvr_render_requirements z;
    if (r->priority > 2 || !o->vm_record || o->vm_record->bytes < PVR_GPU_VM_CONTEXT_BYTES ||
        pvr_get32(a+96) != 1 || pvr_get32(a+100) != 1 ||
        pvr_get64(a+24) || pvr_get64(a+40) || pvr_get64(a+64) || pvr_get32(a+12) ||
        !pvr_render_target_sizes(pvr_get32(a+88), pvr_get32(a+92),
             (uint64_t)t->lists[0]->cfg.maximum + t->lists[1]->cfg.maximum, &z) ||
        pvr_get32(a+128) != z.region_headers || pvr_get32(a+8) != z.bytes[PVR_RENDER_TPC]) return 0;
    /* The data and common structures hold byte addresses. The region-header
     * arrays may be adjacent slices of one BO, as Mesa allocates them. */
    const unsigned offsets[] = {16,0,32,56,48,72}, alignments[] = {64,64,4096,4096,64,64};
    for (unsigned i = 0; i < PVR_RENDER_REGIONS; ++i)
        if (!pin(o,t,pvr_get64(a+offsets[i]),z.bytes[i],alignments[i],
                 (i == PVR_RENDER_MLIST0 || i == PVR_RENDER_MLIST1) ? SS_GPU_VK_PM_PROTECT : 0)) return 0;
    const uint64_t *s = r->switch_regs;
    if (s[1] || !pin(o,t,r->callstack,8,64,0) || !pin(o,t,s[0],92,16,0) || !pin(o,t,s[2],484,16,0)) return 0;
    /* Mesa pvr_arch_job_context.c:739–833, rogue/vdm.xml:207–223.
     * Each store/resume task names data, code and stream-out data in the PDS
     * heap. Pin their containing BOs through context cleanup. */
    const uint64_t pds = UINT64_C(0xda00000000);
    for (unsigned i = 3; i < 23; i += 5) {
        uint32_t data_size = (s[i] & 63u) * 16;
        uint32_t stream_data = (uint32_t)(s[i+2] >> 32);
        uint32_t stream_size = s[i+2] & 0x3f0; /* STATE_STREAM_OUT1, ppp.xml:488 */
        if (s[i+3] || s[i+4] || s[i+1] > UINT32_MAX ||
            !pin(o,t,pds+((uint32_t)(s[i] >> 32) & ~15u), data_size ? data_size : 1,16,0) ||
            !pin(o,t,pds+s[i+1],4,16,0) ||
            !pin(o,t,pds+stream_data,stream_size ? stream_size : 1,16,0)) return 0;
    }
    t->callstack = r->callstack;
    return 1;
}
static int build_target(struct a733_vk_targets *o, struct a733_vk_target *t,
                        const struct ss_gpu_vk_target *r, uint64_t deadline)
{
    struct fw_target *fw = t->fw.cpu;
    const uint32_t base = t->fw.address;
#define REGION(m) {fw->m, sizeof(fw->m), base + offsetof(struct fw_target,m)}
    const struct pvr_compute_buffer b[] = {
        REGION(context), REGION(geom_state), REGION(frag_state), REGION(control[0]), REGION(ring[0]),
        REGION(control[1]), REGION(ring[1]), {o->vm_record->cpu,PVR_GPU_VM_CONTEXT_BYTES,o->vm_record->address}};
#undef REGION
    struct pvr_render_context_config config = {.bvnc = PVR_FW_A733_BVNC, .callstack = r->callstack,
        .priority = r->priority, .context_id = t->fw.id, .process_id = PVR_FW_PROCESS_ID, .live_root = o->vm->space.vm.root};
    memcpy(config.switch_registers, r->switch_regs, sizeof(r->switch_regs));
    if (!pvr_render_context_build(&config,b)) return 0;
    pvr_hwrt_records(r->hwrt,base+offsetof(struct fw_target,common),t->lists[0]->fw.address,
                     t->lists[1]->fw.address,fw->common,fw->data);
    static const struct pvr_cccb_ops ops[] = {{ring_now,geom_read,geom_write,ring_barrier},
                                              {ring_now,frag_read,frag_write,ring_barrier}};
    for (unsigned i = 0; i < 2; ++i) {
        struct pvr_cccb *ring = i ? &t->frag : &t->geom;
        t->timeline_cpu[i] = (volatile uint32_t *)fw->timeline[i];
        t->timeline_fw[i] = base+offsetof(struct fw_target,timeline)+i*sizeof(fw->timeline[0]);
        t->data_fw[i] = base+offsetof(struct fw_target,data)+i*sizeof(fw->data[0]);
        if (!pvr_cccb_init(ring,ops+i,t,&o->service->queue,RING,base+i*152,deadline) ||
            pvr_cccb_poll(ring) != PVR_CCCB_OK) return 0;
    }
    return 1;
}

/* Each extent has a private metadata page before the PM's pages. Zeroing and
 * entry population advance in bounded pieces on the service worker. */
static int add_pages(struct a733_vk_targets *o, struct a733_vk_list *l, uint32_t start, uint32_t count)
{
    if (!count) return SS_GPU_VK_OK;
    struct umem *u = o->heap->ledger;
    if (!l->preparing.cell) {
        const struct umem_request req = {.bytes = ((uint64_t)count+1)*PAGE, .phys_max = UINT64_C(1)<<36,
            .device_mask = UMEM_DEV_GPU, .owner = UMEM_OWNER_KERNEL, .policy = UMEM_NC};
        int rc = umem_alloc(u,&req,&l->preparing);
        if (rc != UMEM_OK) return rc == UMEM_NO_SPACE || rc == UMEM_NO_META ? SS_GPU_VK_NO_MEMORY : SS_GPU_VK_LOST;
    }
    int ready = umem_prepare_step(u,&l->preparing,65536);
    if (ready < 0) return SS_GPU_VK_LOST;
    if (!ready) return SS_GPU_VK_PENDING;
    uint32_t n = count-l->inserted;
    if (n > PAGE/sizeof(*l->entries)) n = PAGE/sizeof(*l->entries);
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t index = l->inserted+i;
        l->entries[start+index] = (uint32_t)(l->preparing.base/PAGE+1+index);
    }
    l->inserted += n;
    if (l->inserted != count) return SS_GPU_VK_PENDING;
    struct pm_block *b = kernel_ptr(u,l->preparing.base);
    if (!b) return SS_GPU_VK_LOST;
    *b = (struct pm_block){l->preparing,l->blocks};
    l->blocks = b;
    l->preparing = (struct umem_buf){0};
    l->inserted = 0;
    ring_barrier(NULL,PVR_CCB_RELEASE);
    return SS_GPU_VK_OK;
}
static int finish(struct a733_vk_targets *o, int result)
{
    o->phase = IDLE;
    o->op = o->waiting = o->cleanup_index = o->cleanup_sent = 0;
    o->target = NULL;
    o->list = NULL;
    o->reply = NULL;
    return result;
}
static int lost(struct a733_vk_targets *o)
{
    o->phase = FAILED;
    return SS_GPU_VK_LOST;
}
static int create_list(struct a733_vk_targets *o, const struct ss_gpu_vk_list *r)
{
    const size_t bytes = (uint64_t)r->maximum*4;
    if (!r->va || !r->maximum || r->maximum > (1u<<22) || r->threshold > 100 ||
        r->initial > r->maximum || r->grow > r->maximum || ((r->initial|r->grow|r->maximum)&3) ||
        (r->va & 15) || (r->initial < r->maximum) != !!r->grow) return SS_GPU_VK_REFUSED;
    uint32_t *entries = a733_vk_vm_cpu(o->vm,r->va,bytes,SS_GPU_VK_PM_PROTECT);
    if (!entries) return SS_GPU_VK_REFUSED;
    for (struct a733_vk_list *l = o->lists; l; l = l->next)
        if (!a733_extents_disjoint_prechecked((uintptr_t)entries,bytes,(uintptr_t)l->entries,
                                              (uint64_t)l->cfg.maximum*4)) return SS_GPU_VK_REFUSED;
    for (struct a733_vk_target *t = o->targets; t; t = t->next)
        for (unsigned i = 0; i < t->pin_count; ++i) {
            size_t n = t->pins[i].bytes;
            void *cpu = a733_vk_vm_cpu(o->vm,t->pins[i].va,n,0);
            if (!cpu || !a733_extents_disjoint_prechecked((uintptr_t)entries,bytes,(uintptr_t)cpu,n))
                return SS_GPU_VK_REFUSED;
        }
    struct umem_buf storage;
    struct a733_vk_list *l = new_metadata(o->heap->ledger,sizeof(*l),&storage);
    if (!l) return SS_GPU_VK_NO_MEMORY;
    o->list = l;
    l->storage = storage;
    l->cfg = (struct pvr_replay_free_list){r->va,r->initial,r->maximum,r->grow,r->threshold};
    if (a733_vk_vm_pin(o->vm,r->va,bytes) != SS_GPU_VK_OK) return SS_GPU_VK_REFUSED;
    l->entries = entries;
    o->phase = INITIAL_PAGES;
    return SS_GPU_VK_PENDING;
}
static int create_target(struct a733_vk_targets *o, const struct ss_gpu_vk_target *r, uint64_t deadline)
{
    struct a733_vk_list *local = list_lookup(o,r->lists[0]), *global = list_lookup(o,r->lists[1]);
    if (!local || !global || local == global || local->refs == UINT64_MAX || global->refs == UINT64_MAX)
        return SS_GPU_VK_REFUSED;
    struct umem_buf storage;
    struct a733_vk_target *t = new_metadata(o->heap->ledger,sizeof(*t),&storage);
    if (!t) return SS_GPU_VK_NO_MEMORY;
    o->target = t;
    t->storage = storage;
    t->service = o->service;
    t->lists[0] = local; ++local->refs;
    t->lists[1] = global; ++global->refs;
    if (!target_inputs(o,t,r)) return SS_GPU_VK_REFUSED;
    if (!pvr_fw_heap_alloc(o->heap,&t->fw,PVR_FW_OBJECT_CONTEXT,t,sizeof(struct fw_target)))
        return o->heap->failed ? SS_GPU_VK_LOST : SS_GPU_VK_NO_MEMORY;
    if (!build_target(o,t,r,deadline)) {
        /* The object is still private; clear its PTEs before releasing it. */
        if (!pvr_fw_heap_unmap(o->heap,&t->fw)) return SS_GPU_VK_LOST;
        o->result = SS_GPU_VK_REFUSED;
    }
    o->phase = PUBLISH;
    return SS_GPU_VK_PENDING;
}
static int release_current(struct a733_vk_targets *o)
{
    if (o->target) {
        struct a733_vk_target **p = &o->targets;
        while (*p && *p != o->target) p = &(*p)->next;
        struct a733_vk_target *next = o->target->next;
        int linked = *p != NULL;
        if (!release_target(o,o->target)) return 0;
        if (linked) *p = next;
    } else if (o->list) {
        struct a733_vk_list **p = &o->lists;
        while (*p && *p != o->list) p = &(*p)->next;
        struct a733_vk_list *next = o->list->next;
        int linked = *p != NULL;
        if (!release_list(o,o->list)) return 0;
        if (linked) *p = next;
    }
    o->target = NULL;
    o->list = NULL;
    return 1;
}
int a733_vk_objects_begin(struct a733_vk_targets *o, const struct ss_gpu_vk_request *req,
                          struct ss_gpu_vk_reply *reply, uint64_t now, uint64_t deadline)
{
    if (!o || !o->heap || !o->heap->ledger || !o->service || !o->vm || !req || !reply || now >= deadline)
        return SS_GPU_VK_REFUSED;
    if (o->phase == FAILED || o->heap->failed) return SS_GPU_VK_LOST;
    if (o->phase != IDLE || o->heap->publishing) return SS_GPU_VK_REFUSED;
    o->op = req->op;
    o->reply = reply;
    o->result = SS_GPU_VK_OK;
    int rc;
    switch (req->op) {
    case SS_GPU_VK_LIST_CREATE: rc = create_list(o,&req->list); break;
    case SS_GPU_VK_TARGET_CREATE: rc = create_target(o,&req->target,deadline); break;
    case SS_GPU_VK_LIST_DROP: {
        struct a733_vk_list *l = list_lookup(o,req->id);
        if (!l || l->refs || l->queued) return finish(o,SS_GPU_VK_REFUSED);
        o->list = l; o->phase = CLEANUP;
        return SS_GPU_VK_PENDING;
    }
    case SS_GPU_VK_TARGET_DROP:
        o->target = a733_vk_target_lookup(o,req->id);
        if (!o->target) return finish(o,SS_GPU_VK_REFUSED);
        o->phase = CLEANUP;
        return SS_GPU_VK_PENDING;
    default: return finish(o,SS_GPU_VK_REFUSED);
    }
    if (rc == SS_GPU_VK_PENDING) return rc;
    if (rc == SS_GPU_VK_LOST || !release_current(o)) return lost(o);
    return finish(o,rc);
}
static int cleanup(struct a733_vk_targets *o, uint64_t now, uint64_t deadline)
{
    /* pvr_queue_cleanup_fw_context, pvr_hwrt.c:502, pvr_free_list.c:470. */
    unsigned i = o->cleanup_index;
    struct pvr_fw_object *fw = o->target ? &o->target->fw : &o->list->fw;
    if (i == (o->target ? 4u : 1u)) {
        if (o->list && o->list->queued) return SS_GPU_VK_PENDING;
        if (!pvr_fw_heap_unmap(o->heap,fw)) return lost(o);
        o->phase = PUBLISH;
        return SS_GPU_VK_PENDING;
    }
    if (!o->cleanup_sent) {
        uint32_t addr = fw->address;
        uint32_t type = 2; /* free list */
        if (o->target) {
            type = i >= 2; /* context, HWRT */
            if (type) addr = o->target->data_fw[3-i];
            else if (!i) addr += 152;
        }
        const uint32_t cmd[PVR_CCB_COMMAND_BYTES/4] = {PVR_CCB_MAGIC|106u,0,type,addr};
        enum pvr_ccb_result rc = pvr_ccb_submit(&o->service->queue,cmd,now,deadline,&o->token);
        if (rc != PVR_CCB_OK && rc != PVR_CCB_AGAIN) return lost(o);
        o->cleanup_sent = rc == PVR_CCB_OK;
        o->waiting = 1;
    } else {
        uint32_t status;
        enum pvr_ccb_result rc = pvr_ccb_collect(&o->service->queue,o->token,&status);
        if (rc == PVR_CCB_AGAIN) o->waiting = 1;
        else {
            if (rc != PVR_CCB_OK || (status != 1 && status != 3)) return lost(o);
            o->cleanup_sent = 0;
            if (status == 1) ++o->cleanup_index;
        }
    }
    return SS_GPU_VK_PENDING;
}
int a733_vk_objects_step(struct a733_vk_targets *o, uint64_t now, uint64_t deadline)
{
    if (!o || o->phase == IDLE) return SS_GPU_VK_REFUSED;
    if (now >= deadline || o->phase == FAILED) return lost(o);
    o->waiting = 0;
    if (o->phase == INITIAL_PAGES) {
        struct a733_vk_list *l = o->list;
        uint32_t first = l->cfg.maximum-l->cfg.initial;
        int rc = add_pages(o,l,first,l->cfg.initial);
        if (rc == SS_GPU_VK_PENDING) return rc;
        if (rc == SS_GPU_VK_LOST) return lost(o);
        if (rc == SS_GPU_VK_NO_MEMORY ||
            !pvr_fw_heap_alloc(o->heap,&l->fw,PVR_FW_OBJECT_FREELIST,l,PVR_REPLAY_FREE_LIST_BYTES)) {
            if (o->heap->failed || !release_current(o)) return lost(o);
            return finish(o,SS_GPU_VK_NO_MEMORY);
        }
        pvr_replay_free_list(&l->cfg,l->fw.id,l->fw.cpu,&first);
        l->active = l->cfg.initial;
        l->ready = pvr_get32((unsigned char *)l->fw.cpu+48);
        o->phase = PUBLISH;
    }
    if (o->phase == CLEANUP) return cleanup(o,now,deadline);
    if (o->phase == PUBLISH) {
        if (!pvr_fw_heap_publish(o->heap) || pvr_gpu_service_mmu_flush(o->service,1,deadline) < 0) return lost(o);
        o->phase = FLUSH;
        return SS_GPU_VK_PENDING;
    }
    if (o->phase != FLUSH) return lost(o);
    int rc = pvr_gpu_service_mmu_flush(o->service,0,deadline);
    if (rc < 0) return lost(o);
    if (!rc) { o->waiting = 1; return SS_GPU_VK_PENDING; }
    if (!pvr_fw_heap_flushed(o->heap)) return lost(o);
    if (o->op == SS_GPU_VK_LIST_DROP || o->op == SS_GPU_VK_TARGET_DROP || o->result != SS_GPU_VK_OK) {
        if (!release_current(o)) return lost(o);
    } else if (o->target) {
        o->target->next = o->targets; o->targets = o->target;
        o->reply->id = o->target->fw.id;
    } else {
        o->list->next = o->lists; o->lists = o->list;
        o->reply->id = o->list->fw.id;
    }
    return finish(o,o->result);
}
int a733_vk_objects_event(struct a733_vk_targets *o, const struct pvr_gpu_event *event, uint64_t deadline)
{
    if (!o || !event) return 0;
    if (event->kind == PVR_GPU_EVENT_RESET) {
        unsigned found = 0;
        for (struct a733_vk_target *t = o->targets; t; t = t->next)
            if ((event->data.reset.flags & 2) || t->fw.id == event->data.reset.context) {
                ++t->resets; found = 1;
            }
        return found;
    }
    if (event->kind != PVR_GPU_EVENT_GROW) return 0;
    struct a733_vk_list *l = list_lookup(o,event->data.id);
    if (!l) return 0;
    if (l->queued) { lost(o); return -1; }
    if (o->growth_tail) o->growth_tail->grow_next = l;
    else o->growth = l;
    o->growth_tail = l;
    l->grow_next = NULL; l->queued = 1; l->deadline = deadline;
    return 1;
}
int a733_vk_objects_grow(struct a733_vk_targets *o, uint64_t now)
{
    struct a733_vk_list *l = o->growth;
    o->grow_waiting = 0;
    if (!l) return SS_GPU_VK_OK;
    if (now >= l->deadline || o->phase == FAILED) return lost(o);
    if (!l->staged) {
        uint32_t available = 0, start = 0;
        if (l->cfg.grow && l->cfg.grow <= l->cfg.maximum-l->active) {
            int rc = add_pages(o,l,l->cfg.maximum-l->active-l->cfg.grow,l->cfg.grow);
            if (rc == SS_GPU_VK_PENDING) return rc;
            if (rc == SS_GPU_VK_LOST) return lost(o);
            if (rc == SS_GPU_VK_OK) available = l->cfg.grow;
        }
        pvr_replay_grow(&l->cfg,l->fw.address,available,&l->active,&l->ready,&start,l->response);
        l->staged = 1;
    }
    enum pvr_ccb_result rc = pvr_ccb_submit_noreply(&o->service->queue,l->response,now,l->deadline);
    if (rc == PVR_CCB_AGAIN) { o->grow_waiting = 1; return SS_GPU_VK_PENDING; }
    if (rc != PVR_CCB_OK) return lost(o);
    o->growth = l->grow_next;
    if (!o->growth) o->growth_tail = NULL;
    l->queued = l->staged = 0;
    l->grow_next = NULL;
    return o->growth ? SS_GPU_VK_PENDING : SS_GPU_VK_OK;
}
uint64_t a733_vk_objects_wake(const struct a733_vk_targets *o)
{
    uint64_t wake = UINT64_MAX;
    for (const struct a733_vk_list *l = o->growth; l; l = l->grow_next)
        if (l->deadline < wake) wake = l->deadline;
    return wake;
}
int a733_vk_objects_empty(const struct a733_vk_targets *o)
{
    return o && !o->phase && !o->targets && !o->lists && !o->growth;
}
int a733_vk_objects_reset_stopped(struct a733_vk_targets *o)
{
    if (!o || !o->heap || o->heap->objects || o->heap->publishing) return 0;
    /* A failed page-table edit refuses normal unpin. The stopped VM's
     * disposal discards its pins and releases every ledger device mapping. */
    if (o->vm && o->vm->lost) {
        if (o->target) o->target->pin_count = 0;
        if (o->list) o->list->entries = NULL;
        for (struct a733_vk_target *t = o->targets; t; t = t->next) t->pin_count = 0;
        for (struct a733_vk_list *l = o->lists; l; l = l->next) l->entries = NULL;
    }
    if (!release_current(o)) return 0;
    while (o->targets) { o->target = o->targets; if (!release_current(o)) return 0; }
    while (o->lists) { o->list = o->lists; if (!release_current(o)) return 0; }
    o->growth = o->growth_tail = NULL;
    finish(o,SS_GPU_VK_OK);
    return 1;
}
