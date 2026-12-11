/* SPDX-License-Identifier: MIT
 * Firmware queue layout and publication semantics adapted from pvr_ccb.c,
 * pvr_fw.c and pvr_rogue_fwif.h. Copyright (c) 2023 Imagination Technologies Ltd.
 * See LICENSE.pvr for retained terms.
 */
#include "sunstone_stack_callbacks.h"
#include "pvr_ccb.h"
#include "pvr_internal.h"
#include "a733_mmio.h"
#include "pvr_gpu_crumb.h"
#ifdef SUNSTONE_GPU_FAST_TIMING
#include "gpu_queue_dispatch_probe.h"
#endif
#include <string.h>

enum { WRITE_OFFSET = 0, READ_OFFSET = 128, WRAP_MASK = 132, COMMAND_SIZE = 136 };
enum { FREE, PENDING, DONE };

size_t pvr_ccb_region_bytes(enum pvr_ccb_region r)
{
    switch (r) {
    case PVR_CCB_HOST_CONTROL: case PVR_CCB_FIRMWARE_CONTROL: return PVR_CCB_CONTROL_BYTES;
    case PVR_CCB_HOST_COMMANDS: return PVR_CCB_HOST_SLOTS * PVR_CCB_COMMAND_BYTES;
    case PVR_CCB_RETURNS: return PVR_CCB_HOST_SLOTS * 4;
    case PVR_CCB_FIRMWARE_COMMANDS: return PVR_CCB_FIRMWARE_SLOTS * PVR_CCB_COMMAND_BYTES;
    default: return 0;
    }
}
static int outside(const struct pvr_ccb *q, const void *p, size_t bytes)
{
    return a733_ranges_disjoint_nonempty(q, sizeof(*q), p, bytes);
}
#define u32 pvr_get32
static int command_valid(const unsigned char *p)
{
    uint32_t type = u32(p);
    return (type & 0xffff8000u) == PVR_CCB_MAGIC && (type & 0x7fff);
}
static int read32(struct pvr_ccb *q, enum pvr_ccb_region r, uint32_t offset, uint32_t *out)
{
    unsigned char bytes[4];
    if (!SS_STACK_CALL(pvr_ccb_ops.read, q->ops.read)(q->context, r, offset, bytes, 4)) return 0;
    *out = u32(bytes);
    return 1;
}
static int write32(struct pvr_ccb *q, enum pvr_ccb_region r, uint32_t offset, uint32_t value)
{
    unsigned char bytes[4];
    for (unsigned i = 0; i < 4; ++i) bytes[i] = (unsigned char)(value >> (i * 8));
    return SS_STACK_CALL(pvr_ccb_ops.write, q->ops.write)(q->context, r, offset, bytes, 4);
}
static int barrier(struct pvr_ccb *q, enum pvr_ccb_barrier b)
{
    return SS_STACK_CALL(pvr_ccb_ops.barrier, q->ops.barrier)(q->context, b);
}
static enum pvr_ccb_result fail(struct pvr_ccb *q)
{
    q->direct=(struct pvr_ccb_direct){0};
    q->phase = PVR_CCB_FAILED;
    return PVR_CCB_FAULT;
}
static enum pvr_ccb_result active(struct pvr_ccb *q)
{
    if (!a733_span_excl_nonempty(q, sizeof(*q))) return PVR_CCB_INVALID;
    if (q->phase == PVR_CCB_FAILED || q->phase == PVR_CCB_RETIRED) return PVR_CCB_FAULT;
    return q->phase == PVR_CCB_ACTIVE ? PVR_CCB_OK : PVR_CCB_INVALID;
}

/* Validate immutable ABI fields as well as host-owned cursor values. Firmware
 * may advance its cursor during these reads; a sampled position is sufficient.
 */
