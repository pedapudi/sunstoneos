#ifdef SUNSTONE_GPU_TIMING
#include "gpu_queue_timing.h"
#endif
/* SPDX-License-Identifier: MIT
 * Identity decoding and register facts follow pvr_device.c, pvr_fw_startstop.c,
 * pvr_fw_mips.c and pvr_rogue_cr_defs.h.
 * Copyright (c) 2023 Imagination Technologies Ltd. See drivers/gpu/LICENSE.pvr.
 */
#include "a733_gpu_backend.h"
#include "sunstone_stack_callbacks.h"
#include "a733_range.h"
#include "a733_mmio.h"
#include "aarch64_device_memory.h"
#include "a733_mapping_check.h"
#include "a733_gpu_platform_native.h"
#include "pvr_gpu_crumb.h"
#include "pvr_internal.h"
#include "pvr_compute_queue.h"
#ifdef SUNSTONE_GPU_FAST_TIMING
#include "gpu_queue_dispatch_probe.h"
#endif
#ifdef SUNSTONE_GPU_NSI_PMU
#include "a733_gpu_nsi_pmu.h"
#endif

/* The first backend error records its statement in the breadcrumb record
 * (pvr_gpu_crumb.h, unit BACKEND) before the service sees the failure. */
#define fail(b, error) fail_at((b), (error), __LINE__, PVR_GPU_CRUMB_HERE())
static int fail_value_at(struct a733_gpu_backend *b, enum a733_gpu_backend_error error,
                         unsigned line, uint32_t value, const void *here)
{
    unsigned expected = 0;
    if (atomic_compare_exchange_strong_explicit(&b->error, &expected, error, memory_order_release, memory_order_relaxed))
        pvr_gpu_crumb_fail(PVR_GPU_CRUMB_BACKEND, error, line, value, here);
    return 0;
}
static int fail_at(struct a733_gpu_backend *b, enum a733_gpu_backend_error error,
                   unsigned line, const void *here)
{
    uint32_t value = ((uint32_t)b->phase & 0xffu) << 24 | (b->identity_step & 0xffu) << 16 |
        ((uint32_t)b->service->phase & 0xffu) << 8 | (b->service->control.phase & 0xffu);
    if ((b->phase == A733_GPU_BACKEND_POWERING || b->phase == A733_GPU_BACKEND_ISOLATED) && b->power) {
        const struct a733_gpu_platform *p = b->power;
        const uint32_t sub = p->phase == A733_GPU_PLATFORM_ADMIT
            ? (((uint32_t)p->supply_stage & 0xfu) << 4) | ((uint32_t)p->pmic.stage & 0xfu)
            : (((uint32_t)p->power.phase & 0x3u) << 6) | ((uint32_t)p->power.index & 0x3fu);
        value = ((uint32_t)b->phase & 0xffu) << 24 |
            (((uint32_t)p->phase & 0xfu) << 20) | (((uint32_t)p->power.error & 0xfu) << 16) |
            ((uint32_t)b->service->phase & 0xffu) << 8 | (sub & 0xffu);
    }
    return fail_value_at(b, error, line, value, here);
}
static int healthy(struct a733_gpu_backend *b)
{
    if (!b || !b->initialized || b->service->phase == PVR_GPU_SERVICE_FAILED ||
        atomic_load_explicit(&b->error, memory_order_acquire)) return 0;
    if (b->external.revoked && atomic_load_explicit(b->external.revoked, memory_order_acquire))
        return fail(b, A733_GPU_BACKEND_REVOKED);
    if (b->external.live && SS_STACK_CALL(a733_gpu_backend_external.live, b->external.live)(b->external.context) != 1)
        return fail(b, A733_GPU_BACKEND_REVOKED);
    return 1;
}
static int device_page(uintptr_t address)
{
    static const struct a733_mapping_rule device = {A733_MAPPING_READ_WRITE, 1,
        {{A733_MAIR_DEVICE_NGNRNE, A733_SH_ANY}}, 0, 1};
    return a733_mapping_check(aarch64_device_translate, address, address, &device);
}
static int device_pages(void)
{
    static const uintptr_t pages[] = {0x01800000, 0x01801000, 0x01803000, 0x0180a000, 0x0180f000, 0x03400000,
        A733_GPU_DRM_CTRL & ~UINT32_C(4095), A733_GPU_SMC0_GPU & ~UINT32_C(4095)};
    for (unsigned i = 0; i < sizeof(pages) / sizeof(*pages); ++i) {
        if (!device_page(pages[i]) || !device_page(pages[i] + 4092)) return 0;
    }
    return 1;
}
static int output_span(struct a733_gpu_backend *b, const void *p, size_t bytes, int service_output)
{
#ifdef SUNSTONE_A733_OS
    const size_t service_bytes = sizeof(*b->service);
#else
    /* The standalone worker places some backend output on its linked stack. */
    const size_t service_bytes = offsetof(struct pvr_gpu_service, worker_stack);
#endif
    if (!a733_span_excl_nonempty(p, bytes) || !a733_ranges_disjoint_nonempty(b, sizeof(*b), p, bytes) ||
        (b->external.revoked && !a733_ranges_disjoint_nonempty(b->external.revoked, sizeof(*b->external.revoked), p, bytes)) ||
        !a733_ranges_disjoint_nonempty(b->memory, sizeof(*b->memory), p, bytes) ||
        !a733_ranges_disjoint_nonempty(b->power, sizeof(*b->power), p, bytes) ||
        !a733_ranges_disjoint_nonempty(b->power->manager, sizeof(*b->power->manager), p, bytes) ||
        (!service_output && !a733_ranges_disjoint_nonempty(b->service, service_bytes, p, bytes)) ||
        !a733_ranges_disjoint_nonempty(b->service->config.firmware, b->service->config.firmware_bytes, p, bytes)) return 0;
    for (unsigned i = 0; i < 3 + PVR_FW_RESOURCE_COUNT; ++i) {
        const struct pvr_mips_buffer *buffer = i < 3 ? &b->memory->firmware[i] : &b->memory->resources[i - 3];
        if (!a733_ranges_disjoint_nonempty(buffer->storage.cpu, buffer->storage.bytes, p, bytes) ||
            !a733_ranges_disjoint_nonempty(buffer->pages, buffer->page_count * sizeof(uint64_t), p, bytes)) return 0;
    }
    /* Every page of the span must be writable Normal memory, write-back or
     * non-cacheable; the physical address is not compared. */
    static const struct a733_mapping_rule normal = {A733_MAPPING_WRITE, 2,
        {{A733_MAIR_NORMAL_WB, A733_SH_ANY}, {A733_MAIR_NORMAL_NC, A733_SH_ANY}}, 0, 0};
    return a733_mapping_check_pages(aarch64_device_translate, (uintptr_t)p, 0, bytes, &normal);
}
static int output(struct a733_gpu_backend *b, const void *p, size_t bytes)
{ return output_span(b, p, bytes, 0); }
static int now(void *context, uint64_t *out)
{
    struct a733_gpu_backend *b = context;
    if (!healthy(b)) return 0;
    if (!output(b, out, sizeof(*out))) return fail(b, A733_GPU_BACKEND_ACCESS);
    uint64_t time;
    if (!aarch64_device_cache_stride() || !a733_gpu_platform_native_now(NULL, &time) || time < b->last_now ||
        time < b->power->last_now || time < b->power->power.last_now)
        return fail(b, A733_GPU_BACKEND_CLOCK);
    b->last_now = time; *out = time;
    return 1;
}
static int before(struct a733_gpu_backend *b, uint64_t deadline)
{
    uint64_t time;
    return now(b, &time) && (time < deadline || fail(b, A733_GPU_BACKEND_CLOCK));
}
static int active(struct a733_gpu_backend *b)
{
    if (!healthy(b)) return 0;
    return (b->phase == A733_GPU_BACKEND_ACTIVE && b->power->phase == A733_GPU_PLATFORM_ON &&
            b->power->token && b->power->delegated) || fail(b, A733_GPU_BACKEND_STATE);
}
/* Every GPU register access is 32 bits wide. A 64-bit register is two
 * accesses, as the vendor host makes them (OSReadHWReg64 and
 * OSWriteHWReg64, osfunc.h:1086-1107) and as the qualified firmware-start
 * probe does (apps/gpu-power-id/fw-start.c): the high word read first, the
 * low word written first. A 64-bit register lies within one page. */
