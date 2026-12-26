/* SPDX-License-Identifier: MIT */
#include "a733_gpu_vulkan_engine.h"
#include "a733_gpu_vulkan_space.h"
#include "pvr_compute_context.h"
#include "pvr_gpu_service.h"
#include "pvr_internal.h"
#include "pvr_job_submit.h"
#include <stdatomic.h>
#include <string.h>

enum {
    /* pvr_rogue_fwif.h:648-659,668-731,779-782 and pvr_queue.c:25-41.
     * On XE the TQ3D suspend state has one ISP store word. */
    TRANSFER_CONTEXT_BYTES = 152,
    TRANSFER_STATE_BYTES = 16 + sizeof(uint32_t),
    TRANSFER_DM = 3, /* PVR_FWIF_DM_FRAG, pvr_rogue_fwif_common.h:34 */
    /* One transfer task, a one-UFO FENCE, a two-UFO UPDATE and one
     * padding header must fit within half the ring (pvr_cccb.c:41-65). */
    MAX_JOB_BYTES = 4 * PVR_CCCB_HEADER_BYTES + PVR_JOB_TRANSFER_BYTES +
                    3 * sizeof(struct pvr_job_ufo),
    /* Transfer keeps a single MIPS page (2 KiB ring). Compute uses a 16 KiB
     * ring (within PVR_CCCB_MAX_BYTES = 32 KiB) so 64+ consecutive Vulkan
     * compute command buffers stage behind one KICK. */
    TRANSFER_RING_BYTES = PVR_MIPS_PAGE_BYTES / 2,
    COMPUTE_RING_BYTES = 16384u
};
_Static_assert(MAX_JOB_BYTES <= TRANSFER_RING_BYTES / 2 && TRANSFER_RING_BYTES <= PVR_CCCB_MAX_BYTES,
               "transfer job and padding fit the CCCB command contract");
_Static_assert(MAX_JOB_BYTES <= COMPUTE_RING_BYTES / 2 && COMPUTE_RING_BYTES <= PVR_CCCB_MAX_BYTES,
               "compute job and padding fit the CCCB command contract");

struct fw_engine {
    _Alignas(8) union {
        unsigned char compute[PVR_COMPUTE_CONTEXT_BYTES];
        unsigned char transfer[TRANSFER_CONTEXT_BYTES];
    } context;
    _Alignas(8) union {
        unsigned char compute[PVR_COMPUTE_STATE_BYTES];
        unsigned char transfer[TRANSFER_STATE_BYTES];
    } state;
    _Alignas(8) unsigned char control[PVR_CCCB_CONTROL_BYTES];
    _Alignas(64) uint32_t timeline;
    _Alignas(64) unsigned char ring[TRANSFER_RING_BYTES];
};
struct fw_compute_engine {
    _Alignas(8) union {
        unsigned char compute[PVR_COMPUTE_CONTEXT_BYTES];
        unsigned char transfer[TRANSFER_CONTEXT_BYTES];
    } context;
    _Alignas(8) union {
        unsigned char compute[PVR_COMPUTE_STATE_BYTES];
        unsigned char transfer[TRANSFER_STATE_BYTES];
    } state;
    _Alignas(8) unsigned char control[PVR_CCCB_CONTROL_BYTES];
    _Alignas(64) uint32_t timeline;
    _Alignas(64) unsigned char ring[COMPUTE_RING_BYTES];
};
_Static_assert(sizeof(struct fw_engine) <= PVR_MIPS_PAGE_BYTES,
               "one firmware page houses the transfer engine and its ring");
_Static_assert(offsetof(struct fw_engine, control) == offsetof(struct fw_compute_engine, control) &&
               offsetof(struct fw_engine, timeline) == offsetof(struct fw_compute_engine, timeline) &&
               offsetof(struct fw_engine, ring) == offsetof(struct fw_compute_engine, ring),
               "compute and transfer firmware engine headers share one layout");

static size_t engine_ring_bytes(const struct a733_vk_engine *engine)
{
    return engine->kind == PVR_JOB_COMPUTE ? COMPUTE_RING_BYTES : TRANSFER_RING_BYTES;
}