static int control(struct pvr_ccb *q, enum pvr_ccb_region r, uint32_t mask,
                   uint32_t *write, uint32_t *read)
{
    uint32_t wrap, size;
    return barrier(q, PVR_CCB_ACQUIRE) && read32(q, r, WRITE_OFFSET, write) &&
        read32(q, r, READ_OFFSET, read) && read32(q, r, WRAP_MASK, &wrap) &&
        read32(q, r, COMMAND_SIZE, &size) && wrap == mask &&
        size == PVR_CCB_COMMAND_BYTES && *write <= mask && *read <= mask;
}
static int host_control(struct pvr_ccb *q)
{
    uint32_t write, read;
    if (!control(q, PVR_CCB_HOST_CONTROL, PVR_CCB_HOST_SLOTS - 1, &write, &read) ||
        write != q->host_write ||
        ((read - q->host_read) & (PVR_CCB_HOST_SLOTS - 1)) >
        ((write - q->host_read) & (PVR_CCB_HOST_SLOTS - 1))) return 0;
    q->host_read = read;
    return 1;
}

enum pvr_ccb_result pvr_ccb_init(struct pvr_ccb *q, const struct pvr_ccb_ops *ops,
                                void *context, uint64_t epoch)
{
    if (!outside(q, ops, sizeof(*ops)) || q->phase != PVR_CCB_NEW || !epoch ||
        !ops->read || !ops->write || !ops->barrier || !ops->kick) return PVR_CCB_INVALID;
    memset(q, 0, sizeof(*q));
    q->ops = *ops; q->context = context; q->epoch = epoch;
    q->phase = PVR_CCB_FAILED; /* Partial formatting never permits publication. */
    const unsigned char zero[PVR_CCB_CONTROL_BYTES] = {0};
    for (unsigned r = 0; r < 5; ++r) {
        size_t size = pvr_ccb_region_bytes((enum pvr_ccb_region)r);
        for (uint32_t offset = 0; offset < size;) {
            size_t bytes = size - offset;
            if (bytes > sizeof(zero)) bytes = sizeof(zero);
            if (!SS_STACK_CALL(pvr_ccb_ops.write, q->ops.write)(context, (enum pvr_ccb_region)r, offset, zero, bytes)) return PVR_CCB_FAULT;
            offset += (uint32_t)bytes;
        }
    }
    if (!write32(q, PVR_CCB_HOST_CONTROL, WRAP_MASK, PVR_CCB_HOST_SLOTS - 1) ||
        !write32(q, PVR_CCB_HOST_CONTROL, COMMAND_SIZE, PVR_CCB_COMMAND_BYTES) ||
        !write32(q, PVR_CCB_FIRMWARE_CONTROL, WRAP_MASK, PVR_CCB_FIRMWARE_SLOTS - 1) ||
        !write32(q, PVR_CCB_FIRMWARE_CONTROL, COMMAND_SIZE, PVR_CCB_COMMAND_BYTES) ||
        !barrier(q, PVR_CCB_RELEASE)) return PVR_CCB_FAULT;
    q->phase = PVR_CCB_PREPARED;
    return PVR_CCB_OK;
}

enum pvr_ccb_result pvr_ccb_start(struct pvr_ccb *q, uint64_t now)
{
    if (!a733_span_excl_nonempty(q, sizeof(*q))) return PVR_CCB_INVALID;
    if (q->phase == PVR_CCB_FAILED) return PVR_CCB_FAULT;
    if (q->phase != PVR_CCB_PREPARED) return PVR_CCB_INVALID;
    uint32_t write, read;
    if (!host_control(q) || q->host_read ||
        !control(q, PVR_CCB_FIRMWARE_CONTROL, PVR_CCB_FIRMWARE_SLOTS - 1, &write, &read) ||
        read) return fail(q);
    q->last_now = now;
    q->phase = PVR_CCB_ACTIVE;
    return PVR_CCB_OK;
}