static int raw_read(struct a733_gpu_backend *b, uint32_t off, uint32_t width, uint64_t *out)
{
    if (!device_page(A733_GPU_REGISTERS + off)) return fail(b, A733_GPU_BACKEND_MAPPING);
    uintptr_t address = (uintptr_t)(A733_GPU_REGISTERS + off);
    if (width == 4) { *out = a733_mmio_read32_dsb_sy_both(address); return 1; }
    const uint64_t high = a733_mmio_read32_dsb_sy_both(address + 4);
    *out = high << 32 | a733_mmio_read32_dsb_sy_both(address);
    return 1;
}
static int raw_write(struct a733_gpu_backend *b, uint32_t off, uint32_t width, uint64_t value)
{
    if (!device_page(A733_GPU_REGISTERS + off)) return fail(b, A733_GPU_BACKEND_MAPPING);
    uintptr_t address = (uintptr_t)(A733_GPU_REGISTERS + off);
    a733_mmio_write32_dsb_sy_both(address, (uint32_t)value);
    if (width != 4) a733_mmio_write32_dsb_sy_both(address + 4, (uint32_t)(value >> 32));
    return 1;
}
static int power_begin(void *context, uint64_t deadline)
{
    struct a733_gpu_backend *b = context;
    if (!healthy(b)) return 0;
    if ((b->phase != A733_GPU_BACKEND_BOUND && b->phase != A733_GPU_BACKEND_ISOLATED) ||
        b->memory->phase != A733_GPU_MEMORY_OFFLINE || !before(b, deadline)) return fail(b, A733_GPU_BACKEND_STATE);
    b->deadline = deadline; b->identity = 0; b->identity_step = 0;
    b->recovering=0; b->recovery_write=0; b->recovery_reset=0;
    b->mode = (struct pvr_compute_mode){0};
    b->phase = A733_GPU_BACKEND_POWERING;
    sunstone_crumb(PVR_GPU_CRUMB_POWER_ON, 0);
    return a733_gpu_platform_begin(b->power, deadline) || fail(b, A733_GPU_BACKEND_POWER);
}
#ifdef SUNSTONE_A733_OS
static uint64_t next_wait(void *context,uint64_t now)
{
    struct a733_gpu_backend *b=context;
    struct a733_gpu_power *p=&b->power->power;
    if(p->phase!=A733_GPU_POWER_STARTING && p->phase!=A733_GPU_POWER_STOPPING)return 0;
    return a733_gpu_wait_until(&p->wait,now,p->deadline);
}
#endif
static int power_poll(void *context)
{
    struct a733_gpu_backend *b = context;
    if (!healthy(b)) return -1;
    if (!before(b, b->deadline)) return -1;
    if (b->phase == A733_GPU_BACKEND_POWERING) {
        int result = a733_gpu_platform_poll(b->power);
        if (!before(b, b->deadline)) return -1;
        if (result == 0) return 0;
        if (result != 1 || b->power->phase != A733_GPU_PLATFORM_ON || !b->power->token || !b->power->delegated)
            return fail(b, A733_GPU_BACKEND_POWER), -1;
        b->phase = A733_GPU_BACKEND_IDENTIFY;
        sunstone_crumb(PVR_GPU_CRUMB_IDENTITY, 0);
        return 0;
    }
    if (b->phase != A733_GPU_BACKEND_IDENTIFY || b->power->phase != A733_GPU_PLATFORM_ON ||
        !b->power->token || !b->power->delegated) return fail(b, A733_GPU_BACKEND_STATE), -1;
    uint64_t value;
    if (b->identity_step < 3) {
        if (b->identity_step == 0) {
            if (!raw_read(b, 0x20, 8, &value)) return -1;
            b->identity = value;
            b->identity_step = value >> 48 ? 3 : 1;
        } else if (b->identity_step == 1) {
            if (!raw_read(b, 0x20, 4, &value)) return -1;
            b->legacy_revision = (uint32_t)value; b->identity_step = 2;
        } else {
            if (!raw_read(b, 0x18, 4, &value)) return -1;
            b->identity = (uint64_t)((b->legacy_revision >> 16) & 255) << 48 |
                          (uint64_t)((b->legacy_revision >> 8) & 255) << 32 |
                          (uint64_t)((value >> 8) & 255) << 16 | (value & 255);
            b->identity_step = 3;
        }
        if (!before(b, b->deadline)) return -1;
        if (b->identity_step == 3 && b->identity != PVR_FW_A733_BVNC)
            return fail(b, A733_GPU_BACKEND_IDENTITY), -1;
        return 0;
    }
    if (b->identity_step == 3) {
        if (!raw_read(b, PVR_COMPUTE_MODE_SYSTEM, 4, &value) || !before(b, b->deadline)) return -1;
        if (!pvr_compute_mode_count(&b->mode, b->identity, b->power->token,
                                   b->service->epoch, (uint32_t)value))
            return fail(b, A733_GPU_BACKEND_COMPUTE_MODE), -1;
        b->identity_step = 4;
        return 0;
    }
    if (b->identity_step != 4 || !raw_read(b, PVR_COMPUTE_MODE_CAPABILITIES, 8, &value) ||
        !before(b, b->deadline)) return -1;
    if (!pvr_compute_mode_capabilities(&b->mode, value) ||
        !pvr_compute_mode_valid(&b->mode, b->identity, b->power->token, b->service->epoch))
        return fail(b, A733_GPU_BACKEND_COMPUTE_MODE), -1;
    b->phase = A733_GPU_BACKEND_ACTIVE; return 1;
}
static int compute_mode(void *context)
{
    struct a733_gpu_backend *b = context;
    if (!active(b)) return 0;
    return pvr_compute_mode_valid(&b->mode, b->identity, b->power->token, b->service->epoch) ||
        fail(b, A733_GPU_BACKEND_COMPUTE_MODE);
}