struct a733_vk_engine *a733_vk_engine_lookup(struct a733_vk_engines *set, uint64_t id)
{
    for (struct a733_vk_engine *engine = set->head; engine; engine = engine->next)
        if (id && id == engine->fw.id && !engine->fw.retiring) return engine;
    return NULL;
}

static int ring_now(void *ctx, uint64_t *time)
{
    return pvr_gpu_service_now(((struct a733_vk_engine *)ctx)->service, time);
}

static int ring_io(void *ctx, enum pvr_cccb_region region, uint32_t offset,
                   const void *source, void *destination, size_t bytes)
{
    struct a733_vk_engine *engine = ctx;
    struct fw_engine *fw = engine->fw.cpu;
    if (region != PVR_CCCB_CONTROL && region != PVR_CCCB_COMMANDS) return 0;
    unsigned char *base = region == PVR_CCCB_CONTROL ? fw->control : fw->ring;
    size_t capacity = region == PVR_CCCB_CONTROL ? sizeof(fw->control) : engine_ring_bytes(engine);
    if (!bytes || ((offset | bytes) & 3u) || offset > capacity || bytes > capacity - offset)
        return 0;
    size_t i = 0;
    while (i < bytes) {
        if (!((offset + i) & 7u) && bytes - i >= sizeof(uint64_t)) {
            uint64_t value;
            uint64_t *dword = (uint64_t *)(base + offset + i);
            if (source) {
                memcpy(&value, (const unsigned char *)source + i, sizeof(value));
                __atomic_store_n(dword, value, __ATOMIC_RELAXED);
            } else {
                value = __atomic_load_n(dword, __ATOMIC_ACQUIRE);
                memcpy((unsigned char *)destination + i, &value, sizeof(value));
            }
            i += sizeof(uint64_t);
            continue;
        }
        uint32_t value;
        uint32_t *word = (uint32_t *)(base + offset + i);
        if (source) {
            memcpy(&value, (const unsigned char *)source + i, sizeof(value));
            __atomic_store_n(word, value, __ATOMIC_RELAXED);
        } else {
            value = __atomic_load_n(word, __ATOMIC_ACQUIRE);
            memcpy((unsigned char *)destination + i, &value, sizeof(value));
        }
        i += sizeof(uint32_t);
    }
    return 1;
}

static int ring_read(void *ctx, enum pvr_cccb_region region, uint32_t offset, void *destination, size_t bytes)
{
    return ring_io(ctx, region, offset, NULL, destination, bytes);
}

static int ring_write(void *ctx, enum pvr_cccb_region region, uint32_t offset, const void *source, size_t bytes)
{
    return ring_io(ctx, region, offset, source, NULL, bytes);
}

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

static int pin(struct a733_vk_vm *vm, struct a733_vk_engine *engine, uint64_t va, size_t bytes)
{
    if (!a733_vk_vm_cpu(vm, va, bytes, 0) || a733_vk_vm_cpu(vm, va, bytes, SS_GPU_VK_PM_PROTECT) ||
        a733_vk_vm_pin(vm, va, bytes) != SS_GPU_VK_OK) return 0;
    engine->pins[engine->pin_count].va = va;
    engine->pins[engine->pin_count++].bytes = bytes;
    return 1;
}

static int pin_compute(struct a733_vk_vm *vm, struct a733_vk_engine *engine,
                       const uint64_t registers[PVR_COMPUTE_SWITCH_REGISTERS])
{
    /* Mesa pvr_arch_job_context.c:991-1094 packs GPU addresses relative
     * to the PDS heap. rogue/cr.xml:326-424 gives the two 16-byte-aligned
     * addresses and PDS1 data sizes in 16-byte units. Load PDS0 carries no
     * length. Pin the containing mappings through the firmware cleanup. */
    const uint64_t pds_heap = UINT64_C(0xda00000000);
    const uint64_t reserved_pds0_bits = UINT64_C(0x0000000f0000000f);
    const unsigned address_reg[] = {0, 2, 4, 5, 6};
    const size_t store_bytes = ((registers[1] >> 1) & 0x3f) * 16;
    const size_t terminate_bytes = ((registers[3] >> 1) & 0x3f) * 16;
    const size_t data_bytes[] = {store_bytes, terminate_bytes, 0, store_bytes, 0};
    if ((registers[1] | registers[3]) >> 30) return 0;
    for (unsigned i = 0; i < sizeof(address_reg) / sizeof(*address_reg); ++i) {
        uint64_t value = registers[address_reg[i]];
        if ((value & reserved_pds0_bits) ||
            !pin(vm, engine, pds_heap + (uint32_t)(value >> 32), data_bytes[i] ? data_bytes[i] : 1) ||
            !pin(vm, engine, pds_heap + (uint32_t)value, sizeof(uint32_t))) return 0;
    }
    return 1;
}