enum pvr_ccb_result pvr_ccb_submit(struct pvr_ccb *q, const void *command,
                                  uint64_t now, uint64_t deadline, struct pvr_ccb_token *token)
{
    enum pvr_ccb_result status = active(q);
    if (status != PVR_CCB_OK) return status;
    if (!outside(q, command, PVR_CCB_COMMAND_BYTES) || !outside(q, token, sizeof(*token)) ||
        !command_valid(command) || now < q->last_now) return PVR_CCB_INVALID;
    if (deadline <= now) return PVR_CCB_EXPIRED;
    q->last_now = now;
    if (!host_control(q)) return fail(q);
    uint32_t old = q->host_write, next = (old + 1) & (PVR_CCB_HOST_SLOTS - 1);
    if (next == q->host_read || q->slots[old].state != FREE) return PVR_CCB_AGAIN;
    if (q->serial == UINT64_MAX) return fail(q);
    struct pvr_ccb_slot *slot = &q->slots[old];
    *slot = (struct pvr_ccb_slot){++q->serial, deadline, PENDING, 0};
    if (!SS_STACK_CALL(pvr_ccb_ops.write, q->ops.write)(q->context, PVR_CCB_HOST_COMMANDS, old * PVR_CCB_COMMAND_BYTES,
                      command, PVR_CCB_COMMAND_BYTES) ||
        !write32(q, PVR_CCB_RETURNS, old * 4, 0) || !barrier(q, PVR_CCB_RELEASE)) return fail(q);
    q->host_write = next;
    if (!write32(q, PVR_CCB_HOST_CONTROL, WRITE_OFFSET, next) ||
        !barrier(q, PVR_CCB_RELEASE) || !SS_STACK_CALL(pvr_ccb_ops.kick, q->ops.kick)(q->context, 0x0b00, 0) ||
        !barrier(q, PVR_CCB_DEVICE_COMPLETE)) return fail(q);
    *token = (struct pvr_ccb_token){q->epoch, slot->serial, old};
    return PVR_CCB_OK;
}