static int read_allowed(uint32_t off, uint32_t width, int stopping)
{
    if (!stopping) return (off == 0x100 && width == 8) || ((off == 0xa100 || off == 0x3800) && width == 4);
    return (off == 0x3870 && width == 8) || (width == 4 && (off == 0x8a8 || off == 0x3c8 || off == 0x1358 ||
        off == 0x1350 || off == 0x1320 || off == 0x1338 || off == 0x3898));
}
static int start_read(void *context, uint32_t off, uint32_t width, uint64_t *out)
{
    struct a733_gpu_backend *b = context;
    if (!active(b)) return 0;
    const struct pvr_gpu_start *s = &b->service->start;
    if (!read_allowed(off, width, 0) || !output(b, out, sizeof(*out)) || s->phase != PVR_GPU_START_RUNNING ||
        s->index >= s->count || s->steps[s->index].offset != off || s->steps[s->index].width != width)
        return fail(b, A733_GPU_BACKEND_ACCESS);
    if (!before(b, s->deadline)) return 0;
    uint64_t value;
    if (!raw_read(b, off, width, &value) || !before(b, s->deadline)) return 0;
    *out = value; return 1;
}
static int write_allowed(uint32_t off, uint32_t width, uint64_t value)
{
    if (width == 4 && value > UINT32_MAX) return 0;
    switch (off) {
    case 0xa100: return width == 4 && value == 0;
    case 0x100: return width == 8 && (value == UINT64_C(0xffeffffffffffc3d) || value == UINT64_C(0x00e7fffffffffc3d) ||
        value == UINT64_C(0xffeffe071ffffc3d) || value == UINT64_C(0x00e7fe071ffffc3d) || value == UINT64_C(0x100000000) || value == 0);
    case 0x3800: return width == 4 && (value & ~UINT64_C(0x1000003)) == 0x200000;
    case 0x38c0: return width == 8 && value == 0x8882af00;
    case 0x810: return width == 4 && value == 0x1cf80;
    case 0x818: return width == 8 && value == 0x1fc00001;
    case 0x858: return width == 8 && value == 1;
    case 0x828: return width == 8 && value == 0x1fc01001;
    case 0x838: return width == 8 && value == 0x1fc02001;
    case 0x820: case 0x860: case 0x830: case 0x840:
        return width == 8 && (value & 4095) == 12 && value >= 4096 && value < (UINT64_C(1) << 36) &&
            (value < 0x1fc00000 || value >= 0x1fc04000);
    case 0xb50: return width == 8 && value == 0;
    case 0x8c8: return width == 4 && value == 0;
    default: return 0;
    }
}
static int start_write(void *context, uint32_t off, uint32_t width, uint64_t value)
{
    struct a733_gpu_backend *b = context;
    if (!active(b)) return 0;
    const struct pvr_gpu_start *s = &b->service->start;
    if (!write_allowed(off, width, value) || s->phase != PVR_GPU_START_RUNNING || s->index >= s->count ||
        s->steps[s->index].offset != off || s->steps[s->index].width != width ||
        value != (s->steps[s->index].value | (off == 0x3800 ? s->slc_value & 2u : 0)))
        return fail(b, A733_GPU_BACKEND_ACCESS);
    return before(b, s->deadline) && raw_write(b, off, width, value) && before(b, s->deadline);
}
static int stop_read(void *context, uint32_t off, uint32_t width, uint64_t *out)
{
    struct a733_gpu_backend *b = context;
    if (!active(b)) return 0;
    const struct pvr_gpu_stop *s = &b->service->stop;
    int reset=off==0x100 && width==8 && s->unacknowledged && b->recovering &&
        b->service->phase==PVR_GPU_SERVICE_RECOVERING;
    if (reset && (!b->recovery_write || s->index>=s->count ||
        s->steps[s->index].value || s->steps[s->index].mask ||
        s->steps[s->index].kind!=0)) return fail(b,A733_GPU_BACKEND_ACCESS);
    if ((!read_allowed(off, width, 1) && !reset) || !output(b, out, sizeof(*out)) || s->phase != PVR_GPU_STOP_REGISTERS ||
        s->index >= s->count || s->steps[s->index].offset != off || s->steps[s->index].width != width)
        return fail(b, A733_GPU_BACKEND_ACCESS);
    if (!before(b, s->deadline)) return 0;
    uint64_t value;
    if (!raw_read(b, off, width, &value) || !before(b, s->deadline)) return 0;
    /* A completed read fences the exact reset write, as RGXResetSequence
     * does. Its returned bits are not a completion status. The deadline
     * check above must succeed before isolation can use this proof. */
    if (reset) {
        b->recovery_reset=1;
        sunstone_crumb(SUNSTONE_CRUMB_GPU_RECOVERY_RESET,b->service->config.compute_queue->timeline_serial);
    }
    *out = value; return 1;
}
static int stop_write(void *context, uint32_t off, uint32_t width, uint64_t value)
{
    struct a733_gpu_backend *b = context;
    if (!active(b)) return 0;
    const struct pvr_gpu_stop *s = &b->service->stop;
    int allowed = ((off == 0xb40 || off == 0xb30) && width == 4 && !value) ||
        (off == 0x8b0 && width == 4 && value == 1 && (s->irq_status & 1u)) ||
        (off==0x100 && width==8 && value==UINT64_C(0xffeffffffffffc3d) && s->unacknowledged &&
         b->recovering && b->service->phase==PVR_GPU_SERVICE_RECOVERING);
    if (!allowed || s->phase != PVR_GPU_STOP_REGISTERS || s->index >= s->count || s->steps[s->index].offset != off ||
        s->steps[s->index].width != width || s->steps[s->index].value != value) return fail(b, A733_GPU_BACKEND_ACCESS);
    if (!before(b,s->deadline) || !raw_write(b,off,width,value) || !before(b,s->deadline)) return 0;
    if (off==0x100) b->recovery_write=1;
    return 1;
}
static int control_live(struct a733_gpu_backend *b)
{
    return active(b) && ((b->service->control.phase >= PVR_GPU_CONTROL_SUBMIT_HEALTH &&
        b->service->control.phase <= PVR_GPU_CONTROL_READY && b->memory->phase == A733_GPU_MEMORY_PUBLISHED) ||
        fail(b, A733_GPU_BACKEND_STATE));
}
static int control_read(void *context, uint32_t off, uint32_t *out)
{
    struct a733_gpu_backend *b = context;
    if (!control_live(b)) return 0;
    if (off != 0x8a8 || !output(b, out, sizeof(*out))) return fail(b, A733_GPU_BACKEND_ACCESS);
    uint64_t value;
    if (!raw_read(b, off, 4, &value)) return 0;
    *out = (uint32_t)value; return 1;
}
static int control_write(void *context, uint32_t off, uint32_t value)
{
    struct a733_gpu_backend *b = context;
    if (!control_live(b)) return 0;
    if (off != 0x8b0 || value != 1) return fail(b, A733_GPU_BACKEND_ACCESS);
    return raw_write(b, off, 4, value);
}
#ifdef SUNSTONE_GPU_TIMING
static struct a733_gpu_backend *timing_backend;
static struct a733_gpu_backend *timing_live(void)
{
    struct a733_gpu_backend *b=timing_backend;
    /* COMPLETE also covers refused jobs and recovery faults. Diagnostics
     * must never wake a stopped device or turn a missing sample into a fault. */
    if(!b || !b->initialized || !b->service || !b->power || !b->memory ||
       !gpu_queue_timing_active() ||
       b->phase!=A733_GPU_BACKEND_ACTIVE || b->power->phase!=A733_GPU_PLATFORM_ON ||
       !b->power->token || !b->power->delegated || b->memory->phase!=A733_GPU_MEMORY_PUBLISHED ||
       b->service->phase!=PVR_GPU_SERVICE_READY || b->service->queue.phase!=PVR_CCB_ACTIVE ||
       b->recovering || atomic_load_explicit(&b->error,memory_order_acquire) ||
       (b->external.revoked && atomic_load_explicit(b->external.revoked,memory_order_acquire)) ||
       (b->external.live && SS_STACK_CALL(a733_gpu_backend_external.live, b->external.live)(b->external.context)!=1))return NULL;
    return b;
}
#ifdef SUNSTONE_GPU_NSI_PMU
static struct a733_gpu_nsi_pmu nsi_pmu;
static struct a733_gpu_nsi_record *nsi_active;
static uint64_t nsi_ticks(void *context)
{
    (void)context;uint64_t t;
    __asm__ volatile("isb; mrs %0, cntpct_el0":"=r"(t)::"memory");return t;
}
static int nsi_register(enum a733_gpu_nsi_register reg)
{ return reg==A733_NSI_ENABLE || reg==A733_NSI_CLEAR || reg==A733_NSI_CYCLE || reg==A733_NSI_READ || reg==A733_NSI_WRITE; }
static int nsi_read(void *context,enum a733_gpu_nsi_register reg,uint32_t *v)
{
    (void)context;
    if(!nsi_register(reg) || !device_page(UINT32_C(0x02020000)+reg))return 0;
    *v=a733_mmio_read32_dsb_sy_both(UINT32_C(0x02020000)+reg);return 1;
}
static int nsi_write(void *context,enum a733_gpu_nsi_register reg,uint32_t v)
{
    (void)context;
    if((reg!=A733_NSI_ENABLE && reg!=A733_NSI_CLEAR && reg!=A733_NSI_CYCLE) ||
       !device_page(UINT32_C(0x02020000)+reg))return 0;
    a733_mmio_write32_dsb_sy_both(UINT32_C(0x02020000)+reg,v);return 1;
}
static int nsi_clock_read(uintptr_t address,uint32_t *v)
{
    if(!device_page(address))return 0;
    *v=a733_mmio_read32_dsb_sy_both(address);return 1;
}
void a733_gpu_backend_nsi_sample(unsigned position,struct a733_gpu_nsi_record *r)
{
    if(!r)return;
    /* Cleanup remains permitted after a job failure while the GPU's existing
     * owner and its NSI counter ownership remain retained. No device power,
     * parent clock, reset or QoS operations are performed. */
    if(position==2){
        if(!nsi_pmu.owned)return;
        a733_gpu_nsi_end(&nsi_pmu,r);
        nsi_active=NULL;
        if(r->samples) {
            uint32_t oscillator,reference,peri0,peri_pattern0,peri_pattern1,de,pattern0,pattern1,gate;
            if(!nsi_clock_read(0x02002580,&r->clock_end_raw) || r->clock_end_raw!=r->clock_raw ||
               !nsi_clock_read(0x07090160,&oscillator) || oscillator!=r->oscillator_raw ||
               !nsi_clock_read(0x02002000,&reference) || reference!=r->reference_raw ||
               !nsi_clock_read(0x020020a0,&peri0) || peri0!=r->peri0_raw ||
               !nsi_clock_read(0x020020a8,&peri_pattern0) || peri_pattern0!=r->peri_pattern0_raw ||
               !nsi_clock_read(0x020020ac,&peri_pattern1) || peri_pattern1!=r->peri_pattern1_raw ||
               !nsi_clock_read(0x020022e0,&de) || de!=r->de_raw ||
               !nsi_clock_read(0x020022e8,&pattern0) || pattern0!=r->pattern0_raw ||
               !nsi_clock_read(0x020022ec,&pattern1) || pattern1!=r->pattern1_raw ||
               !nsi_clock_read(0x02002584,&gate) || gate!=r->gate_raw) {
                if(r->status!=A733_NSI_IO)r->status=A733_NSI_CLOCK;
            }
        }
        return;
    }
    if(!timing_live())return;
    if(position==1){a733_gpu_nsi_after_kick(&nsi_pmu,r);return;}
    if(position!=0)return;
    uint32_t oscillator,reference,peri0,peri_pattern0,peri_pattern1,de,pattern0,pattern1,clock;
    r->status=A733_NSI_CLOCK;
    uint32_t gate;
    if(!nsi_clock_read(0x07090160,&oscillator) || !nsi_clock_read(0x02002000,&reference) ||
       !nsi_clock_read(0x020020a0,&peri0) || !nsi_clock_read(0x020022e0,&de) ||
       !nsi_clock_read(0x020020a8,&peri_pattern0) || !nsi_clock_read(0x020020ac,&peri_pattern1) ||
       !nsi_clock_read(0x020022e8,&pattern0) || !nsi_clock_read(0x020022ec,&pattern1) ||
       !nsi_clock_read(0x02002580,&clock) || !nsi_clock_read(0x02002584,&gate) ||
       (gate&0x10001)!=0x10001)return;
    const uint32_t hz=a733_gpu_nsi_hz(oscillator,reference,peri0,peri_pattern0,peri_pattern1,de,pattern0,pattern1,clock);
    const struct a733_gpu_nsi_ops ops={nsi_read,nsi_write,nsi_ticks};
    a733_gpu_nsi_begin(&nsi_pmu,&ops,timing_backend,hz,clock,r);
    r->oscillator_raw=oscillator;r->reference_raw=reference;r->peri0_raw=peri0;
    r->peri_pattern0_raw=peri_pattern0;r->peri_pattern1_raw=peri_pattern1;
    r->de_raw=de;r->pattern0_raw=pattern0;r->pattern1_raw=pattern1;
    r->gate_raw=gate;
    if(nsi_pmu.owned)nsi_active=r;
}
#endif
void a733_gpu_backend_timing_sample(unsigned position)
{
    struct a733_gpu_backend *b=timing_live();
    if(!b || (position<2 && !gpu_queue_timing_kicking()))return;
    uint64_t begin,end,cr;
    __asm__ volatile("isb; mrs %0, cntpct_el0":"=r"(begin)::"memory");
    if(!raw_read(b,0x160,8,&cr))return;
    if((cr^(cr<<32))&(UINT64_C(1)<<63)) {
        if(!raw_read(b,0x160,8,&cr) || ((cr^(cr<<32))&(UINT64_C(1)<<63)))return;
    }
    __asm__ volatile("isb; mrs %0, cntpct_el0":"=r"(end)::"memory");
    gpu_queue_timing_cr(position,cr&UINT64_C(0xffffffffffff),begin,end);
}
/* All resources below are constructor-validated, retained Normal NC pages.
 * Read-only diagnostics never call adapters whose refusal latches a fault. */