int a733_vk_engine_release(struct a733_vk_engines *set, struct a733_vk_engine *engine)
{
    if (engine->fw.buffer.cell) return 0;
    struct a733_vk_engine **link = &set->head;
    while (*link && *link != engine) link = &(*link)->next;
    if (!*link) return 0;
    while (engine->pin_count) {
        unsigned i = engine->pin_count - 1;
        if (a733_vk_vm_unpin(set->vm, engine->pins[i].va, engine->pins[i].bytes) != SS_GPU_VK_OK)
            return 0;
        --engine->pin_count;
    }
    struct a733_vk_engine *next = engine->next;
    struct umem_buf storage = engine->storage;
    if (umem_free(set->heap->ledger, &storage) != UMEM_OK) return 0;
    *link = next;
    return 1;
}

static int build_context(struct a733_vk_engines *set, struct a733_vk_engine *engine,
                         const struct ss_gpu_vk_engine_create *request, uint64_t deadline)
{
    struct fw_engine *fw = engine->fw.cpu;
    const uint32_t base = engine->fw.address;
    const uint32_t control = base + offsetof(struct fw_engine, control);
    const uint32_t ring = base + offsetof(struct fw_engine, ring);
    const uint32_t state = base + offsetof(struct fw_engine, state);
    const size_t ring_bytes = engine_ring_bytes(engine);
    if (engine->kind == PVR_JOB_COMPUTE) {
        const struct pvr_compute_buffer buffers[PVR_COMPUTE_REGIONS] = {
            {fw->context.compute, sizeof(fw->context.compute), base},
            {fw->state.compute, sizeof(fw->state.compute), state},
            {fw->control, sizeof(fw->control), control},
            {fw->ring, ring_bytes, ring},
            {set->vm_record->cpu, PVR_GPU_VM_CONTEXT_BYTES, set->vm_record->address}
        };
        struct pvr_compute_config config = {.bvnc = PVR_FW_A733_BVNC, .priority = request->priority,
            .context_id = engine->fw.id, .process_id = PVR_FW_PROCESS_ID, .live_root = set->vm->space.vm.root};
        memcpy(config.switch_registers, request->switch_regs, sizeof(config.switch_registers));
        if (!pvr_compute_context_build(&config, buffers)) return SS_GPU_VK_REFUSED;
    } else {
        /* pvr_context.c:127-135 and pvr_queue.c:1035-1080. Transfer
         * needs only the common context and the zeroed suspend state. */
        pvr_fw_common_context_fill(fw->context.transfer, control, ring, state, request->priority,
                                   TRANSFER_DM, set->vm_record->address, engine->fw.id, PVR_FW_PROCESS_ID);
    }
    engine->timeline_cpu = &fw->timeline;
    engine->timeline_fw = base + offsetof(struct fw_engine, timeline);
    static const struct pvr_cccb_ops ops = {ring_now, ring_read, ring_write, ring_barrier};
    if (!pvr_cccb_init(&engine->ring, &ops, engine, &set->service->queue, ring_bytes, base, deadline) ||
        pvr_cccb_poll(&engine->ring) != PVR_CCCB_OK) return SS_GPU_VK_LOST;
    return SS_GPU_VK_OK;
}

int a733_vk_engine_create(struct a733_vk_engines *set, const struct ss_gpu_vk_engine_create *request,
                          struct a733_vk_engine **out, uint64_t deadline)
{
    *out = NULL;
    if (request->priority > 2 || (unsigned)request->kind > SS_GPU_VK_TRANSFER) return SS_GPU_VK_REFUSED;
    if (request->kind == SS_GPU_VK_TRANSFER) {
        for (unsigned i = 0; i < sizeof(request->switch_regs) / sizeof(*request->switch_regs); ++i)
            if (request->switch_regs[i]) return SS_GPU_VK_REFUSED;
    }
    if (set->vm->lost) return SS_GPU_VK_LOST;