static inline uint32_t direct_read32(const volatile unsigned char *addr)
{
    /* Arm ARM B2.3 / Linux dma_rmb() (arch/arm64/include/asm/io.h readl):
     * DMB OSHLD orders Normal-NC READ_OFFSET load before later ring reuses. */
#if defined(__aarch64__)
    return a733_mmio_read32_dmb_oshld_after((uintptr_t)addr);
#else
    uint32_t v = *(const volatile uint32_t *)addr;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return v;
#endif
}
#ifdef SUNSTONE_GPU_FAST_TIMING
uint32_t pvr_ccb_direct_read_cursor(const struct pvr_ccb *q)
{
    return q->direct.control ? direct_read32(q->direct.control + READ_OFFSET) : UINT32_MAX;
}
#endif
static inline void direct_write32_release(volatile unsigned char *addr, uint32_t value)
{
    /* Arm ARM B2.3 / Linux drivers/gpu/drm/imagination/pvr_ccb.c dma_wmb():
     * DMB OSHST orders Normal-NC command/return stores before WRITE_OFFSET. */
#if defined(__aarch64__)
    a733_mmio_write32_dmb_oshst_before((uintptr_t)addr, value);
#else
    __atomic_thread_fence(__ATOMIC_RELEASE);
    *(volatile uint32_t *)addr = value;
#endif
}
static inline void direct_barrier(void)
{
    /* Arm ARM B2.3 / Linux wmb() (drivers/gpu/drm/imagination/pvr_ccb.c):
     * DSB SY completes Normal-NC WRITE_OFFSET before the Device-nGnRnE doorbell. */
#if defined(__aarch64__)
    a733_mmio_dsb_sy();
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}
static enum pvr_ccb_result direct_fault(struct pvr_ccb *q,unsigned reason,uint32_t read,unsigned line)
{
    q->failed_line=line;q->failed_read=read;q->failed_write=q->host_write;
    /* Error bit 11 selects raw KCCB failure; bits 10:4 retain the host
     * cursor and bits 3:0 the predicate. FAR retains the observed FW cursor. */
    pvr_gpu_crumb_fail(PVR_GPU_CRUMB_QUEUE,0x800u|(q->host_write<<4)|reason,line,read,PVR_GPU_CRUMB_HERE());
    return fail(q);
}
static enum pvr_ccb_result submit_direct(struct pvr_ccb *q,const void *command,uint64_t now,uint64_t deadline)
{
    enum pvr_ccb_result status=active(q);
    if (status!=PVR_CCB_OK) return status;
    if (!outside(q,command,PVR_CCB_COMMAND_BYTES) || !command_valid(command) || now<q->last_now) return PVR_CCB_INVALID;
    if (deadline<=now) return PVR_CCB_EXPIRED;
    q->last_now=now;
    const uint32_t mask=PVR_CCB_HOST_SLOTS-1;
    uint32_t read=direct_read32(q->direct.control+READ_OFFSET);
    /* Firmware may still expose the previous read offset. Never poll it;
     * retain one empty slot and return AGAIN when the sampled ring is full. */
    if (read>mask || ((read-q->host_read)&mask)>((q->host_write-q->host_read)&mask))
        return direct_fault(q,1,read,__LINE__);
    q->host_read=read;
    uint32_t old=q->host_write,next=(old+1)&mask;
    if (next==read || q->slots[old].state!=FREE) return PVR_CCB_AGAIN;
    if (q->serial==UINT64_MAX) return direct_fault(q,2,read,__LINE__);
    const unsigned char *source=__builtin_assume_aligned(command,8);
    volatile unsigned char *destination=q->direct.commands+old*PVR_CCB_COMMAND_BYTES;
    for (unsigned i=0;i<PVR_CCB_COMMAND_BYTES;i+=8) {
        uint64_t word;__builtin_memcpy(&word,source+i,8);*(volatile uint64_t *)(destination+i)=word;
    }
    *(volatile uint32_t *)(q->direct.returns+old*4)=0;
    /* Vendor pvr_ccb.c publication: command bytes reach Normal-NC before the
     * write-offset store (DMB OSHST), which completes before the MTS doorbell. */
    q->host_write=next;++q->serial;
#if defined(SUNSTONE_GPU_FAST_TIMING) && defined(__aarch64__)
    if (q->direct.span) q->direct.span->publication_before = gpu_dispatch_counter();
#endif
    direct_write32_release(q->direct.control+WRITE_OFFSET,next);
    direct_barrier();
    if (SS_STACK_CALL(pvr_gpu_service_config.job_kick, q->direct.doorbell)(q->direct.context)!=1) return direct_fault(q,3,read,__LINE__);
    return PVR_CCB_OK;
}
enum pvr_ccb_result pvr_ccb_submit_noreply(struct pvr_ccb *q,const void *command,uint64_t now,uint64_t deadline)
{
    if (q && q->direct.doorbell && !((uintptr_t)command&7)) return submit_direct(q,command,now,deadline);
    struct pvr_ccb_token token;
    enum pvr_ccb_result result=pvr_ccb_submit(q,command,now,deadline,&token);
    if (result==PVR_CCB_OK) q->slots[token.slot].state=FREE;
    return result;
}

enum pvr_ccb_result pvr_ccb_poll(struct pvr_ccb *q, uint64_t now)
{
    enum pvr_ccb_result status = active(q);
    if (status != PVR_CCB_OK) return status;
    if (now < q->last_now) return PVR_CCB_INVALID;
    q->last_now = now;
    if (!host_control(q) || !barrier(q, PVR_CCB_ACQUIRE)) return fail(q);
    for (unsigned i = 0; i < PVR_CCB_HOST_SLOTS; ++i) {
        struct pvr_ccb_slot *slot = &q->slots[i];
        if (slot->state != PENDING) continue;
        uint32_t value;
        if (!read32(q, PVR_CCB_RETURNS, i * 4, &value) || value & ~7u) return fail(q);
        if (value & 1) {
            slot->status = value;
            slot->state = DONE;
        } else if (now >= slot->deadline) return fail(q);
    }
    return PVR_CCB_OK;
}