int a733_gpu_backend_timing_state(struct gpu_queue_timing_state *s)
{
    struct a733_gpu_backend *b=timing_live();
    if(!b || !s || !b->power->ops.read)return 0;
    if(SS_STACK_CALL(a733_gpu_platform_ops.read, b->power->ops.read)(b->power->context,A733_GPU_CCU,0xe0,&s->pll_raw)==1)s->valid|=1u;
    if(SS_STACK_CALL(a733_gpu_platform_ops.read, b->power->ops.read)(b->power->context,A733_GPU_CCU,0xb20,&s->clock_raw)==1)s->valid|=2u;
    if(SS_STACK_CALL(a733_gpu_platform_ops.read, b->power->ops.read)(b->power->context,A733_GPU_CCU,0xb24,&s->bgr_raw)==1)s->valid|=4u;
    if(SS_STACK_CALL(a733_gpu_platform_ops.read, b->power->ops.read)(b->power->context,A733_GPU_CORE,0,&s->core_policy_raw)==1 &&
       SS_STACK_CALL(a733_gpu_platform_ops.read, b->power->ops.read)(b->power->context,A733_GPU_CORE,8,&s->core_status_raw)==1)s->valid|=8u;
    const struct pvr_fw_buffer *system=&b->memory->resources[PVR_FW_SYSTEM_DATA].storage;
    const struct pvr_fw_buffer *runtime=&b->memory->resources[PVR_FW_RUNTIME_CONFIG].storage;
    const struct pvr_fw_buffer *util=&b->memory->resources[PVR_FW_UTILIZATION].storage;
    if(system->cpu && system->bytes>=3576 && runtime->cpu && runtime->bytes>=16 &&
       !((uintptr_t)system->cpu&7) && !((uintptr_t)runtime->cpu&3)) {
        const volatile uint32_t *sy=system->cpu,*rt=runtime->cpu;
        s->fw_flags_raw=sy[0];s->fw_power_raw=sy[2];
        s->fw_apm_latency_ms=rt[0];s->fw_apm_flags=rt[1];s->fw_apm_persistent=rt[2];s->fw_core_hz=rt[3];
        s->firmware_idle_start_raw=*(const volatile uint64_t *)((const unsigned char *)system->cpu+3568);
        __asm__ volatile("dmb oshld":::"memory");s->valid|=16u;
    }
    if(util->cpu && util->bytes>=10280 && !((uintptr_t)util->cpu&7)) {
        const volatile uint32_t *u32=(const volatile uint32_t *)((const unsigned char *)util->cpu+10240);
        const volatile uint64_t *u64=(const volatile uint64_t *)((const unsigned char *)util->cpu+10248);
        uint64_t before=u64[0];
        __asm__ volatile("dmb oshld":::"memory");
        s->utilization_sequence=u32[0];s->utilization_flags=u32[1];
        for(unsigned i=0;i<3;++i)s->utilization_raw[i]=u64[i+1];
        __asm__ volatile("dmb oshld":::"memory");s->utilization_last_raw=u64[0];
        if(before==s->utilization_last_raw)s->valid|=32u;
    }
    uint64_t sidekick,slc;
    if(raw_read(b,0x3c8,4,&sidekick) && raw_read(b,0x3898,4,&slc)) {
        s->sidekick_idle_raw=(uint32_t)sidekick;s->slc_idle_raw=(uint32_t)slc;s->valid|=64u;
    }
    s->driver_hz=b->service->config.state.gpu_clock_hz;
    s->driver_uv=b->power->perf.enabled?b->power->perf.current_uv:A733_GPU_SUPPLY_UV;
    /* Startup readback retained under its original provider borrow. These
     * are immutable consumer bytes, not a fresh transaction or analog voltage. */
    const struct a733_pmic_consumer *pm=&b->power->pmic;
    s->pmic_observed=b->power->pmic_observed;s->pmic_rail_id=pm->rail.id;s->pmic_request_id=pm->request.id;
    s->pmic_selector_raw=pm->snapshot.selector;s->pmic_enable_raw=pm->snapshot.enable;
    s->pmic_programmed_uv=pm->snapshot.programmed_uv;
    s->pmic_retained=s->pmic_observed && pm->self==pm && !pm->failed && pm->rail.id && pm->request.id &&
        pm->rail.owner==pm->config.owner && pm->request.owner==pm->config.owner &&
        pm->config.provider==pm->sealed.provider && pm->config.owner==pm->sealed.owner &&
        pm->request.lifetime.provider==pm->config.lifetime.provider &&
        pm->request.lifetime.identity==pm->config.lifetime.identity &&
        ((pm->rail.shared|pm->rail.exclusive)&A733_RAIL_BIT(A733_RAIL_DCDC4)) &&
        pm->snapshot.rail==A733_RAIL_DCDC4 && !pm->snapshot.page_before && !pm->snapshot.page_after &&
        pm->snapshot.chip==3 && !pm->snapshot.revision && pm->snapshot.enabled==1 && pm->snapshot.decoded==1 &&
        (pm->snapshot.enable&8) && pm->snapshot.programmed_uv==500000+10000*(pm->snapshot.selector&127);
    return 1;
}