    const struct umem_request req = {.bytes = sizeof(struct a733_vk_engine), .flags = UMEM_RAW,
                                      .owner = UMEM_OWNER_KERNEL, .policy = UMEM_WB};
    struct umem *ledger = set->heap->ledger;
    struct umem_buf storage;
    int result = umem_alloc(ledger, &req, &storage);
    if (result != UMEM_OK)
        return result == UMEM_NO_SPACE || result == UMEM_NO_META ? SS_GPU_VK_NO_MEMORY : SS_GPU_VK_LOST;
    struct a733_vk_engine *engine = ledger->hooks.phys_to_virt ?
        ledger->hooks.phys_to_virt(ledger->hooks.ctx, storage.base) : (void *)(uintptr_t)storage.base;
    if (!engine || umem_touch(ledger, &storage) != UMEM_OK) {
        (void)umem_free(ledger, &storage);
        return SS_GPU_VK_LOST;
    }
    *engine = (struct a733_vk_engine){.next = set->head, .service = set->service, .storage = storage,
        .kind = request->kind == SS_GPU_VK_COMPUTE ? PVR_JOB_COMPUTE : PVR_JOB_TRANSFER};
    set->head = *out = engine;

    const size_t fw_bytes = engine->kind == PVR_JOB_COMPUTE ? sizeof(struct fw_compute_engine) : sizeof(struct fw_engine);
    if (engine->kind == PVR_JOB_COMPUTE && !pin_compute(set->vm, engine, request->switch_regs)) {
        result = SS_GPU_VK_REFUSED;
    } else if (!pvr_fw_heap_alloc(set->heap, &engine->fw, PVR_FW_OBJECT_CONTEXT, engine, fw_bytes)) {
        result = set->heap->failed ? SS_GPU_VK_LOST : SS_GPU_VK_NO_MEMORY;
    } else {
        result = build_context(set, engine, request, deadline);
        if (result == SS_GPU_VK_REFUSED && !pvr_fw_heap_unmap(set->heap, &engine->fw))
            return SS_GPU_VK_LOST;
        return result;
    }

    if (!a733_vk_engine_release(set, engine)) return SS_GPU_VK_LOST;
    *out = NULL;
    return result;
}

int a733_vk_engine_cleanup(struct a733_vk_engines *set, struct a733_vk_engine *engine,
                           uint64_t now, uint64_t deadline, int *waiting)
{
    *waiting = 0;
    if (!engine->cleanup_sent) {
        /* pvr_queue.c:1090-1097, pvr_fw.c:1127-1158 and
         * pvr_rogue_fwif.h:902-925,1166,1764-1767. */
        const uint32_t command[PVR_CCB_COMMAND_BYTES / 4] = {PVR_CCB_MAGIC | 106u, 0, 0, engine->fw.address};
        enum pvr_ccb_result rc = pvr_ccb_submit(&set->service->queue, command, now, deadline, &engine->cleanup);
        if (rc != PVR_CCB_OK && rc != PVR_CCB_AGAIN) return SS_GPU_VK_LOST;
        engine->cleanup_sent = rc == PVR_CCB_OK;
        *waiting = 1;
        return SS_GPU_VK_PENDING;
    }

    uint32_t status;
    enum pvr_ccb_result rc = pvr_ccb_collect(&set->service->queue, engine->cleanup, &status);
    if (rc == PVR_CCB_AGAIN) {
        *waiting = 1;
        return SS_GPU_VK_PENDING;
    }
    if (rc != PVR_CCB_OK || (status != 1 && status != 3)) return SS_GPU_VK_LOST;
    engine->cleanup_sent = 0;
    if (status == 3) return SS_GPU_VK_PENDING;
    return pvr_fw_heap_unmap(set->heap, &engine->fw) ? SS_GPU_VK_OK : SS_GPU_VK_LOST;
}

int a733_vk_engine_reset_stopped(struct a733_vk_engines *set)
{
    if (set->heap->objects || set->heap->publishing) return 0;
    while (set->head) {
        /* A faulted VM discards its mapping pins during its stopped teardown. */
        if (set->vm->lost) set->head->pin_count = 0;
        if (!a733_vk_engine_release(set, set->head)) return 0;
    }
    return 1;
}