enum pvr_ccb_result pvr_ccb_collect(struct pvr_ccb *q, struct pvr_ccb_token token, uint32_t *out)
{
    if (!outside(q, out, sizeof(*out)) ||
        (q->phase != PVR_CCB_ACTIVE && q->phase != PVR_CCB_FAILED && q->phase != PVR_CCB_RETIRED) ||
        token.epoch != q->epoch || !token.serial || token.slot >= PVR_CCB_HOST_SLOTS)
        return PVR_CCB_INVALID;
    struct pvr_ccb_slot *slot = &q->slots[token.slot];
    if (slot->state == FREE || slot->serial != token.serial) return PVR_CCB_INVALID;
    if (slot->state != DONE) return q->phase == PVR_CCB_ACTIVE ? PVR_CCB_AGAIN : PVR_CCB_FAULT;
    *out = slot->status;
    slot->state = FREE;
    return PVR_CCB_OK;
}

enum pvr_ccb_result pvr_ccb_settle(struct pvr_ccb *q, struct pvr_ccb_token token, uint32_t *out)
{
    enum pvr_ccb_result result = pvr_ccb_collect(q, token, out);
    if (result != PVR_CCB_AGAIN) return result;
    /* Still pending in an active queue: the firmware's read offset, sampled
     * by the last poll, shows whether it has consumed this slot. */
    const uint32_t mask = PVR_CCB_HOST_SLOTS - 1;
    const uint32_t queued = (q->host_write - token.slot) & mask, consumed = (q->host_read - token.slot) & mask;
    if (!consumed || consumed > queued) return PVR_CCB_AGAIN;
    q->slots[token.slot].state = FREE;
    *out = 0;
    return PVR_CCB_OK;
}

enum pvr_ccb_result pvr_ccb_receive(struct pvr_ccb *q, void *event)
{
    enum pvr_ccb_result status = active(q);
    if (status != PVR_CCB_OK) return status;
    if (!outside(q, event, PVR_CCB_COMMAND_BYTES)) return PVR_CCB_INVALID;
    uint32_t write, read;
    if (!control(q, PVR_CCB_FIRMWARE_CONTROL, PVR_CCB_FIRMWARE_SLOTS - 1, &write, &read) ||
        read != q->firmware_read) return fail(q);
    if (read == write) return PVR_CCB_AGAIN;
    if (!barrier(q, PVR_CCB_ACQUIRE) ||
        !SS_STACK_CALL(pvr_ccb_ops.read, q->ops.read)(q->context, PVR_CCB_FIRMWARE_COMMANDS, read * PVR_CCB_COMMAND_BYTES,
                     q->last_event, PVR_CCB_COMMAND_BYTES) || !command_valid(q->last_event)) return fail(q);
    uint32_t type = u32(q->last_event);
    uint32_t next = (read + 1) & (PVR_CCB_FIRMWARE_SLOTS - 1);
    /* Complete the payload read before releasing this slot to firmware. */
    if (!barrier(q, PVR_CCB_RELEASE) ||
        !write32(q, PVR_CCB_FIRMWARE_CONTROL, READ_OFFSET, next) ||
        !barrier(q, PVR_CCB_RELEASE)) return fail(q);
    q->firmware_read = next;
    memcpy(event, q->last_event, PVR_CCB_COMMAND_BYTES);
    if (type == (PVR_CCB_MAGIC | 109u) || type == (PVR_CCB_MAGIC | 112u)) {
        q->phase = PVR_CCB_FAILED;
        return PVR_CCB_RESTART;
    }
    return PVR_CCB_OK;
}

enum pvr_ccb_result pvr_ccb_abort(struct pvr_ccb *q)
{
    if (!a733_span_excl_nonempty(q, sizeof(*q)) || (q->phase != PVR_CCB_PREPARED &&
        q->phase != PVR_CCB_ACTIVE && q->phase != PVR_CCB_FAILED &&
        q->phase != PVR_CCB_RETIRED)) return PVR_CCB_INVALID;
    q->direct=(struct pvr_ccb_direct){0};
    return fail(q);
}

enum pvr_ccb_result pvr_ccb_retire(struct pvr_ccb *q)
{
    if (!a733_span_excl_nonempty(q, sizeof(*q)) || (q->phase != PVR_CCB_PREPARED &&
        q->phase != PVR_CCB_ACTIVE)) return PVR_CCB_INVALID;
    q->direct=(struct pvr_ccb_direct){0};
    q->phase = PVR_CCB_RETIRED;
    return PVR_CCB_OK;
}