#endif
static int job_irq_ack(void *context)
{
    (void)context;
    /* Device mapping was checked once by device_pages() at construction.
     * Service sealing prevents this callback crossing power retirement. */
    a733_mmio_write32_dsb_sy_after(A733_GPU_REGISTERS+0x8b0,1);
    return 1;
}
static int job_now(void *context,uint64_t *out)
{ (void)context; return a733_gpu_platform_native_now(NULL,out); }
static int job_kick(void *context)
{
#ifdef SUNSTONE_GPU_FAST_TIMING
    struct a733_gpu_backend *b = context;
    struct pvr_ccb_doorbell_span *span = b->service->queue.direct.span;
    if (span) span->before = gpu_dispatch_counter();
#else
    (void)context;
#endif
    /* The native constructor admits this device page once. Direct admission
     * and every power transition share the context's transport lock. */
    a733_mmio_write32_dsb_sy_after(A733_GPU_REGISTERS+0xb00,0);
#ifdef SUNSTONE_GPU_FAST_TIMING
    if (span) span->after = gpu_dispatch_counter();
#endif
    return 1;
}
#ifdef SUNSTONE_GPU_FAST_TIMING
static int job_probe_sample(void *context, struct gpu_queue_dispatch_probe *probe, unsigned after)
{
    struct a733_gpu_backend *b = context;
    if (b->phase != A733_GPU_BACKEND_ACTIVE || b->power->phase != A733_GPU_PLATFORM_ON ||
        !b->power->token || !b->power->delegated || b->memory->phase != A733_GPU_MEMORY_PUBLISHED ||
        b->service->phase != PVR_GPU_SERVICE_READY || b->service->queue.phase != PVR_CCB_ACTIVE ||
        b->recovering || atomic_load_explicit(&b->error, memory_order_acquire) ||
        (b->external.revoked && atomic_load_explicit(b->external.revoked, memory_order_acquire))) return 0;
    const struct pvr_fw_buffer *sys = &b->memory->resources[PVR_FW_SYSTEM_DATA].storage;
    const struct pvr_fw_buffer *os = &b->memory->resources[PVR_FW_OS_DATA].storage;
    const struct pvr_fw_buffer *cfg = &b->memory->resources[PVR_FW_RUNTIME_CONFIG].storage;
    const struct pvr_fw_buffer *util = &b->memory->resources[PVR_FW_UTILIZATION].storage;
    if (sys->bytes < 12 || os->bytes < 572 || cfg->bytes < 16 || util->bytes < 10244)
        return 0;
    struct gpu_dispatch_state *state = after ? &probe->after : &probe->before;
    /* The queues hold the power lease and the transport lock. Read the
     * constructor-admitted SIDEKICK page with its existing 32-bit accesses. */
    if (!raw_read(b, 0x8, 8, &state->clock_status)) return 0;
    uint64_t cr;
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        state->timer_before = gpu_dispatch_counter();
        if (!raw_read(b, 0x160, 8, &cr)) return 0;
        state->timer_after = gpu_dispatch_counter();
        if (!((cr ^ (cr << 32)) & (UINT64_C(1) << 63))) break;
        if (attempt == 1) return 0;
    }
    state->timer = cr & UINT64_C(0xffffffffffff);
    const volatile uint32_t *sy = sys->cpu, *od = os->cpu, *rt = cfg->cpu;
    state->power_state = sy[2];
    state->executed = od[142];
    const volatile uint32_t *sequence = (const volatile uint32_t *)((const unsigned char *)util->cpu + 10240);
    const uint32_t seq = *sequence;
    __asm__ volatile("dmb oshld" ::: "memory");
    const volatile uint64_t *corr = (const volatile uint64_t *)util->cpu + (seq & 255u) * 5;
    if (after)
        return seq == probe->correlation_sequence && rt[0] == probe->apm_latency_ms && rt[3] == probe->clock_hz;
    probe->correlation_sequence = seq;
    probe->correlation_os = corr[0];
    probe->correlation_cr = corr[2];
    probe->correlation_scale = corr[3];
    probe->apm_latency_ms = rt[0];
    probe->clock_hz = rt[3];
    __asm__ volatile("dmb oshld" ::: "memory");
    return seq && seq == *sequence && probe->clock_hz && probe->correlation_scale;
}
#endif
static int kick(void *context, uint32_t off, uint32_t value)
{
    struct a733_gpu_backend *b = context;
    if (!control_live(b)) return 0;
    if (off != 0xb00 || value != 0 || b->memory->phase != A733_GPU_MEMORY_PUBLISHED)
        return fail(b, A733_GPU_BACKEND_ACCESS);
#ifdef SUNSTONE_GPU_TIMING
    timing_backend=b;
    a733_gpu_backend_timing_sample(0);
    if(gpu_queue_timing_kicking())gpu_queue_timing_state_sample(0);
    gpu_queue_timing_stamp(GPU_TIMING_KICK_BEGIN);
#endif
    int result=raw_write(b, off, 4, value);
#ifdef SUNSTONE_GPU_TIMING
    gpu_queue_timing_stamp(GPU_TIMING_KICK_END);
    a733_gpu_backend_timing_sample(1);
#endif
    return result;
}
static int memory_result(struct a733_gpu_backend *b, int result)
{ return result || fail(b, A733_GPU_BACKEND_MEMORY); }
static int queue_read(void *context, enum pvr_ccb_region region, uint32_t off, void *out, size_t bytes)
{
    struct a733_gpu_backend *b = context;
    if (!healthy(b)) return 0;
    const struct pvr_ccb *q = &b->service->queue;
    /* Receive retains its event in queue-owned storage before acknowledging
     * the firmware slot. Only this exact destination can overlap service state. */
    int queue_event = region == PVR_CCB_FIRMWARE_COMMANDS && bytes == PVR_CCB_COMMAND_BYTES &&
        out == q->last_event && q->phase == PVR_CCB_ACTIVE && q->context == b && q->ops.read == queue_read &&
        q->firmware_read < PVR_CCB_FIRMWARE_SLOTS && off == q->firmware_read * PVR_CCB_COMMAND_BYTES;
    return (output_span(b, out, bytes, queue_event) || fail(b, A733_GPU_BACKEND_ACCESS)) &&
        memory_result(b, a733_gpu_memory_read(b->memory, region, off, out, bytes));
}
static int queue_write(void *context, enum pvr_ccb_region region, uint32_t off, const void *in, size_t bytes)
{
    struct a733_gpu_backend *b = context;
    return healthy(b) && memory_result(b, a733_gpu_memory_write(b->memory, region, off, in, bytes));
}
static int barrier(void *context, enum pvr_ccb_barrier operation)
{ struct a733_gpu_backend *b = context; return healthy(b) && memory_result(b, a733_gpu_memory_barrier(b->memory, operation)); }
/* sunxi_secure_config (sunxi_platform.c:964-979), which the vendor host
 * calls on every power-on just before RGXStart (rgxpower.c:865-889): 2 to
 * the SMC0 word, then 0 to drm_ctrl. Each is read back, as the qualified
 * firmware-start probe does (apps/gpu-power-id/fw-start.c, fws_rows). The
 * read-backs are recorded, not required: on the board the non-secure CPU
 * reads the SMC0 word as 0 before and after the write. */
static int secure_configuration(struct a733_gpu_backend *b)
{
    if (!device_page(A733_GPU_SMC0_GPU) || !device_page(A733_GPU_DRM_CTRL))
        return fail(b, A733_GPU_BACKEND_MAPPING);
    a733_mmio_write32_dsb_sy_both(A733_GPU_SMC0_GPU, 2);
    b->secure_smc0 = a733_mmio_read32_dsb_sy_both(A733_GPU_SMC0_GPU);
    a733_mmio_write32_dsb_sy_both(A733_GPU_DRM_CTRL, 0);
    b->secure_drm = a733_mmio_read32_dsb_sy_both(A733_GPU_DRM_CTRL);
    sunstone_crumb(PVR_GPU_CRUMB_SECURE, (b->secure_smc0 & 0xffu) << 8 | (b->secure_drm & 0xffu));
    return 1;
}
/* The first timer correlation, before the firmware starts, as the vendor
 * host makes one on power-on (_RGXMakeTimeCorrData, rgxtimecorr.c:271-343)
 * and as the qualified probe does before its start (apps/gpu-power-id/
 * fw-start.c, timer_record): RGX_CR_TIMER, read again when its copy of bit
 * 31 in bit 63 differs, bits 47:0; the OS time in ns; then the record and
 * its sequence word through a733_gpu_memory_clock at the published rate. */
static int timer_correlation(struct a733_gpu_backend *b)
{
    uint64_t cr, us;
    unsigned reads = 1;
    sunstone_crumb(PVR_GPU_CRUMB_TIMER_READ, 0);
    if (!raw_read(b, 0x160, 8, &cr)) return 0;
    if ((cr ^ (cr << 32)) & (UINT64_C(1) << 63)) {
        reads = 2;
        if (!raw_read(b, 0x160, 8, &cr) || ((cr ^ (cr << 32)) & (UINT64_C(1) << 63)))
            return fail(b, A733_GPU_BACKEND_CLOCK);
    }
    if (!now(b, &us) || us > UINT64_MAX / 1000 ||
        !memory_result(b, a733_gpu_memory_clock(b->memory, b->service->config.state.gpu_clock_hz, us * 1000,
                                                cr & UINT64_C(0xffffffffffff)))) return 0;
    sunstone_crumb(PVR_GPU_CRUMB_TIMER, reads);
    return 1;
}
/* The start's first step, before any start register write, in the probe's
 * order: the shared memory becomes device-visible, then the timer
 * correlation and the secure configuration. */
static int publish(void *context)
{
    struct a733_gpu_backend *b = context;
    if (!active(b)) return 0;
    sunstone_crumb(PVR_GPU_CRUMB_PUBLISH, 0);
    return memory_result(b, a733_gpu_memory_publish(b->memory)) && timer_correlation(b) &&
        secure_configuration(b);
}
static int started(void *context, uint32_t *out)
{
    struct a733_gpu_backend *b = context;
    return active(b) && (output(b, out, sizeof(*out)) || fail(b, A733_GPU_BACKEND_ACCESS)) &&
        memory_result(b, a733_gpu_memory_started(b->memory, out));
}
static int compat(void *context, uint32_t off, void *out, size_t bytes)
{
    struct a733_gpu_backend *b = context;
    if (!active(b)) return 0;
    const struct pvr_gpu_control *c = &b->service->control;
    /* The controller first polls an external byte, then copies the complete
     * record into its own storage. Admit only that exact service destination;
     * all other ownership and writable-mapping checks still apply. */
    int record = !off && bytes == sizeof(c->compatibility) && out == c->compatibility &&
        b->service->phase == PVR_GPU_SERVICE_CHECKING && c->phase == PVR_GPU_CONTROL_COMPAT &&
        c->context == b && c->queue == &b->service->queue;
    return (output_span(b, out, bytes, record) || fail(b, A733_GPU_BACKEND_ACCESS)) &&
        memory_result(b, a733_gpu_memory_compat(b->memory, off, out, bytes));
}
/* The firmware's executed kernel-command count, into one of the count
 * fields of the controller or of the MMU-cache command; the open firmware writes no return word for
 * the health command (board-session-20261025-18), so the controller judges
 * it by this count. */
static int executed(void *context, uint32_t *out)
{
    struct a733_gpu_backend *b = context;
    if (!control_live(b)) return 0;
    const struct pvr_gpu_control *c = &b->service->control;
    const struct pvr_gpu_flush *f = &b->service->flush;
    if (out != &c->executed_before && out != &c->executed_after &&
        out != &f->executed_before && out != &f->executed_after) return fail(b, A733_GPU_BACKEND_ACCESS);
    uint32_t count;
    if (!memory_result(b, a733_gpu_memory_executed(b->memory, &count))) return 0;
    *out = count; return 1;
}
static int sync_read(void *context, uint32_t *out)
{
    struct a733_gpu_backend *b = context;
    if (!active(b) || !(output(b,out,sizeof(*out)) || fail(b,A733_GPU_BACKEND_ACCESS))) return 0;
    uint32_t ack;
    if (!memory_result(b,a733_gpu_memory_sync_read(b->memory,&ack))) return 0;
    /* The firmware can acknowledge a denied power transition. The board
     * driver independently requires POW_OFF before hardware teardown. */
    if (ack) {
        unsigned phase=b->service->stop.phase;
        uint32_t state;
        if (ack!=1 || (phase!=PVR_GPU_STOP_WAIT_IDLE && phase!=PVR_GPU_STOP_WAIT_OFF))
            return fail(b,A733_GPU_BACKEND_STATE);
        if (!memory_result(b,a733_gpu_memory_power_state(b->memory,&state))) return 0;
        if (state!=(phase==PVR_GPU_STOP_WAIT_IDLE ? 2u : 0u))
            return fail(b,A733_GPU_BACKEND_STATE);
    }
    *out=ack; return 1;
}
static int sync_write(void *context, uint32_t value)
{
    struct a733_gpu_backend *b = context;
    if (!active(b)) return 0;
    return memory_result(b, a733_gpu_memory_sync_write(b->memory, value));
}
#ifdef PVR_GPU_PERFORMANCE
static int performance_live(struct a733_gpu_backend *b)
{
    return active(b) && b->power->perf.enabled && b->service->phase==PVR_GPU_SERVICE_READY &&
        b->service->performance.ticket;
}
static int clock_sync_write(void *context,uint32_t value)
{
    struct a733_gpu_backend *b=context;
    const unsigned phase=b->service->performance.clock.phase;
    return performance_live(b) && !value &&
        (phase==PVR_GPU_CLOCK_CLEAR_IDLE || phase==PVR_GPU_CLOCK_CLEAR_CANCEL) &&
        memory_result(b,a733_gpu_memory_sync_write(b->memory,0));
}
static int clock_sync_read(void *context,uint32_t *out)
{
    struct a733_gpu_backend *b=context;
    const unsigned phase=b->service->performance.clock.phase;
    return performance_live(b) && (phase==PVR_GPU_CLOCK_WAIT_IDLE || phase==PVR_GPU_CLOCK_WAIT_CANCEL) &&
        output(b,out,sizeof(*out)) && memory_result(b,a733_gpu_memory_sync_read(b->memory,out));
}
static int clock_power_state(void *context,uint32_t *out)
{
    struct a733_gpu_backend *b=context;
    return performance_live(b) && b->service->performance.clock.phase==PVR_GPU_CLOCK_WAIT_IDLE &&
        output(b,out,sizeof(*out)) && memory_result(b,a733_gpu_memory_power_state(b->memory,out));
}
static int clock_publish(void *context,uint32_t hz)
{
    struct a733_gpu_backend *b=context;
    if(!performance_live(b) || b->service->performance.clock.phase!=PVR_GPU_CLOCK_PUBLISH ||
        hz!=b->power->perf.current_hz)return fail(b,A733_GPU_BACKEND_STATE);
    uint64_t cr,us;
    if(!raw_read(b,0x160,8,&cr))return 0;
    if((cr^(cr<<32))&(UINT64_C(1)<<63)) {
        if(!raw_read(b,0x160,8,&cr) || ((cr^(cr<<32))&(UINT64_C(1)<<63)))
            return fail(b,A733_GPU_BACKEND_CLOCK);
    }
    if(!now(b,&us) || us>UINT64_MAX/1000 ||
        !memory_result(b,a733_gpu_memory_clock(b->memory,hz,us*1000,cr&UINT64_C(0xffffffffffff))))return 0;
    /* Future healthy OPEN serializes this selected rate before firmware start. */
    b->service->config.state.gpu_clock_hz=hz;b->power->perf.selected_hz=hz;
    return 1;
}
static int performance_begin(void *context,enum a733_perf_action a,uint32_t value,uint64_t deadline)
{
    struct a733_gpu_backend *b=context;
    if(!performance_live(b) || (a!=A733_PERF_READ && b->service->performance.clock.phase!=PVR_GPU_CLOCK_HELD))
        return 0;
    return a733_gpu_platform_performance_begin(b->power,a,value,deadline);
}
static int performance_poll(void *context,struct a733_perf_point *point)
{
    struct a733_gpu_backend *b=context;
    if(!performance_live(b) || !output(b,point,sizeof(*point)))return -1;
    int r=a733_gpu_platform_performance_poll(b->power);
    if(r==1)*point=(struct a733_perf_point){b->power->perf.current_hz/1000000,b->power->perf.current_uv/1000};
    return r;
}
static uint32_t performance_rate(void *context)
{
    struct a733_gpu_backend *b=context;
    return performance_live(b) ? b->power->perf.current_hz : 0;
}
#endif
static int event(void *context, const unsigned char command[PVR_CCB_COMMAND_BYTES])
{
    struct a733_gpu_backend *b = context;
    if (!active(b)) return 0;
    if (b->external.event && SS_STACK_CALL(a733_gpu_backend_external.event, b->external.event)(b->external.context, command)) return 1;
    /* No owner took the event: the record names it, the low byte of its
     * type and the low 24 bits of its first payload word. */
    return fail_value_at(b, A733_GPU_BACKEND_EVENT, __LINE__,
        (pvr_get32(command) & 0xffu) << 24 | (pvr_get32(command + 8) & 0xffffffu), PVR_GPU_CRUMB_HERE());
}
static int isolate(void *context)
{
    struct a733_gpu_backend *b = context;
    if (!active(b)) return 0;
#ifdef SUNSTONE_GPU_NSI_PMU
    /* IA6 belongs to GPU_TOP in the vendor device tree. Restore its counter
     * before domain teardown; recovered completion is posted after power-off. */
    if(nsi_active) {
        nsi_active->status=A733_NSI_IO;
        a733_gpu_backend_nsi_sample(2,nsi_active);
    }
#endif
    uint64_t deadline = b->service->stop.deadline;
    if (b->service->stop.phase != PVR_GPU_STOP_ISOLATE ||
        (b->service->stop.unacknowledged && (!b->recovering || !b->recovery_reset)) || !before(b, deadline) ||
        (b->external.isolate ?
         SS_STACK_CALL(a733_gpu_backend_external.isolate, b->external.isolate)(b->external.context, b->power, deadline) != 1 :
         !a733_gpu_platform_off_begin(b->power, deadline)))
        return fail(b, A733_GPU_BACKEND_ISOLATION);
    if (!b->external.isolate) return 1;
    if (b->power->phase != A733_GPU_PLATFORM_OFF || b->power->token || b->power->delegated || !before(b, deadline))
        return fail(b, A733_GPU_BACKEND_ISOLATION);
    if (!memory_result(b, a733_gpu_memory_reclaim(b->memory)) || !before(b, deadline)) return 0;
    b->phase = A733_GPU_BACKEND_ISOLATED; return 1;
}
static int isolate_poll(void *context)
{
    struct a733_gpu_backend *b = context;
    if (!healthy(b)) return -1;
    uint64_t deadline=b->service->stop.deadline;
    if (b->phase!=A733_GPU_BACKEND_ACTIVE || b->service->stop.phase!=PVR_GPU_STOP_ISOLATE ||
        !b->service->stop.isolation_started || !before(b,deadline))
        return fail(b,A733_GPU_BACKEND_ISOLATION), -1;
    int result=a733_gpu_platform_off_poll(b->power);
    if (result!=0 && result!=1) return fail(b,A733_GPU_BACKEND_ISOLATION), -1;
    if (!before(b,deadline)) return -1;
    if (!result) return 0;
    if (b->power->phase!=A733_GPU_PLATFORM_OFF || b->power->token || b->power->delegated)
        return fail(b,A733_GPU_BACKEND_ISOLATION), -1;
    if (!memory_result(b,a733_gpu_memory_reclaim(b->memory)) || !before(b,deadline)) return -1;
    b->phase=A733_GPU_BACKEND_ISOLATED;
    return 1;
}
static int irq_mask(void *context)
{
    struct a733_gpu_backend *b = context;
    /* Masking remains available after a worker fault. It does not access GPU
     * registers or release resources and runs under service IRQ serialization. */
    if (!b || !b->initialized) return 0;
    if (!device_page(A733_GPU_GICD)) return fail(b, A733_GPU_BACKEND_MAPPING);
    return gicv3_spi_mask(&b->irq) || fail(b, A733_GPU_BACKEND_INTERRUPT);
}
static int recovery_begin(void *context,uint64_t *limit)
{
    struct a733_gpu_backend *b=context;
    if (!active(b) || !limit || !output(b,limit,sizeof(*limit)) || !b->service->config.compute_queue ||
        b->service->phase!=PVR_GPU_SERVICE_READY || !b->external.recovery_limit || b->recovering ||
        b->service->irq_fault || b->memory->phase!=A733_GPU_MEMORY_PUBLISHED) return 0;
    uint64_t end=SS_STACK_CALL(a733_gpu_backend_external.recovery_limit, b->external.recovery_limit)(b->external.context);
    if (!end || end<=b->last_now) return 0;
    b->recovering=1; b->recovery_write=0; b->recovery_reset=0; *limit=end;
    return 1;
}
static int irq_rearm(void *context)
{
    struct a733_gpu_backend *b = context;
    if (!healthy(b)) { (void)irq_mask(b); return -1; }
    if (!device_page(A733_GPU_GICD)) return fail(b, A733_GPU_BACKEND_MAPPING), -1;
    int result = gicv3_spi_rearm(&b->irq);
    if (result < 0) fail(b, A733_GPU_BACKEND_INTERRUPT);
    return result;
}
static int free_allocate(void *context, uint64_t epoch, uint64_t owner, uint64_t token,
                         unsigned slot, struct pvr_free_list_page *out)
{
    struct a733_gpu_backend *b = context;
    if (!healthy(b)) return -1;
    return SS_STACK_CALL(a733_gpu_backend.free_list_ops.allocate, b->free_list_ops.allocate)(b->free_list_context, epoch, owner, token, slot, out);
}
static int free_page(void *context, const struct pvr_free_list_page *page)
{ struct a733_gpu_backend *b = context; return healthy(b) ? SS_STACK_CALL(a733_gpu_backend.free_list_ops.publish_page, b->free_list_ops.publish_page)(b->free_list_context, page) : 0; }
static int free_read(void *context, uint64_t token, enum pvr_free_list_memory memory,
                     uint32_t off, void *out, size_t bytes)
{
    struct a733_gpu_backend *b = context;
    return healthy(b) ? SS_STACK_CALL(a733_gpu_backend.free_list_ops.read, b->free_list_ops.read)(b->free_list_context, token, memory, off, out, bytes) : 0;
}
static int free_write(void *context, uint64_t token, enum pvr_free_list_memory memory,
                      uint32_t off, const void *in, size_t bytes)
{
    struct a733_gpu_backend *b = context;
    return healthy(b) ? SS_STACK_CALL(a733_gpu_backend.free_list_ops.write, b->free_list_ops.write)(b->free_list_context, token, memory, off, in, bytes) : 0;
}
static int free_publish(void *context, uint64_t token, enum pvr_free_list_memory memory,
                        uint32_t off, size_t bytes)
{
    struct a733_gpu_backend *b = context;
    return healthy(b) ? SS_STACK_CALL(a733_gpu_backend.free_list_ops.publish, b->free_list_ops.publish)(b->free_list_context, token, memory, off, bytes) : 0;
}
static int free_recover(void *context, uint64_t token)
{ struct a733_gpu_backend *b = context; return healthy(b) ? SS_STACK_CALL(a733_gpu_backend.free_list_ops.recover_targets, b->free_list_ops.recover_targets)(b->free_list_context, token) : 0; }
int a733_gpu_backend_bind(struct a733_gpu_backend *b, struct pvr_gpu_service *s,
    struct pvr_gpu_service_config *c, struct a733_gpu_memory *m, struct a733_gpu_platform *p,
    const struct a733_gpu_backend_external *external)
{
    if (!b || !s || !c || !m || !p || !external || b->phase != A733_GPU_BACKEND_NEW ||
        s->initialized || m->phase != A733_GPU_MEMORY_OFFLINE || !p->initialized || !p->manager ||
        p->phase != A733_GPU_PLATFORM_NEW || c->state.gpu_clock_hz != A733_GPU_INITIAL_HZ ||
        c->state.bvnc != PVR_FW_A733_BVNC || !a733_span_excl_nonempty(c->firmware, c->firmware_bytes)) return 0;
    if (c->free_lists.count && (!c->free_lists.ops.allocate || !c->free_lists.ops.publish_page ||
        !c->free_lists.ops.read || !c->free_lists.ops.write || !c->free_lists.ops.publish ||
        !c->free_lists.ops.recover_targets)) return 0;
    const void *objects[] = {b, s, c, m, p, p->manager, external};
    const size_t sizes[] = {sizeof(*b), sizeof(*s), sizeof(*c), sizeof(*m), sizeof(*p), sizeof(*p->manager), sizeof(*external)};
    if (external->revoked) {
        static const struct a733_mapping_rule write_back = {A733_MAPPING_READ, 1,
            {{A733_MAIR_NORMAL_WB, A733_SH_ANY}}, 0, 0};
        if ((uintptr_t)external->revoked % _Alignof(atomic_uint) ||
            !a733_mapping_check(aarch64_device_translate, (uintptr_t)external->revoked, 0, &write_back) ||
            !a733_ranges_disjoint_nonempty(external->revoked, sizeof(*external->revoked), c->firmware, c->firmware_bytes)) return 0;
        for (unsigned i = 0; i < 7; ++i)
            if (!a733_ranges_disjoint_nonempty(external->revoked, sizeof(*external->revoked), objects[i], sizes[i])) return 0;
    }
    for (unsigned i = 0; i < 7; ++i) {
        if (!a733_ranges_disjoint_nonempty(objects[i], sizes[i], c->firmware, c->firmware_bytes)) return 0;
        for (unsigned j = 0; j < i; ++j) if (!a733_ranges_disjoint_nonempty(objects[i], sizes[i], objects[j], sizes[j])) return 0;
    }
    for (unsigned i = 0; i < 3 + PVR_FW_RESOURCE_COUNT; ++i) {
        const struct pvr_mips_buffer *a = i < 3 ? &c->firmware_buffers[i] : &c->resources[i - 3];
        const struct pvr_mips_buffer *d = i < 3 ? &m->firmware[i] : &m->resources[i - 3];
        if (a->storage.cpu != d->storage.cpu || a->storage.bytes != d->storage.bytes || a->pages != d->pages || a->page_count != d->page_count) return 0;
        if (external->revoked && (!a733_ranges_disjoint_nonempty(external->revoked, sizeof(*external->revoked), a->storage.cpu, a->storage.bytes) ||
            !a733_ranges_disjoint_nonempty(external->revoked, sizeof(*external->revoked), a->pages, a->page_count * sizeof(uint64_t)))) return 0;
        for (unsigned j = 0; j < 7; ++j) if (!a733_ranges_disjoint_nonempty(objects[j], sizes[j], a->storage.cpu, a->storage.bytes) ||
            !a733_ranges_disjoint_nonempty(objects[j], sizes[j], a->pages, a->page_count * sizeof(uint64_t))) return 0;
    }
    uint64_t frequency;
    if (!aarch64_device_cache_stride() || !device_pages()) return 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    if (frequency != 24000000) return 0;
    *b = (struct a733_gpu_backend){.service = s, .memory = m, .power = p, .external = *external,
        .free_list_ops = c->free_lists.ops, .free_list_context = c->context,
        .irq = {A733_GPU_GICD, A733_GPU_INTID}, .phase = A733_GPU_BACKEND_BOUND, .initialized = 1};
    atomic_init(&b->error, 0);
    /* The legacy staging value describes PERI0, not the PLL_GPU0 rate that
     * this backend's power controller establishes. OPEN reconstructs both
     * firmware clock fields from this config before publishing them. */
    c->state.gpu_clock_hz = A733_GPU_CORE_HZ;
#ifdef PVR_GPU_PERFORMANCE
    if(p->perf.enabled) {
        c->state.gpu_clock_hz=p->perf.selected_hz;
        c->performance_clock=(struct pvr_gpu_clock_ops){
            SS_STACK_BIND(pvr_gpu_clock_ops.now, now),
            SS_STACK_BIND(pvr_gpu_clock_ops.sync_write, clock_sync_write),
            SS_STACK_BIND(pvr_gpu_clock_ops.sync_read, clock_sync_read),
            SS_STACK_BIND(pvr_gpu_clock_ops.power_state, clock_power_state),
            SS_STACK_BIND(pvr_gpu_clock_ops.publish, clock_publish)};
        c->performance_begin=SS_STACK_BIND(pvr_gpu_service_config.performance_begin, performance_begin);
        c->performance_poll=SS_STACK_BIND(pvr_gpu_service_config.performance_poll, performance_poll);
        c->performance_rate=SS_STACK_BIND(pvr_gpu_service_config.performance_rate, performance_rate);
        c->performance_client=1;
    }
#endif
    c->queue = (struct pvr_ccb_ops){
        SS_STACK_BIND(pvr_ccb_ops.read, queue_read),
        SS_STACK_BIND(pvr_ccb_ops.write, queue_write),
        SS_STACK_BIND(pvr_ccb_ops.barrier, barrier),
        SS_STACK_BIND(pvr_ccb_ops.kick, kick)};
    c->start = (struct pvr_gpu_start_ops){
        SS_STACK_BIND(pvr_gpu_service_config.start.now, now),
        SS_STACK_BIND(pvr_gpu_start_ops.read, start_read),
        SS_STACK_BIND(pvr_gpu_start_ops.write, start_write),
        SS_STACK_BIND(pvr_gpu_start_ops.started, started),
        SS_STACK_BIND(pvr_gpu_start_ops.publish, publish)};
    /* The service keeps this writer when it installs no IRQ acknowledgement. */
    SS_STACK_TARGET(pvr_gpu_control_ops.write32, control_write);
    c->control = (struct pvr_gpu_control_ops){
        now,
        SS_STACK_BIND(pvr_gpu_control_ops.read32, control_read),
        SS_STACK_BIND(pvr_gpu_service_config.control.write32, control_write),
        SS_STACK_BIND(pvr_gpu_control_ops.compat, compat),
        SS_STACK_BIND(pvr_gpu_service_config.control.event, event)};
    c->executed = SS_STACK_BIND(pvr_gpu_service_config.executed, executed); c->flush_mmu = 1;
    c->stop = (struct pvr_gpu_stop_ops){
        now,
        SS_STACK_BIND(pvr_gpu_stop_ops.read, stop_read),
        SS_STACK_BIND(pvr_gpu_stop_ops.write, stop_write),
        SS_STACK_BIND(pvr_gpu_stop_ops.sync_write, sync_write),
        SS_STACK_BIND(pvr_gpu_stop_ops.sync_read, sync_read),
        SS_STACK_BIND(pvr_gpu_stop_ops.isolate, isolate),
        external->isolate ? NULL : SS_STACK_BIND(pvr_gpu_stop_ops.isolate_poll, isolate_poll)};
    c->irq = (struct pvr_gpu_service_irq_ops){
        SS_STACK_BIND(pvr_gpu_service_irq_ops.mask, irq_mask),
        SS_STACK_BIND(pvr_gpu_service_irq_ops.rearm, irq_rearm)};
    if (c->compute_queue) {
        c->job_irq_ack=SS_STACK_BIND(pvr_gpu_service_config.job_irq_ack, job_irq_ack);
        c->job_now=SS_STACK_BIND(pvr_gpu_service_config.job_now, job_now);
        c->job_kick=SS_STACK_BIND(pvr_gpu_service_config.job_kick, job_kick);
#ifdef SUNSTONE_GPU_FAST_TIMING
        c->job_probe_sample = job_probe_sample;
#endif
    }
    c->power = (struct pvr_gpu_service_enable_ops){
        SS_STACK_BIND(pvr_gpu_service_enable_ops.begin, power_begin),
        SS_STACK_BIND(pvr_gpu_service_enable_ops.poll, power_poll)};
#ifdef SUNSTONE_A733_OS
    c->next_wait=SS_STACK_BIND(pvr_gpu_service_config.next_wait, next_wait);
#endif
    if (c->free_lists.count) c->free_lists.ops = (struct pvr_free_list_ops){
        SS_STACK_BIND(pvr_free_list_ops.allocate, free_allocate),
        SS_STACK_BIND(pvr_free_list_ops.publish_page, free_page),
        SS_STACK_BIND(pvr_free_list_ops.read, free_read),
        SS_STACK_BIND(pvr_free_list_ops.write, free_write),
        SS_STACK_BIND(pvr_free_list_ops.publish, free_publish),
        SS_STACK_BIND(pvr_free_list_ops.recover_targets, free_recover)};
    SS_STACK_TARGET(pvr_gpu_service_config.enable, 0);
    c->enable = NULL; c->context = b; c->compute_mode = SS_STACK_BIND(pvr_gpu_service_config.compute_mode, compute_mode);
    c->recovery_begin=external->recovery_limit && !external->isolate ? SS_STACK_BIND(pvr_gpu_service_config.recovery_begin, recovery_begin) : NULL;
    return 1;
}

int a733_gpu_backend_stopped(struct a733_gpu_backend *b,struct pvr_gpu_service *s)
{
    return b && s && healthy(b) && b->service==s && s->config.context==b &&
        s->config.start.now==now && s->config.stop.isolate==isolate && s->config.stop.isolate_poll==isolate_poll &&
        b->memory && b->memory->phase==A733_GPU_MEMORY_OFFLINE && b->power &&
        b->power->phase==A733_GPU_PLATFORM_OFF && !b->power->token && !b->power->delegated &&
        b->phase==A733_GPU_BACKEND_ISOLATED && s->stop.phase==PVR_GPU_STOP_STOPPED &&
        s->stop.isolation_observed &&
        (s->stop.unacknowledged ?
            (b->recovering && b->recovery_write && b->recovery_reset && s->phase==PVR_GPU_SERVICE_RECOVERING &&
             s->queue.phase==PVR_CCB_FAILED && s->control.phase==PVR_GPU_CONTROL_FAILED) :
            (s->stop.acknowledgement[0]==1 && s->stop.acknowledgement[1]==1 &&
             s->queue.phase==PVR_CCB_RETIRED && s->control.phase==PVR_GPU_CONTROL_RETIRED)) &&
        s->irq_masked && !s->irq_fault;
}
int a733_gpu_backend_rebind_children(struct a733_gpu_backend *b)
{
    if(!b || !healthy(b) || b->phase!=A733_GPU_BACKEND_ISOLATED ||
       b->service->phase!=PVR_GPU_SERVICE_RECONSTRUCTING)return 0;
    struct pvr_gpu_service_config *c=&b->service->config;
    if(c->free_lists.count) {
        b->free_list_ops=c->free_lists.ops;b->free_list_context=c->context;
        c->free_lists.ops=(struct pvr_free_list_ops){
            SS_STACK_BIND(pvr_free_list_ops.allocate, free_allocate),
            SS_STACK_BIND(pvr_free_list_ops.publish_page, free_page),
            SS_STACK_BIND(pvr_free_list_ops.read, free_read),
            SS_STACK_BIND(pvr_free_list_ops.write, free_write),
            SS_STACK_BIND(pvr_free_list_ops.publish, free_publish),
            SS_STACK_BIND(pvr_free_list_ops.recover_targets, free_recover)};
    }
    c->context=b;return 1;
}
