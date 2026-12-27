/* Exercise the real DMA0 and I2S0 straight-line device owner (apps/os/dma.c, apps/os/audio.c,
 * apps/os/capture.c) and pure encoders (drivers/dma/a733_dma.c, drivers/audio/a733_i2s.c) against a
 * hardware model of the sun60iw2 DMA0 (0x04601000, INTID 143), I2S0 (0x02532000), CCU (0x02002000),
 * GIC-600 (0x03400000), cache and unified memory.
 *
 * Covers:
 * - Untouched hardware before first open + clean idle OS stop
 * - DMA0 adoption (GIC route, clock lease, fabric/PERI0, quiet check, routes, auto-gate)
 * - Zero AT walks, zero global register locks and zero shared CCU writes during steady-state copies and I2S capture
 * - Channel 1 RAM-copy full lifecycle (open, idle wait, submit/complete/reap, close, retire, owner stats + guards)
 * - Scalar ss_capture_open / ss_capture finite capture (2 generations, 160/16000/20480/80000 frames, headroom, format rules)
 * - Direct os_audio_stream_* finite and cyclic modes (single copy, no staging buffer, full-ring drop, cyclic guard & overrun)
 * - Concurrent ch0 I2S capture + ch1 RAM copy sharing INTID 143
 * - Independent fault containment (PLL lock timeout, I2S FIFO overrun, pin refusal leave ch1 copy working;
 *   ch1 timeout and adoption refusal preserve unadmitted vs failed stats distinction)
 * - OS stop quiesce while both ch0 I2S and ch1 RAM copy are active. */
#include <assert.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "FreeRTOS.h"
#include "task.h"

#define SUNSTONE_OS_H
#define SUNSTONE_BOARD_APPLICATION_PRIVATE_H
#define SUNSTONE_OS_OWNER_MEMORY_H
#define SUNSTONE_OS_BOOT_H
#define vTaskSuspend(t) abort()
#ifndef portGET_CORE_ID
#define portGET_CORE_ID() 0
#endif
#ifndef taskENTER_CRITICAL
#define taskENTER_CRITICAL() ((void)0)
#define taskEXIT_CRITICAL() ((void)0)
#endif
#ifndef taskENTER_CRITICAL_FROM_ISR
#define taskENTER_CRITICAL_FROM_ISR() ((UBaseType_t)0)
#define taskEXIT_CRITICAL_FROM_ISR(s) ((void)(s))
#endif

#include "../apps/os/os-services.h"
#include "../apps/os/quiesce.h"
#include "../apps/os/audio-stream.h"
#include "sunstone_app.h"
#include "umem.h"
#include "a733_clock_leases.h"
#include "a733_counter_clock.h"
#include "a733_dma_regs.h"
#include "a733_i2s.h"
#include "gicv3_spi.h"
#include "a733_mapping_check.h"
#include "a733_pins.h"
#include "a733_platform_locks.h"
#include "aarch64_device_memory.h"
#include "sunstone_accel_obs.h"
#include "sunstone_deadline.h"
#include "sunstone_dma.h"

#define OS_MEMORY_CACHED 1u
#define OS_DMA0_OWNER UINT64_C(0x444d4130)
#define OS_DMA0_CPU_ROUTE UINT32_C(0xffff)
#define DMA_LINK_END UINT32_C(0xfffff800)

struct umem *os_large_umem(void);
void *os_owner_memory_below(size_t bytes, size_t align, unsigned attrs, uint64_t limit);
int os_memory_held_acquire(size_t bytes, unsigned rights, void **out);
int os_memory_held_release(void *base);

static void xTaskNotifyGive(TaskHandle_t t);
static int board_live(void *unused);
static TaskHandle_t os_application_main_task(void);
static int xTaskGetApplicationTaskTag(TaskHandle_t task);
static void os_application_wake_task(TaskHandle_t t);
static int os_application_live(void);
static int os_application_wait_unless(uint64_t until, int (*ready)(void));
static int os_service_open(enum os_service s);
static void os_service_ready(enum os_service s);
static int os_service_started(enum os_service s);
static int os_service_running(enum os_service s);
static void *os_guarded_task_stack(uint32_t words);
static TaskHandle_t os_task_create_static_affinity_set(const void *space, TaskFunction_t entry, const char *name,
    uint32_t words, void *arg, UBaseType_t priority, StackType_t *stack, StaticTask_t *task, UBaseType_t affinity);

/* Shared platform providers structure used by apps/os/dma.c and apps/os/audio.c. */
static struct {
    struct {
        struct a733_clock_leases clocks;
        struct a733_counter_clock counter;
        struct a733_platform_locks locks;
    } shared;
} providers;

/* Simulated RAM arena mapped below 4 GiB for DMA0 physical address translation. */
#define ARENA_PA_BASE UINT64_C(0x44000000)
#define ARENA_BYTES   (4u * 1024u * 1024u)
static _Alignas(4096) uint8_t arena[ARENA_BYTES];
static size_t arena_used;
static uint64_t pa_override;

static uint64_t host_to_pa(const void *p)
{
    if (pa_override) return pa_override;
    const uintptr_t a = (uintptr_t)p;
    const uintptr_t b = (uintptr_t)arena;
    if (a >= b && a < b + ARENA_BYTES) return ARENA_PA_BASE + (uint64_t)(a - b);
    return 0;
}

static uint8_t *pa_to_host(uint64_t pa, size_t bytes)
{
    assert(pa >= ARENA_PA_BASE && pa + bytes <= ARENA_PA_BASE + ARENA_BYTES);
    return arena + (size_t)(pa - ARENA_PA_BASE);
}

static uint64_t hw_gic_route;

#define DMA_GIC_ROUTE_DEFINED
static uint64_t dma_gic_route(uintptr_t a)
{
    assert(a == UINT32_C(0x03400000) + 0x6000u + 143u * 8u);
    return hw_gic_route;
}

#define DMA_PA_DEFINED
uint64_t os_dma0_pa(const void *p) { return host_to_pa(p); }

#define DMA_BARRIER_DEFINED
void os_dma0_barrier(void) {}

#include "../apps/os/dma.c"
static int loopback, underrun_at_drq_disable;
#define SUNSTONE_I2S_LOOPBACK loopback
#include "../apps/os/audio.c"
#include "../apps/os/capture.c"
#include "../apps/os/quiesce.c"

/* --- Hardware model state ------------------------------------------------------------------------------------------- */
static uint64_t sim_now_us;
static unsigned mmio_reads, mmio_writes, at_calls, lock_enters, shared_updates;
static unsigned cache_cleans, cache_invalidates, owner_notifies, task_wakes;
static unsigned pin_lease_count, active_pin_leases;
static int inject_pin_fail, inject_pll_no_lock, inject_gate_timeout, inject_i2s_overrun;
static int inject_copy_stall, inject_cyclic_postcheck_fail, inject_deadline_error;
static unsigned fail_local_update, local_updates;
static int inject_irq_readback, inject_initial_package, reject_disable;
static int sim_wait_result;
static uint64_t last_wait_until;

static uint32_t reg_xo;
static uint32_t reg_ccu[0x2000u / 4u];
static uint32_t reg_gic[0x1000u / 4u];
static uint32_t reg_i2s[0x100u / 4u];
static int sink_ready, sink_held;
int os_display_audio_start(void)
{
    assert(!sink_held);
    return sink_held = sink_ready;
}
int os_display_audio_healthy(void) { assert(sink_held); return sink_ready; }
int os_display_audio_unmute(void)
{
    assert(sink_held && reg_i2s[I2S_FSTA/4] == (120u << 16) && !(reg_i2s[I2S_CTL/4] & BIT(2)));
    return sink_ready;
}
int os_display_audio_stop(void)
{
    assert(sink_held && !reg_ccu[0x123c / 4] && !reg_ccu[0x1230 / 4]);
    sink_held = 0;
    memset(reg_i2s, 0, sizeof reg_i2s);
    return 1;
}

static struct {
    uint32_t auto_gate, cpu_route, mcu_route;
    struct {
        uint32_t enable, pause, desc, dest, rem, mode, packages, irq_en, pending, desc_hi;
        uint32_t active_desc;
    } ch[16];
} hw_dma;

static int hw_irq_masked_flag = 1, hw_irq_started_flag, hw_irq_retired_flag;

static unsigned svc_opened[OS_SERVICE_COUNT], svc_ready[OS_SERVICE_COUNT], svc_absent[OS_SERVICE_COUNT];
static TaskHandle_t cur_task, main_task_handle;
static int app_live = 1;
static unsigned owner_fault_count, owner_closed_count;
static int owner_closed_last;
/* Hooks required by apps/os/quiesce.c. */
static int stop_requested_flag;
int os_stop_requested(void) { return stop_requested_flag; }
void os_service_absent(enum os_service s) { assert(s < OS_SERVICE_COUNT); svc_absent[s] = 1; }
void board_fail_note(uint32_t site, uint32_t value, const void *caller) { (void)site; (void)value; (void)caller; }

/* --- Memory & RTOS stubs -------------------------------------------------------------------------------------------- */
static void *arena_alloc(size_t bytes, size_t align)
{
    if (align < 64u) align = 64u;
    const size_t off = (arena_used + align - 1u) & ~(align - 1u);
    if (off + bytes > ARENA_BYTES) return NULL;
    arena_used = off + bytes;
    memset(arena + off, 0, bytes);
    return arena + off;
}

struct umem *os_large_umem(void) { static struct umem u; return &u; }
int umem_alloc(struct umem *u, const struct umem_request *req, struct umem_buf *out)
{
    (void)u;
    size_t align = req->align ? (size_t)req->align : (size_t)UMEM_PAGE;
    void *p = arena_alloc((size_t)req->bytes, align);
    if (!p) return UMEM_NO_SPACE;
    memset(out, 0, sizeof(*out));
    out->base = (uint64_t)(uintptr_t)p;
    out->bytes = req->bytes;
    return UMEM_OK;
}
int umem_free(struct umem *u, const struct umem_buf *b) { (void)u; (void)b; return UMEM_OK; }
void *os_owner_memory_below(size_t bytes, size_t align, unsigned attrs, uint64_t limit)
{
    (void)attrs;
    void *p = arena_alloc(bytes, align);
    assert(!p || host_to_pa(p) + bytes <= limit);
    return p;
}
int os_memory_held_acquire(size_t bytes, unsigned rights, void **out)
{
    if (rights != SS_MEMORY_READ) {
        assert(rights == (SS_MEMORY_READ | SS_MEMORY_WRITE));
        assert(bytes > SS_CAPTURE_HEADROOM && (bytes - SS_CAPTURE_HEADROOM) % OS_AUDIO_CAPTURE_PERIOD_BYTES == 0);
    }
    void *p = arena_alloc(bytes, 4096u);
    if (!p) return -1;
    *out = p;
    return SS_MEMORY_OK;
}
static void *released_buffer;
int os_memory_held_release(void *base) { released_buffer = base; return SS_MEMORY_OK; }

static int board_live(void *unused) { (void)unused; return 1; }
TaskHandle_t xTaskGetCurrentTaskHandle(void) { return cur_task; }
static TaskHandle_t os_application_main_task(void) { return main_task_handle; }
static TaskHandle_t worker = (TaskHandle_t)(uintptr_t)0x1002;
static int xTaskGetApplicationTaskTag(TaskHandle_t task)
{
    assert(!task);
    return cur_task == main_task_handle || cur_task == worker;
}
static void os_application_wake_task(TaskHandle_t t) { assert(t == cur_task); ++task_wakes; }
static int os_application_live(void) { return app_live; }
static void xTaskNotifyGive(TaskHandle_t t) { (void)t; ++owner_notifies; }
static int fail_owner_on_open;
static int os_service_open(enum os_service s)
{
    assert(s < OS_SERVICE_COUNT);
    svc_opened[s] = 1;
    if (s == OS_SERVICE_AUDIO && fail_owner_on_open) atomic_store(&os_dma_owner.unserved, 1);
    return 0;
}
static void os_service_ready(enum os_service s) { assert(s < OS_SERVICE_COUNT); svc_ready[s] = 1; }
static int os_service_started(enum os_service s) { assert(s < OS_SERVICE_COUNT); return svc_opened[s] != 0; }
static int os_service_running(enum os_service s) { assert(s < OS_SERVICE_COUNT); return svc_ready[s] != 0 && !svc_absent[s]; }
static void *os_guarded_task_stack(uint32_t words) { (void)words; static StackType_t stack[2048]; return stack; }
static TaskHandle_t os_task_create_static_affinity_set(const void *space, TaskFunction_t entry, const char *name,
    uint32_t words, void *arg, UBaseType_t priority, StackType_t *stack, StaticTask_t *task, UBaseType_t affinity)
{
    (void)stack;
    assert(!space && entry == dma_task && !strcmp(name, "os-dma") && words == 2048 && !arg && priority == 5 &&
           priority == os_dma_owner.priority && task == &dma_tcb && affinity == 1);
    return (TaskHandle_t)task;
}

/* --- Device-owner & platform helpers -------------------------------------------------------------------------------- */
int os_owner_register(struct os_owner *o, enum os_quiesce_owner who, enum os_service service)
{
    o->quiesce.owner = who;
    o->quiesce.order = OS_QUIESCE_DEVICES;
    o->quiesce.device = OS_QUIESCE_DEVICE(service);
    o->quiesce.step = dma_quiesce_step;
    return os_quiesce_register(&o->quiesce);
}
void os_owner_begin(struct os_owner *o) { (void)o; }
void os_owner_notify_from_isr(const struct os_owner *o) { assert(o == &os_dma_owner); ++owner_notifies; }

struct os_owner_call {
    unsigned op;
    void *arg;
    int result;
    struct os_owner_call *next;
};

int os_owner_call(struct os_owner *o, unsigned op, void *arg)
{
    assert(o == &os_dma_owner);
    if (atomic_load_explicit(&o->unserved, memory_order_acquire)) return -1;
    /* The DMA task dispatches the open on behalf of the client. */
    TaskHandle_t caller = cur_task;
    cur_task = o->task;
    const int result = os_audio_dispatch(op, arg);
    cur_task = caller;
    return result;
}
struct os_owner_call *os_owner_take(struct os_owner *o) { (void)o; return NULL; }
unsigned os_owner_call_op(const struct os_owner_call *c) { return c->op; }
void *os_owner_call_arg(const struct os_owner_call *c) { return c->arg; }
void os_owner_finish(struct os_owner_call *c, int r) { c->result = r; }

void os_owner_fault(struct os_owner *o, unsigned step, uint32_t detail)
{
    assert(o == &os_dma_owner);
    ++owner_fault_count;
    (void)os_quiesce_fault(&o->quiesce, 0x907u, (step << 24) | (detail & 0xffffffu), NULL);
}
void os_owner_closed(struct os_owner *o, int result)
{
    assert(o == &os_dma_owner);
    ++owner_closed_count;
    owner_closed_last = result;
    if (result == 1) os_quiesce_complete(&o->quiesce);
    else (void)os_quiesce_fault(&o->quiesce, 0x906u, (uint32_t)result, NULL);
}

uint64_t os_owner_now_us(void) { return sim_now_us; }
void os_owner_sleep_us(uint64_t us) { sim_now_us += us; }
int os_owner_settle(int (*done)(void *), void *arg, uint64_t until, uint64_t step_us)
{
    while (!done(arg)) {
        if (sim_now_us >= until) return 0;
        sim_now_us += step_us;
    }
    return 1;
}

int os_owner_clock(uint64_t owner, a733_clock_mask_t shared, a733_clock_mask_t exclusive, struct a733_clock_token *out)
{
    return a733_clock_acquire(&providers.shared.clocks, owner, shared, exclusive, sim_now_us + 10000u, out) == A733_CLOCK_OK;
}
int os_owner_clock_release(struct a733_clock_token *token)
{
    if (!token->id) return 1;
    if (a733_clock_release(&providers.shared.clocks, token, sim_now_us + 10000u) != A733_CLOCK_OK) return 0;
    *token = (struct a733_clock_token){0};
    return 1;
}

int os_owner_pins(uint64_t owner, const struct a733_pin_request_banked *reqs, unsigned count,
    struct a733_pin_lease_banked *out, int *retained)
{
    assert(owner == A733_BOARD_AUDIO_OWNER && count == 3);
    assert(reqs[0].pin == 5 && reqs[1].pin == 6 && reqs[2].pin == (audio->client.playback ? 7u : 8u));
    for (unsigned i = 0; i < count; ++i)
        assert(reqs[i].bank == A733_PIN_B && reqs[i].desired.function == (loopback ? 15 : 3));
    if (retained) *retained = 0;
    if (inject_pin_fail) return 0;
    out->id = ++pin_lease_count;
    ++active_pin_leases;
    return 1;
}
int os_owner_pins_release(struct a733_pin_lease_banked *lease)
{
    if (!lease->id) return 1;
    assert(active_pin_leases > 0);
    --active_pin_leases;
    lease->id = 0;
    return 1;
}

int a733_counter_clock_now(void *clock, uint64_t *now_us)
{
    (void)clock;
    *now_us = sim_now_us;
    return 1;
}
int a733_platform_lock_enter(struct a733_platform_locks *locks, enum a733_platform_lock which, uint64_t deadline)
{
    (void)locks; (void)deadline;
    assert(which == A733_PLATFORM_REGISTER_LOCK);
    ++lock_enters;
    return 1;
}
void a733_platform_lock_leave(struct a733_platform_locks *locks, enum a733_platform_lock which)
{
    (void)locks;
    assert(which == A733_PLATFORM_REGISTER_LOCK);
}

int aarch64_device_translate(uintptr_t va, int write, struct aarch64_translation *out)
{
    (void)write;
    ++at_calls;
    if (va >= 0x02000000u && va < 0x08000000u) {
        *out = (struct aarch64_translation){va, A733_MAIR_DEVICE_NGNRNE, 2u};
        return 1;
    }
    const uint64_t pa = host_to_pa((const void *)va);
    if (!pa) return 0;
    *out = (struct aarch64_translation){pa, A733_MAIR_NORMAL_WB, 3u};
    return 1;
}

int aarch64_device_cache(enum aarch64_cache_op op, uintptr_t base, size_t bytes)
{
    /* Mirror aarch64_device_cache on the board with its 64-byte cache stride. */
    if (!base || !bytes || ((base | bytes) & 63u) || base > UINTPTR_MAX - bytes ||
        (op != AARCH64_CACHE_CLEAN && op != AARCH64_CACHE_CLEAN_INVALIDATE && op != AARCH64_CACHE_INVALIDATE))
        return 0;
    if (audio && audio->client.playback && base == (uintptr_t)audio->period_bufs)
        assert(op == AARCH64_CACHE_CLEAN && bytes == ((audio->tx_bytes + 63u) & ~63u));
    if (op == AARCH64_CACHE_CLEAN || op == AARCH64_CACHE_CLEAN_INVALIDATE) ++cache_cleans;
    if (op == AARCH64_CACHE_INVALIDATE || op == AARCH64_CACHE_CLEAN_INVALIDATE) ++cache_invalidates;
    return 1;
}

int aarch64_device_cache_rect(enum aarch64_cache_op op, uintptr_t base, size_t bytes, size_t stride, size_t rows)
{
    assert(rows == 1 && stride == bytes && bytes == dma.copy.bytes);
    const uint32_t offset = op == AARCH64_CACHE_CLEAN ? dma.copy.src : DMA0_COPY_BYTES + dma.copy.dst;
    assert(base == (uintptr_t)dma.copy_data + offset);
    const uintptr_t first = base & ~(uintptr_t)63;
    return aarch64_device_cache(op, first, (base + bytes - first + 63u) & ~(size_t)63);
}

int sunstone_deadline_wait_until(uint64_t until)
{
    last_wait_until = until;
    if (inject_deadline_error) return SUNSTONE_DEADLINE_ERROR;
    if (sim_wait_result == SUNSTONE_DEADLINE_EXPIRED) {
        if (until != OS_NO_DEADLINE_US && sim_now_us < until) sim_now_us = until;
        return SUNSTONE_DEADLINE_EXPIRED;
    }
    return 0;
}

/* --- GICv3 SPI stubs ------------------------------------------------------------------------------------------------ */
int gicv3_spi_mask(const struct gicv3_spi *line)
{
    assert(line->intid == DMA0_INTID);
    hw_irq_masked_flag = 1;
    return 1;
}
int gicv3_spi_rearm(const struct gicv3_spi *line)
{
    assert(line->intid == DMA0_INTID);
    hw_irq_started_flag = 1;
    hw_irq_masked_flag = 0;
    return 1;
}
/* The distributor's answer (drivers/gpu/gicv3_spi.c): -1 while enabled, 0 while the line is active. A handler another
 * core took before the mask returns (writes end-of-interrupt) after hw_handler_polls observations. */
static unsigned hw_handler_polls;
int gicv3_spi_masked(const struct gicv3_spi *line)
{
    assert(line->intid == DMA0_INTID);
    if (!hw_irq_masked_flag) return -1;
    uint32_t *active = &reg_gic[(0x300u + DMA0_GIC_WORD) / 4u];
    if (*active & DMA0_GIC_BIT) {
        if (--hw_handler_polls == 0) *active &= ~DMA0_GIC_BIT;
        return 0;
    }
    hw_irq_retired_flag = 1;
    return 1;
}

static uint32_t desc_word(const struct a733_dma_descriptor *d, unsigned idx)
{
    const uint8_t *p = d->bytes + idx * 4u;
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* --- Simulated DMA0 / I2S0 / CCU / GIC MMIO ------------------------------------------------------------------------- */
static void hw_ch1_run_copy(void)
{
    if (inject_copy_stall) return;
    const uint32_t dpa = hw_dma.ch[1].desc;
    const struct a733_dma_descriptor *d = (const struct a733_dma_descriptor *)pa_to_host(dpa, sizeof(*d));
    const uint32_t src_lo = desc_word(d, 1), dst_lo = desc_word(d, 2);
    const uint32_t bytes = desc_word(d, 3), para = desc_word(d, 4), link = desc_word(d, 5);
    assert(link == DMA_LINK_END);
    const uint64_t src_pa = (uint64_t)src_lo | ((uint64_t)((para >> 11) & 7u) << 32);
    const uint64_t dst_pa = (uint64_t)dst_lo | ((uint64_t)((para >> 15) & 7u) << 32);
    memcpy(pa_to_host(dst_pa, bytes), pa_to_host(src_pa, bytes), bytes);
    hw_dma.ch[1].enable = 0;
    hw_dma.ch[1].pending |= 4u; /* queue end */
}

uint32_t os_owner_rd(uintptr_t a)
{
    ++mmio_reads;
    if (a == DMA0_XO) return reg_xo;
    if (a >= DMA0_CCU && a < DMA0_CCU + 0x2000u) return reg_ccu[(a - DMA0_CCU) / 4u];
    if (a >= DMA0_GIC && a < DMA0_GIC + 0x1000u) return reg_gic[(a - DMA0_GIC) / 4u];
    const uintptr_t base = sink_held ? 0x02535000u : 0x02532000u;
    if (a >= base && a < base + 0x100u) {
        assert(!fail_local_update && (reg_ccu[(sink_held ? 0x1230u : 0x1200u) / 4u] & BIT(31)));
        return reg_i2s[(a - base) / 4u];
    }
    if (a >= DMA0_BASE && a < DMA0_BASE + 0x500u) {
        const unsigned off = (unsigned)(a - DMA0_BASE);
        if (off == A733_DMA_REG_AUTO_GATE) return hw_dma.auto_gate;
        if (off == A733_DMA_REG_CPU_ROUTE) return hw_dma.cpu_route;
        if (off == A733_DMA_REG_MCU_ROUTE) return hw_dma.mcu_route;
        if (off == A733_DMA_REG_BUSY) {
            uint32_t busy = 0;
            for (unsigned i = 0; i < 16u; ++i)
                if (hw_dma.ch[i].enable) busy |= (UINT32_C(1) << i);
            return busy;
        }
        if (off >= A733_DMA_REG_CHANNELS) {
            const unsigned ch = (off - A733_DMA_REG_CHANNELS) / A733_DMA_REG_CHANNEL_STRIDE;
            const unsigned ro = (off - A733_DMA_REG_CHANNELS) % A733_DMA_REG_CHANNEL_STRIDE;
            assert(ch < 16u);
            switch (ro) {
            case A733_DMA_REG_ENABLE:          return hw_dma.ch[ch].enable;
            case A733_DMA_REG_PAUSE:           return hw_dma.ch[ch].pause;
            case A733_DMA_REG_DESCRIPTOR:      return hw_dma.ch[ch].desc;
            case A733_DMA_REG_DESTINATION:     return hw_dma.ch[ch].dest;
            case A733_DMA_REG_REMAINING:       return hw_dma.ch[ch].rem;
            case A733_DMA_REG_MODE:            return hw_dma.ch[ch].mode;
            case A733_DMA_REG_PACKAGES:        return hw_dma.ch[ch].packages;
            case A733_DMA_REG_IRQ_ENABLE:
                if (!ch && inject_irq_readback && hw_dma.ch[ch].irq_en) return 0;
                return hw_dma.ch[ch].irq_en;
            case A733_DMA_REG_PENDING:         return hw_dma.ch[ch].pending;
            case A733_DMA_REG_DESCRIPTOR_HIGH: return hw_dma.ch[ch].desc_hi;
            default:                           return 0;
            }
        }
    }
    fprintf(stderr, "unexpected mmio read 0x%lx\n", (unsigned long)a);
    abort();
}

void os_owner_wr(uintptr_t a, uint32_t v)
{
    ++mmio_writes;
    if (a == DMA0_GIC + 0x280u + DMA0_GIC_WORD) {
        /* GICD_ICPENDR: W1C pending bit for DMA0 INTID 143. */
        reg_gic[(0x200u + DMA0_GIC_WORD) / 4u] &= ~v;
        return;
    }
    const uintptr_t base = sink_held ? 0x02535000u : 0x02532000u;
    if (a >= base && a < base + 0x100u) {
        assert(!fail_local_update && (reg_ccu[(sink_held ? 0x1230u : 0x1200u) / 4u] & BIT(31)));
        const unsigned off = (unsigned)(a - base);
        if (off == I2S_ISTA) {
            reg_i2s[off / 4u] &= ~v; /* W1C */
            return;
        }
        if (off == I2S_FCTL) {
            if (v & BIT(25)) reg_i2s[I2S_FSTA / 4u] = 128u << 16;
            /* RX/TX flush bits (24, 25) self-clear immediately. */
            reg_i2s[off / 4u] = v & ~(UINT32_C(3) << 24);
            return;
        }
        if (off == I2S_ICTL && !(v & BIT(7)) && (reg_i2s[off / 4u] & BIT(7)) && underrun_at_drq_disable)
            reg_i2s[I2S_ISTA / 4u] |= BIT(6);
        if (off == I2S_ICTL && (v & BIT(7)) && !(reg_i2s[off / 4u] & BIT(7))) {
            assert(hw_dma.ch[0].enable && !(reg_i2s[I2S_CTL / 4u] & BIT(2)));
            reg_i2s[I2S_FSTA / 4u] = 120u << 16; /* first burst before TXEN */
        }
        if (off == I2S_CTL && (v & BIT(2)) && !(reg_i2s[off / 4u] & BIT(2))) assert(reg_i2s[I2S_FSTA / 4u] == (120u << 16));
        reg_i2s[off / 4u] = v;
        return;
    }
    if (a >= DMA0_BASE && a < DMA0_BASE + 0x500u) {
        const unsigned off = (unsigned)(a - DMA0_BASE);
        assert(off >= A733_DMA_REG_CHANNELS);
        const unsigned ch = (off - A733_DMA_REG_CHANNELS) / A733_DMA_REG_CHANNEL_STRIDE;
        const unsigned ro = (off - A733_DMA_REG_CHANNELS) % A733_DMA_REG_CHANNEL_STRIDE;
        assert(ch < 16u);
        switch (ro) {
        case A733_DMA_REG_ENABLE:
            if (!v && (reject_disable & BIT(ch))) return;
            hw_dma.ch[ch].enable = v & 1u;
            if (v & 1u) {
                hw_dma.ch[ch].packages = !ch && inject_initial_package;
                hw_dma.ch[ch].active_desc = hw_dma.ch[ch].desc;
                if (ch == 1u) hw_ch1_run_copy();
            }
            return;
        case A733_DMA_REG_PAUSE:           hw_dma.ch[ch].pause = v & 1u; return;
        case A733_DMA_REG_DESCRIPTOR:      hw_dma.ch[ch].desc = v; return;
        case A733_DMA_REG_IRQ_ENABLE:      hw_dma.ch[ch].irq_en = v; return;
        case A733_DMA_REG_PENDING:         hw_dma.ch[ch].pending &= ~v; return;
        case A733_DMA_REG_DESCRIPTOR_HIGH: hw_dma.ch[ch].desc_hi = v; return;
        default:                           abort();
        }
    }
    fprintf(stderr, "unexpected direct mmio write 0x%lx = 0x%x\n", (unsigned long)a, v);
    abort();
}

int os_owner_update(uintptr_t a, uint32_t mask, uint32_t val)
{
    assert(a >= DMA0_CCU && a < DMA0_CCU + 0x2000u);
    ++shared_updates;
    const unsigned idx = (unsigned)((a - DMA0_CCU) / 4u);
    uint32_t cur = reg_ccu[idx];
    uint32_t next = (cur & ~mask) | (val & mask);
    if (a == AUDIO_PLL1 || a == AUDIO_PLL0) {
        const unsigned gates = a == AUDIO_PLL0 ? BIT(16) : BIT(17) | BIT(18);
        /* Model the selected PLL lock status bit 28 when enabled + lock-enable, and AUDIO_GSTAT when output gate bit 27 set. */
        if (!inject_pll_no_lock && (next & (BIT(31) | BIT(29))) == (BIT(31) | BIT(29)))
            next |= BIT(28);
        else
            next &= ~BIT(28);
        const unsigned gs = (AUDIO_GSTAT - DMA0_CCU) / 4u;
        if (!inject_gate_timeout && (next & BIT(27)))
            reg_ccu[gs] |= gates;
        else
            reg_ccu[gs] &= ~gates;
    }
    reg_ccu[idx] = next;
    /* A failed readback can follow a successful write. */
    if ((a == I2S0_CLK || a == I2S0_BGR) && ++local_updates == fail_local_update) return 0;
    return 1;
}

/* --- Hardware model helpers to fire DMA/I2S events ------------------------------------------------------------------ */
static void hw_maybe_fire_irq(void)
{
    for (unsigned ch = 0; ch < 16u; ++ch) {
        if (hw_dma.ch[ch].pending & hw_dma.ch[ch].irq_en) {
            if (!hw_irq_masked_flag) {
                os_dma0_irq();
            }
            return;
        }
    }
}

/* Fill one I2S0 RX period into the current ch0 descriptor's destination buffer and advance DMA0 ch0. */
static void hw_deliver_i2s_period(uint32_t first_sample, int cyclic, int advance_us)
{
    assert(hw_dma.ch[0].enable == 1u);
    assert((reg_i2s[I2S_CTL / 4u] & 3u) == 3u);
    assert((reg_i2s[I2S_ICTL / 4u] & 8u) == 8u);
    sim_now_us += (uint64_t)advance_us;
    const uint32_t dpa = hw_dma.ch[0].active_desc;
    const struct a733_dma_descriptor *d = (const struct a733_dma_descriptor *)pa_to_host(dpa, sizeof(*d));
    const uint32_t dst_lo = desc_word(d, 2), dbytes = desc_word(d, 3);
    const uint32_t para = desc_word(d, 4), link = desc_word(d, 5);
    const uint64_t dst_pa = (uint64_t)dst_lo | ((uint64_t)((para >> 15) & 7u) << 32);
    uint8_t *dst = pa_to_host(dst_pa, dbytes);
    /* Deterministic 16-bit LE PCM samples: (first_sample + i) * 37 + 13. */
    const size_t samples = dbytes / 2u;
    for (size_t i = 0; i < samples; ++i) {
        const uint16_t s = (uint16_t)((first_sample + (uint32_t)i) * 37u + 13u);
        dst[2u * i] = (uint8_t)(s & 0xffu);
        dst[2u * i + 1u] = (uint8_t)(s >> 8);
    }
    if (inject_i2s_overrun) reg_i2s[I2S_ISTA / 4u] |= 2u;
    if (!cyclic) {
        assert(link == DMA_LINK_END);
        hw_dma.ch[0].enable = 0;
        hw_dma.ch[0].pending |= 4u;
    } else {
        assert(link != DMA_LINK_END);
        hw_dma.ch[0].packages += 1u;
        hw_dma.ch[0].active_desc = link;
        /* Next descriptor is now active: DESCRIPTOR reads next->link, DESTINATION is inside next buffer. */
        const struct a733_dma_descriptor *next = (const struct a733_dma_descriptor *)pa_to_host(link, sizeof(*next));
        hw_dma.ch[0].desc = inject_cyclic_postcheck_fail ? 0xdeadbeefu : desc_word(next, 5);
        hw_dma.ch[0].dest = desc_word(next, 2) + 64u;
        hw_dma.ch[0].rem = desc_word(next, 3) - 64u;
        hw_dma.ch[0].pending |= 2u;
    }
    hw_maybe_fire_irq();
}

static void pump_owner(unsigned max_iters)
{
    for (unsigned i = 0; i < max_iters; ++i) {
        hw_maybe_fire_irq();
        dma_task_once();
        if (!copy_has_pending_req() && !os_audio_has_pending_work() &&
            !atomic_load_explicit(&dma.irq_pending, memory_order_relaxed))
            break;
    }
}

/* --- Full state reset between scenarios ----------------------------------------------------------------------------- */
static void reset_all(void)
{
    memset(arena, 0, sizeof(arena));
    arena_used = 0;
    pa_override = 0;
    sim_now_us = 1000000u;
    mmio_reads = mmio_writes = at_calls = lock_enters = shared_updates = 0;
    cache_cleans = cache_invalidates = owner_notifies = task_wakes = 0;
    pin_lease_count = active_pin_leases = 0;
    inject_pin_fail = inject_pll_no_lock = inject_gate_timeout = inject_i2s_overrun = 0;
    inject_copy_stall = inject_cyclic_postcheck_fail = inject_deadline_error = 0;
    sim_wait_result = 0;
    underrun_at_drq_disable = 0;
    fail_owner_on_open = fail_local_update = local_updates = 0;
    inject_irq_readback = inject_initial_package = reject_disable = 0;
    last_wait_until = 0;

    memset(svc_opened, 0, sizeof(svc_opened));
    memset(svc_ready, 0, sizeof(svc_ready));
    memset(svc_absent, 0, sizeof(svc_absent));
    owner_fault_count = owner_closed_count = 0;
    owner_closed_last = 0;
    app_live = 1;
    stop_requested_flag = 0;
    main_task_handle = cur_task = (TaskHandle_t)(uintptr_t)0x1001;

    /* Reset quiesce list & providers. */
    owners = NULL;
    sealed = 0;
    atomic_store(&armed_classes, 0);
    atomic_store(&excluded, 0);
    atomic_store(&recorded_orders, 0);
    static struct a733_clock_holder clock_holders[16];
    memset(&providers, 0, sizeof(providers));
    memset(clock_holders, 0, sizeof(clock_holders));
    assert(a733_clock_leases_init(&providers.shared.clocks, a733_counter_clock_now,
           &providers.shared.counter, clock_holders, 16) == 1);
    memset(&os_dma_owner, 0, sizeof(os_dma_owner));
    os_dma_owner.bound_us = DMA0_OWNER_BOUND_US;
    memset(&dma, 0, sizeof(dma));
    dma.irq_masked = 1;
    audio = NULL;
    memset(&audio_quiesce, 0, sizeof(audio_quiesce));
    audio_quiesce.owner = OS_QUIESCE_AUDIO;
    audio_quiesce.order = OS_QUIESCE_DEVICES;
    audio_quiesce.step = audio_quiesce_step;
    audio_quiesce.device = OS_QUIESCE_DEVICE(OS_SERVICE_AUDIO);
    capture_bound = 0;
    released_buffer = NULL;

    /* Reset hardware registers to valid EL3-adopted state (apps/os/dma-open.c). */
    reg_xo = UINT32_C(0x10000002);                     /* DCXO enabled + stable, 24 MHz */
    memset(reg_ccu, 0, sizeof(reg_ccu));
    reg_ccu[0x000u / 4u] = UINT32_C(0xf8000000) | (99u << 8) | (99u << 16); /* PLL_REF: N=100, M=100 -> 24 MHz */
    reg_ccu[0x0a0u / 4u] = UINT32_C(0xfe000000) | (99u << 8) | (1u << 20);  /* PLL_PERI0: N=100, P0=2 -> 1.2 GHz */
    reg_ccu[0x0a8u / 4u] = 0;                          /* PAT0 */
    reg_ccu[0x0acu / 4u] = 0;                          /* PAT1 */
    reg_ccu[0x1908u / 4u] = UINT32_C(0x0a000a00);      /* PERI0 600M branch gates cfg */
    reg_ccu[0x1988u / 4u] = UINT32_C(0x0a000000);      /* PERI0 600M branch gates status */
    static const uint32_t fab[3] = A733_BOARD_FABRIC;
    reg_ccu[0x500u / 4u] = fab[0];                     /* AHB */
    reg_ccu[0x580u / 4u] = fab[1];                     /* NSI */
    reg_ccu[0x588u / 4u] = fab[2];                     /* MBUS */
    reg_ccu[0x704u / 4u] = UINT32_C(0x00010001);       /* DMA0 BGR: reset=1, gating=1 */
    reg_ccu[0x5e4u / 4u] = UINT32_C(0x00000001);       /* MBUS DMA0 gate */
    reg_ccu[0x280u / 4u] = BIT(30);                    /* PLL_AUDIO1 cold (LDO on at reset) */
    reg_ccu[0x260u / 4u] = 0x40145500;
    reg_ccu[0x26cu / 4u] = 0x30000000;
    reg_ccu[0x191cu / 4u] = 0x70007; /* AUDIO_GATE reset default */
    reg_ccu[0x199cu / 4u] = UINT32_C(0x00000000);      /* AUDIO_GSTAT cold */
    reg_ccu[0x1200u / 4u] = UINT32_C(0x00000000);      /* I2S0_CLK cold */
    reg_ccu[0x120cu / 4u] = UINT32_C(0x00000000);      /* I2S0_BGR cold */

    memset(reg_gic, 0, sizeof(reg_gic));
    reg_gic[(0x400u + (DMA0_INTID & ~3u)) / 4u] =
        (uint32_t)A733_GIC_NS_VIEW(DMA0_IRQ_STORED_PRIORITY) << ((DMA0_INTID & 3u) * 8u);
    hw_gic_route = 0; /* core 0 */
    hw_irq_masked_flag = 1;
    hw_irq_started_flag = 0;
    hw_irq_retired_flag = 0;

    memset(&hw_dma, 0, sizeof(hw_dma));
    hw_dma.auto_gate = 4u;
    hw_dma.cpu_route = OS_DMA0_CPU_ROUTE;
    hw_dma.mcu_route = 0u;
    memset(reg_i2s, 0, sizeof(reg_i2s));
}

static void boot_services(int with_copy_mem)
{
    if (with_copy_mem) assert(os_dma_memory() == 1);
    assert(os_dma_start() == 1);
    assert(os_capture_start() == 1);
}

static void trigger_os_stop(void)
{
    stop_requested_flag = 1;
    unsigned at = 0;
    for (unsigned i = 0; i < 16u; ++i) {
        (void)os_quiesce_step_to(board_fail_note, OS_QUIESCE_DEVICES, &at);
        dma_task_once();
        if (os_quiesce_result(&audio_quiesce) != OS_QUIESCE_PENDING &&
            os_quiesce_result(&os_dma_owner.quiesce) != OS_QUIESCE_PENDING)
            break;
    }
}

/* --- Test 1: Untouched before first open + clean idle OS stop ------------------------------------------------------- */
static void test_untouched_and_idle_stop(void)
{
    reset_all();
    boot_services(1);
    dma_task_once();
    assert(mmio_reads == 0 && mmio_writes == 0 && at_calls == 0 && lock_enters == 0 && shared_updates == 0);
    assert(active_pin_leases == 0 && !hw_irq_started_flag);
    /* Before adoption, ss_dma_owner_stats returns 0 (unadmitted). */
    struct ss_dma_owner_stats st;
    memset(&st, 0xaa, sizeof(st));
    assert(ss_dma_owner_stats(&st) == 0);
    for (size_t i = 0; i < sizeof(st); ++i) assert(((uint8_t *)&st)[i] == 0xaa);

    /* Idle OS stop touches no hardware and completes immediately. */
    assert(audio_quiesce_step(&audio_quiesce) == OS_QUIESCE_DONE);
    assert(dma_quiesce_step(&os_dma_owner.quiesce) == OS_QUIESCE_DONE);
    assert(mmio_reads == 0 && mmio_writes == 0 && active_pin_leases == 0);
    /* Deadline registration can fail before open or while starting the
     * service. A suspended DMA owner cannot help with shutdown. */
    const struct ss_audio_format fmt = {16000, 1, 16, 160, 160, 0};
    reset_all();
    boot_services(1);
    atomic_store(&os_dma_owner.unserved, 1);
    const size_t used = arena_used;
    assert(ss_capture_open(&fmt) == -1 && ss_i2s_capture_start(&fmt, 1) == -1);
    assert(ss_i2s_play(16000, 1, (const int16_t[]){0}, 2) == -1);
    assert(!svc_opened[OS_SERVICE_AUDIO] && arena_used == used && !mmio_reads && !mmio_writes);

    reset_all();
    boot_services(1);
    fail_owner_on_open = 1;
    assert(ss_i2s_capture_start(&fmt, 1) == -1 && svc_opened[OS_SERVICE_AUDIO]);
    assert(!atomic_load(&audio->requested) && !owner_notifies && released_buffer);
    assert(audio_quiesce_step(&audio_quiesce) == OS_QUIESCE_DONE);
    assert(dma_quiesce_step(&os_dma_owner.quiesce) == OS_QUIESCE_DONE);
    assert(!mmio_reads && !mmio_writes && !shared_updates);
    puts("PASS test 1: idle shutdown and refusal with no DMA worker");
}

/* --- Test 2: DMA0 adoption + ch1 RAM copy lifecycle + zero steady-state AT/locks + stats guards --------------------- */
static void test_ram_copy_lifecycle(void)
{
    reset_all();
    boot_services(1);

    struct ss_dma_buffers bufs = {0};
    cur_task = os_dma_owner.task;
    assert(ss_dma_open(&bufs) == -1 && !svc_opened[OS_SERVICE_DMA]);
    cur_task = worker;
    assert(ss_dma_open(&bufs) == 0);
    assert(ss_dma_wait_until(sim_now_us) == 0);
    assert(ss_dma_wait_until(UINT64_MAX) == 1);
    cur_task = main_task_handle;
    assert(ss_dma_open(&bufs) == -1 && !bufs.source);
    assert(ss_dma_wait_until(UINT64_MAX) == -1 && ss_dma_submit(0, 0, 1) == -1);
    cur_task = worker;
    assert(ss_dma_open(&bufs) == 1 && bufs.bytes == 4096u && bufs.source && bufs.destination);
    assert(svc_ready[OS_SERVICE_DMA] == 1 && dma.irq_started == 1 && hw_irq_masked_flag == 1);
    assert(at_calls > 0 && lock_enters == 1);

    /* One idle tick puts owner into waiting==1. */
    dma_task_once();
    struct ss_dma_owner_stats s0 = {0};
    assert(ss_dma_owner_stats(&s0) == 1 && s0.waits > 0 && s0.retired == 0);

    /* Snapshot AT/lock/shared_update counts BEFORE steady-state copies. */
    const unsigned at_before = at_calls;
    const unsigned locks_before = lock_enters;
    const unsigned updates_before = shared_updates;

    assert(ss_dma_submit(0, 0, 0) == -1 && ss_dma_submit(0, 0, bufs.bytes + 1) == -1);
    assert(ss_dma_submit(UINT32_MAX, 0, 2) == -1 && ss_dma_submit(0, bufs.bytes - 1, 2) == -1);
    const struct { unsigned from, to, bytes, width_code; } jobs[] = {
        {0, 0, 4096, 2}, {4095, 0, 1, 0}, {66, 4028, 68, 1}, {128, 127, 64, 0}
    };
    for (unsigned job = 0; job < sizeof jobs / sizeof *jobs; ++job) {
        const unsigned n = jobs[job].bytes, from = jobs[job].from, to = jobs[job].to;
        uint8_t *src = bufs.source, *dst = bufs.destination;
        for (unsigned i = 0; i < bufs.bytes; ++i) {
            src[i] = (uint8_t)(i * 19u + job * 41u);
            dst[i] = 0xa5u;
        }
        assert(ss_dma_submit(from, to, n) == 0);
        assert(ss_dma_submit(from, to, n == 1 ? 2 : 1) == -1);
        if (job) assert(ss_dma_submit(from - 1, to, n) == -1);
        assert(ss_dma_wait_until(UINT64_MAX) == 1);
        assert(ss_dma_close() == -1);
        if (to) assert(ss_dma_submit(from, to - 1, n) == -1);
        assert(ss_dma_submit(from, to, n) == 1);
        assert(ss_dma_complete() == 0);
        assert(ss_dma_wait_until(sim_now_us + 1000) == 1);
        assert(ss_dma_complete() == 1);
        const uint32_t config = desc_word(dma.copy_desc, 0);
        assert(((config >> 9) & 3) == jobs[job].width_code && ((config >> 25) & 3) == jobs[job].width_code);
        assert(desc_word(dma.copy_desc, 3) == n);
        for (unsigned i = 0; i < bufs.bytes; ++i)
            assert(dst[i] == (i >= to && i < to + n ? (uint8_t)((from + i - to) * 19u + job * 41u) : 0xa5u));
        assert(ss_dma_reap() == 0);
        pump_owner(4);
        assert(ss_dma_reap() == 1);
    }

    /* Zero AT walks, zero global locks, zero shared CCU writes during steady-state RAM copies. */
    assert(at_calls == at_before);
    assert(lock_enters == locks_before);
    assert(shared_updates == updates_before);

    struct ss_dma_owner_stats s1 = {0};
    assert(ss_dma_owner_stats(&s1) == 1 && s1.irqs >= 4u && s1.deadline_expiries == 0 && s1.retired == 0);

    assert(ss_dma_close() == 0);
    pump_owner(4);
    assert(ss_dma_retire() == -1); /* Collect the acknowledged close first. */
    assert(ss_dma_close() == 1);
    cur_task = main_task_handle;
    assert(ss_dma_retire() == -1);
    cur_task = worker;
    assert(ss_dma_retire() == 1);
    cur_task = main_task_handle;
    assert(ss_dma_open(&bufs) == -1 && !atomic_load(&dma.copy.client));
    assert(ss_dma_owner_stats(&s1) == 1 && s1.retired == 1);

    /* Stats guard checks: wrong caller, NULL, quiesce requested. */
    struct ss_dma_owner_stats guard;
    memset(&guard, 0x55, sizeof(guard));
    cur_task = (TaskHandle_t)(uintptr_t)0x9999;
    assert(ss_dma_owner_stats(&guard) == 0);
    assert(guard.waits == UINT64_C(0x5555555555555555));
    /* os_dma_stats_snapshot allows supervisor/other tasks. */
    assert(os_dma_stats_snapshot(&guard) == 1 && guard.irqs >= 3u);
    cur_task = main_task_handle;
    assert(ss_dma_owner_stats(NULL) == 0);

    /* OS stop cleanly retires INTID 143, verifies adopted state and releases clock lease. A handler on another core is
     * still active when the stop begins: the close waits for it and then retires the line. */
    reg_gic[(0x300u + DMA0_GIC_WORD) / 4u] |= DMA0_GIC_BIT;
    hw_handler_polls = 3;
    trigger_os_stop();
    assert(os_quiesce_result(&os_dma_owner.quiesce) == OS_QUIESCE_DONE);
    assert(hw_handler_polls == 0 && !(reg_gic[(0x300u + DMA0_GIC_WORD) / 4u] & DMA0_GIC_BIT));
    assert(hw_irq_retired_flag == 1 && dma.token.id == 0);
    puts("PASS test 2: DMA0 adoption, ch1 RAM copy lifecycle, zero steady-state AT/locks and stats guards");
}

/* --- Test 3: ss_capture_open / ss_capture finite capture (2 generations, 4 lengths, headroom, format rules) --------- */
static void test_scalar_capture(void)
{
    static const uint32_t lengths[] = {160u, 16000u, 20480u, 80000u};
    for (unsigned li = 0; li < sizeof(lengths) / sizeof(*lengths); ++li) {
        reset_all();
        boot_services(1);

        /* Bad formats refused BEFORE touching hardware or faulting audio. */
        const struct ss_audio_format bad_bits = {16000, 1, 24, 16000, 16000, 0};
        const struct ss_audio_format bad_rate = {22051, 1, 16, 16000, 16000, 0};
        const struct ss_audio_format bad_ch   = {16000, 3, 16, 16000, 16000, 0};
        const size_t used = arena_used;
        assert(ss_capture_open(&bad_bits) == -1);
        assert(ss_capture_open(&bad_rate) == -1);
        assert(ss_capture_open(&bad_ch) == -1);
        assert(ss_i2s_capture_start(&bad_rate, 1) == -1 && arena_used == used);
        assert(mmio_reads == 0 && mmio_writes == 0 && !os_audio_failed());

        const struct ss_audio_format fmt = {16000u, 1u, 16u, lengths[li], lengths[li], 0};
        assert(ss_capture_open(&fmt) == 1);
        /* Identical repeated open returns 1; different format returns -1. */
        assert(ss_capture_open(&fmt) == 1);
        const struct ss_audio_format diff = {48000u, 1u, 16u, lengths[li], lengths[li], 0};
        assert(ss_capture_open(&diff) == -1);

        /* Fill caller 64-byte headroom with sentinel. */
        uint8_t *base = audio->client.buffer - SS_CAPTURE_HEADROOM;
        memset(base, 0x5cu, SS_CAPTURE_HEADROOM);
        assert(ss_i2s_wait_until(sim_now_us) == -1);

        const size_t total_bytes = (size_t)lengths[li] * 2u;
        const unsigned periods = (unsigned)((total_bytes + OS_AUDIO_CAPTURE_PERIOD_BYTES - 1u) /
                                            OS_AUDIO_CAPTURE_PERIOD_BYTES);
        for (uint32_t gen = 1u; gen <= 2u; ++gen) {
            void *pcm = NULL;
            size_t bytes = 0;
            cur_task = worker;
            assert(ss_capture_open(&fmt) == -1 && ss_capture(gen, &pcm, &bytes) == -1);
            assert(ss_capture_close() == -1 && !released_buffer);
            cur_task = main_task_handle;
            assert(ss_capture(gen, &pcm, &bytes) == 0);
            assert(ss_i2s_wait_until(sim_now_us) == 0);
            pump_owner(4);
            assert(hw_dma.ch[0].enable == 1u && active_pin_leases == 1u);

            const uint64_t started = sim_now_us;
            const unsigned at_before = at_calls;
            const unsigned locks_before = lock_enters;
            const unsigned updates_before = shared_updates;
            for (unsigned p = 0; p < periods; ++p) {
                const uint32_t base_sample = gen * 1000000u + p * (OS_AUDIO_CAPTURE_PERIOD_BYTES / 2u);
                hw_deliver_i2s_period(base_sample, 0, 128000);
                pump_owner(4);
                /* Zero AT walks and zero global locks during steady-state finite periods (before final stop). */
                if (p + 1u < periods) {
                    assert(at_calls == at_before && lock_enters == locks_before && shared_updates == updates_before);
                }
            }
            assert(ss_i2s_wait_until(sim_now_us) == 1);
            assert(ss_capture(gen, &pcm, &bytes) == 1);
            assert(pcm == base + SS_CAPTURE_HEADROOM && bytes == total_bytes);
            if (lengths[li] == 160u) {
                assert(bytes == 320u && sim_now_us - started == 128000u);
                cur_task = worker;
                assert(ss_capture(gen, &pcm, &bytes) == -1 && ss_capture_close() == -1);
                cur_task = main_task_handle;
            }
            assert(active_pin_leases == 0u); /* pins released between runs */
            /* Verify exact PCM bytes and untouched 64-byte headroom. */
            for (unsigned i = 0; i < SS_CAPTURE_HEADROOM; ++i)
                assert(base[i] == 0x5cu);
            const uint8_t *out = pcm;
            for (uint32_t s = 0; s < lengths[li]; ++s) {
                const uint16_t want = (uint16_t)((gen * 1000000u + s) * 37u + 13u);
                const uint16_t got = (uint16_t)out[2u * s] | ((uint16_t)out[2u * s + 1u] << 8);
                assert(got == want);
            }
        }
        assert(ss_capture_close() == 1 && released_buffer == base);
        trigger_os_stop();
        assert(os_quiesce_result(&audio_quiesce) == OS_QUIESCE_DONE);
        assert(os_quiesce_result(&os_dma_owner.quiesce) == OS_QUIESCE_DONE);
        assert((reg_ccu[0x280u / 4u] & BIT(31)) == 0); /* PLL_AUDIO1 disabled */
    }
    puts("PASS test 3: ss_capture_open / ss_capture (2 gens, 160/16000/20480/80000 frames, headroom, format rules)");
}

/* --- Test 4: os_audio_stream_* finite mode (full-ring drop + configure rules) --------------------------------------- */
static void test_stream_finite_and_ring(void)
{
    reset_all();
    boot_services(1);

    /* Five milliseconds of mono PCM ends partway through a cache line.
     * Restart with the default period on the same DMA pages. */
    const struct ss_audio_format mono = {.rate_hz = 16000, .bits = 16, .channels = 1};
    struct ss_i2s_period period;
    const size_t used = arena_used;
    assert(ss_i2s_capture_start_sized(&mono, 1, 162) == -1 && arena_used == used);
    assert(ss_i2s_capture_start_sized(&mono, 1, 160) == 1);
    pump_owner(4);
    assert(desc_word(audio->descs, 3) == 160);
    hw_deliver_i2s_period(0, 0, 5000); pump_owner(4);
    assert(ss_i2s_capture_read(&period) == 1 && period.bytes == 160 && period.frames == 80);
    assert(ss_i2s_capture_release() == 1 && ss_i2s_capture_stop() == 0);
    pump_owner(4);
    assert(ss_i2s_capture_stop() == 1 && released_buffer == period.data);
    released_buffer = NULL;

    /* Hold the sole public slot over one completion. The next read must
     * expose that gap and the owner's time, even after a delayed read. */
    const struct ss_audio_format fmt = {.rate_hz = 48000, .bits = 16, .channels = 2};
    assert(ss_i2s_capture_start(&fmt, 1) == 1);
    pump_owner(4);
    assert(ss_i2s_wait_until(sim_now_us) == 0);
    const unsigned wakes = task_wakes;
    hw_deliver_i2s_period(0, 0, 21333); pump_owner(4);
    assert(task_wakes > wakes && ss_i2s_wait_until(sim_now_us) == 1);
    assert(ss_i2s_capture_read(&period) == 1 && !period.sequence && !period.lost_frames);
    assert(period.bytes == SS_I2S_CAPTURE_PERIOD_BYTES && period.frames == 1024);
    hw_deliver_i2s_period(2048, 0, 21333); pump_owner(4);
    assert(period.data[1] == 0 && ss_i2s_capture_release() == 1);
    assert(ss_i2s_capture_read(&period) == 0);
    hw_deliver_i2s_period(4096, 0, 21333); pump_owner(4);
    sim_now_us += 100;
    assert(ss_i2s_capture_read(&period) == 1 && period.sequence == 2);
    assert(period.first_frame == 2048 && period.lost_frames == 1024);
    assert(period.observed_before_us <= period.observed_after_us && period.observed_after_us < sim_now_us);
    assert(ss_i2s_capture_stop() == 0 && ss_i2s_wait_until(sim_now_us) == 0);
    pump_owner(4);
    assert(ss_i2s_wait_until(sim_now_us) == 1 && ss_i2s_capture_stop() == 0 && !released_buffer);
    assert(ss_i2s_capture_release() == 1 && ss_i2s_capture_stop() == 1 && released_buffer == period.data);

    uint8_t *ring_buf = arena_alloc(4u * 4096u, 4096u);
    const struct os_audio_stream_config cfg = {
        .format = {48000u, 2u, 16u, 0, 0},
        .period_bytes = 4096u,
        .periods = 2u,
        .buffer = ring_buf,
        .buffer_bytes = 4u * 4096u,
    };
    assert(os_audio_stream_configure(&cfg) == 1);
    assert(os_audio_stream_start() == 1);
    pump_owner(4);
    /* Configure refused after start (returns 0). */
    assert(os_audio_stream_configure(&cfg) == 0);

    /* Deliver 3 periods without releasing: 3rd drops, advancing first_frame gap when 4th is read. */
    hw_deliver_i2s_period(0u, 0, 21333); pump_owner(4);
    hw_deliver_i2s_period(2048u, 0, 21333); pump_owner(4);
    hw_deliver_i2s_period(4096u, 0, 21333); pump_owner(4); /* ring full (2 unreleased) -> dropped */

    struct os_audio_period p0, p1, p2;
    assert(os_audio_stream_read(&p0) == 1 && p0.first_frame == 0u && p0.frames == 1024u);
    assert(os_audio_stream_release() == 1);
    assert(os_audio_stream_read(&p1) == 1 && p1.first_frame == 1024u);
    assert(os_audio_stream_release() == 1);
    assert(os_audio_stream_read(&p2) == 0);

    hw_deliver_i2s_period(6144u, 0, 21333); pump_owner(4);
    assert(os_audio_stream_read(&p2) == 1 && p2.first_frame == 3072u); /* frame 2048..3071 dropped */
    assert(os_audio_stream_stop() == 0);
    pump_owner(4);
    assert(os_audio_stream_stop() == 1);
    assert(active_pin_leases == 0);

    /* Restart with p2 still held. Its slot belongs to the new run. */
    assert(os_audio_stream_start() == 1 && os_audio_stream_release() == -1);
    assert(os_audio_stream_read(&p0) == 0);
    pump_owner(4);
    hw_deliver_i2s_period(8192u, 0, 21333); pump_owner(4);
    assert(os_audio_stream_read(&p0) == 1 && p0.first_frame == 0 && p0.data == ring_buf);
    assert(os_audio_stream_release() == 1);

    trigger_os_stop();
    assert(os_quiesce_result(&audio_quiesce) == OS_QUIESCE_DONE);
    assert(os_quiesce_result(&os_dma_owner.quiesce) == OS_QUIESCE_DONE);
    puts("PASS test 4: os_audio_stream finite mode, full-ring drop and configure rules");
}

/* --- Test 5: os_audio_stream_* cyclic mode (single copy, no staging, wrap >2x, overrun fault) ----------------------- */
static void test_stream_cyclic(void)
{
    reset_all();
    assert(os_dma_memory() == 1);
    assert(os_dma_start() == 1);

    uint8_t *ring_buf = arena_alloc(5u * 4096u, 4096u);
    const struct os_audio_stream_config cfg = {
        .format = {16000u, 1u, 16u, 0, 0},
        .period_bytes = 4096u,
        .periods = 4u,
        .buffer = ring_buf,
        .buffer_bytes = 5u * 4096u,
        .cyclic = 1u,
    };
    assert(os_audio_stream_open(&cfg) == 1);
    assert(os_audio_stream_start() == 1);
    pump_owner(4);
    assert(hw_dma.ch[0].enable == 1u && hw_dma.ch[0].irq_en == DMA0_IRQ_CYCLIC);

    /* Verify circular 4-descriptor ring in DMA0 ch0. */
    uint32_t d0 = hw_dma.ch[0].active_desc;
    uint32_t cur = d0;
    for (unsigned i = 0; i < 4u; ++i) {
        const struct a733_dma_descriptor *d = (const struct a733_dma_descriptor *)pa_to_host(cur, sizeof(*d));
        assert(desc_word(d, 3) == 4096u && desc_word(d, 5) != DMA_LINK_END);
        cur = desc_word(d, 5);
    }
    assert(cur == d0);

    const unsigned at_before = at_calls;
    const unsigned locks_before = lock_enters;
    const unsigned updates_before = shared_updates;

    /* Deliver 10 periods (2.5x ring wrap). With 1-period guard, period N becomes readable on IRQ N+1. */
    unsigned read_count = 0;
    for (unsigned p = 0; p < 10u; ++p) {
        hw_deliver_i2s_period(p * 2048u, 1, 128000);
        pump_owner(4);
        assert(!os_audio_failed());
        struct os_audio_period out;
        while (os_audio_stream_read(&out) == 1) {
            assert(out.frames == 2048u && out.first_frame == (uint64_t)read_count * 2048u);
            assert(out.observed_after_us >= out.observed_before_us);
            const uint8_t *b = out.data;
            for (unsigned s = 0; s < 2048u; ++s) {
                const uint16_t want = (uint16_t)((read_count * 2048u + s) * 37u + 13u);
                const uint16_t got = (uint16_t)b[2u * s] | ((uint16_t)b[2u * s + 1u] << 8);
                assert(got == want);
            }
            assert(os_audio_stream_release() == 1);
            ++read_count;
        }
    }
    assert(read_count == 9u); /* 1-period guard holds period 9 until period 10 arrives */
    assert(at_calls == at_before && lock_enters == locks_before && shared_updates == updates_before);

    /* Inject bad cyclic rx_position: period 10 safely holds back; period 11 trips the 1-period overrun guard and faults audio. */
    inject_cyclic_postcheck_fail = 1;
    hw_deliver_i2s_period(10u * 2048u, 1, 128000);
    pump_owner(4);
    assert(!os_audio_failed());
    struct os_audio_period held;
    assert(os_audio_stream_read(&held) == 0); /* unverified period was not published */
    hw_deliver_i2s_period(11u * 2048u, 1, 128000);
    pump_owner(4);
    assert(os_audio_failed() && svc_absent[OS_SERVICE_AUDIO] == 1 && active_pin_leases == 0);
    assert(hw_dma.ch[0].enable == 0);
    puts("PASS test 5: os_audio_stream cyclic mode (single copy, wrap, guard, postcheck fault)");
}

/* --- Test 6: Concurrent ch0 I2S capture + ch1 RAM copy sharing INTID 143 -------------------------------------------- */
static void test_concurrent_i2s_and_copy(void)
{
    reset_all();
    boot_services(1);

    struct ss_dma_buffers bufs = {0};
    assert(ss_dma_open(&bufs) == 0);
    pump_owner(4);
    assert(ss_dma_open(&bufs) == 1);

    uint8_t *ring_buf = arena_alloc(5u * 4096u, 4096u);
    const struct os_audio_stream_config cfg = {
        .format = {16000u, 1u, 16u, 0, 0},
        .period_bytes = 4096u, .periods = 4u,
        .buffer = ring_buf, .buffer_bytes = 5u * 4096u,
    };
    assert(os_audio_stream_configure(&cfg) == 1);
    assert(os_audio_stream_start() == 1);
    pump_owner(4);

    for (unsigned round = 0; round < 4u; ++round) {
        uint8_t *src = bufs.source, *dst = bufs.destination;
        for (unsigned i = 0; i < bufs.bytes; ++i) {
            src[i] = (uint8_t)(i * 11u + round * 7u);
            dst[i] = 0u;
        }
        assert(ss_dma_submit(0, 0, bufs.bytes) == 0);
        pump_owner(2);
        hw_deliver_i2s_period(round * 2048u, 0, 128000);
        pump_owner(6);
        assert(ss_dma_submit(0, 0, bufs.bytes) == 1);
        assert(ss_dma_complete() == 1);
        for (unsigned i = 0; i < bufs.bytes; ++i)
            assert(dst[i] == (uint8_t)(i * 11u + round * 7u));
        assert(ss_dma_reap() == 0);
        pump_owner(4);
        assert(ss_dma_reap() == 1);

        struct os_audio_period out;
        assert(os_audio_stream_read(&out) == 1 && out.first_frame == (uint64_t)round * 2048u);
        assert(os_audio_stream_release() == 1);
    }

    /* Active stop of BOTH channels simultaneously during OS stop. */
    assert(ss_dma_submit(0, 0, bufs.bytes) == 0);
    inject_copy_stall = 1; /* keep ch1 actively running when OS stop arrives */
    pump_owner(4);
    assert(hw_dma.ch[0].enable == 1u && hw_dma.ch[1].enable == 1u);

    trigger_os_stop();
    assert(os_quiesce_result(&audio_quiesce) == OS_QUIESCE_DONE);
    assert(os_quiesce_result(&os_dma_owner.quiesce) == OS_QUIESCE_DONE);
    assert(hw_dma.ch[0].enable == 0 && hw_dma.ch[1].enable == 0);
    assert(hw_irq_retired_flag == 1 && active_pin_leases == 0 && dma.token.id == 0);
    assert((reg_ccu[0x280u / 4u] & BIT(31)) == 0);
    puts("PASS test 6: concurrent ch0 I2S + ch1 RAM copy and active-load OS stop quiesce");
}

/* --- Test 7: Audio fault containment leaves ch1 RAM copy running ---------------------------------------------------- */
static void verify_copy_still_works(void)
{
    struct ss_dma_buffers bufs = {0};
    assert(ss_dma_open(&bufs) == 0);
    pump_owner(4);
    assert(ss_dma_open(&bufs) == 1);
    memset(bufs.source, 0x3cu, bufs.bytes);
    memset(bufs.destination, 0x00u, bufs.bytes);
    assert(ss_dma_submit(0, 0, bufs.bytes) == 0);
    pump_owner(4);
    assert(ss_dma_submit(0, 0, bufs.bytes) == 1);
    pump_owner(4);
    assert(ss_dma_complete() == 1);
    assert(((uint8_t *)bufs.destination)[123] == 0x3cu);
    assert(ss_dma_reap() == 0); pump_owner(4); assert(ss_dma_reap() == 1);
    assert(ss_dma_close() == 0); pump_owner(4); assert(ss_dma_close() == 1);
}

static void check_partial_start(unsigned clock_step, unsigned cyclic)
{
    reset_all();
    assert(os_dma_memory() == 1 && os_dma_start() == 1);
    const uint32_t module = BIT(20) | 7u, bus = BIT(4);
    reg_ccu[0x1200u / 4u] = module;
    reg_ccu[0x120cu / 4u] = bus;
    hw_dma.ch[0].desc = DMA_LINK_END;
    fail_local_update = clock_step;
    inject_irq_readback = !clock_step && !cyclic;
    inject_initial_package = !clock_step && cyclic;
    const struct os_audio_stream_config cfg = {
        .format = {16000u, 1u, 16u, 0, 0}, .period_bytes = 4096u, .periods = 4u,
        .buffer = arena_alloc(5u * 4096u, 4096u), .buffer_bytes = 5u * 4096u, .cyclic = cyclic,
    };
    assert(os_audio_stream_open(&cfg) == 1);
    assert(os_audio_stream_start() == 1);
    pump_owner(4);
    assert(os_audio_failed() && !os_dma0_is_failed());
    assert(audio_quiesce.value >> 24 == (clock_step ? AUD_F_LOCAL_HW : AUD_F_DMA_CH));
    assert((hw_dma.ch[0].active_desc != 0) == (!clock_step && cyclic));
    assert(!hw_dma.ch[0].enable && !hw_dma.ch[0].irq_en && hw_dma.ch[0].desc == DMA_LINK_END);
    assert(reg_ccu[0x1200u / 4u] == module && reg_ccu[0x120cu / 4u] == bus);
    assert(!active_pin_leases && !audio->local_token.id && atomic_load(&audio_quiesce.contained));
    verify_copy_still_works();
    trigger_os_stop();
    assert(os_quiesce_result(&audio_quiesce) == OS_QUIESCE_DONE);
    assert(os_quiesce_result(&os_dma_owner.quiesce) == OS_QUIESCE_DONE);
}

static void test_audio_fault_containment(void)
{
    /* 7a: PLL_AUDIO1 lock timeout -> audio faults, ch1 RAM copy still succeeds. */
    reset_all();
    boot_services(1);
    inject_pll_no_lock = 1;
    const struct ss_audio_format fmt = {16000u, 1u, 16u, 16000u, 16000u, 0};
    assert(ss_capture_open(&fmt) == -1);
    assert(os_audio_failed() && svc_absent[OS_SERVICE_AUDIO] == 1 && !os_dma0_is_failed());
    assert((reg_ccu[0x280u / 4u] & BIT(31)) == 0 && active_pin_leases == 0);
    verify_copy_still_works();

    /* 7b: Pin lease failure -> audio faults, ch1 RAM copy still succeeds. */
    reset_all();
    boot_services(1);
    inject_pin_fail = 1;
    assert(ss_capture_open(&fmt) == 1);
    void *pcm = NULL; size_t bytes = 0;
    assert(ss_capture(1, &pcm, &bytes) == 0);
    pump_owner(4);
    assert(os_audio_failed() && ss_capture(1, &pcm, &bytes) == -1 && !os_dma0_is_failed());
    assert(ss_capture_open(&fmt) == -1);
    verify_copy_still_works();

    /* 7c: I2S0 RX FIFO overrun mid-capture -> audio faults, ch1 RAM copy still succeeds. */
    reset_all();
    boot_services(1);
    assert(ss_capture_open(&fmt) == 1);
    assert(ss_capture(1, &pcm, &bytes) == 0);
    pump_owner(4);
    inject_i2s_overrun = 1;
    hw_deliver_i2s_period(0u, 0, 128000);
    pump_owner(4);
    assert(os_audio_failed() && active_pin_leases == 0 && hw_dma.ch[0].enable == 0 && !os_dma0_is_failed());
    verify_copy_still_works();
    check_partial_start(0, 1);
    check_partial_start(0, 0);
    for (unsigned step = 1; step <= 4; ++step) check_partial_start(step, 0);
    /* Stop times out if channel 0 ignores disable. A second close of the
     * cleared software state must never count as successful containment. */
    reset_all();
    boot_services(1);
    assert(ss_capture_open(&fmt) == 1);
    assert(ss_capture(1, &pcm, &bytes) == 0);
    pump_owner(4);
    assert(hw_dma.ch[0].enable && os_audio_stream_stop() == 0);
    reject_disable = 1;
    const uint64_t before = sim_now_us;
    pump_owner(4);
    assert(sim_now_us - before == DMA0_STOP_TIMEOUT_US);
    assert(os_audio_failed() && hw_dma.ch[0].enable && !atomic_load(&audio_quiesce.contained));
    assert(ss_capture_close() == -1 && !released_buffer);
    trigger_os_stop();
    assert(os_quiesce_result(&audio_quiesce) == OS_QUIESCE_FAULT);
    assert(os_quiesce_result(&os_dma_owner.quiesce) == OS_QUIESCE_FAULT);
    assert(a733_clock_token_status(&providers.shared.clocks, &dma.token) == A733_CLOCK_OK);
    assert(a733_clock_token_status(&providers.shared.clocks, &audio->local_token) == A733_CLOCK_OK);
    assert(a733_clock_token_status(&providers.shared.clocks, &audio->audio_token) == A733_CLOCK_OK);
    puts("PASS test 7: partial clock and DMA starts leave ch1 working, stuck ch0 fails shutdown");
}

/* --- Test 8: DMA0 adoption refusal (unadmitted stats == 0) & ch1 timeout (admitted stats == 1) ---------------------- */
static void test_dma_faults_and_stats_distinction(void)
{
    /* 8a: Bad GIC route prevents adoption -> ss_dma_owner_stats returns 0 (unadmitted). */
    reset_all();
    boot_services(1);
    hw_gic_route = UINT64_C(2) << 8; /* wrong core */
    struct ss_dma_buffers bufs = {0};
    assert(ss_dma_open(&bufs) == 0);
    pump_owner(4);
    assert(ss_dma_open(&bufs) == -1 && os_dma0_is_failed());
    struct ss_dma_owner_stats st = {0};
    assert(ss_dma_owner_stats(&st) == 0); /* unadmitted: distinguishes "not available" from post-adoption failure */
    assert(svc_absent[OS_SERVICE_DMA] == 1);

    /* A timed-out copy may release DMA0 only if channel 1 drains. */
    for (unsigned stuck = 0; stuck <= 1; ++stuck) {
        reset_all();
        boot_services(1);
        assert(ss_dma_open(&bufs) == 0);
        pump_owner(4);
        assert(ss_dma_open(&bufs) == 1);
        inject_copy_stall = 1;
        reject_disable = stuck ? BIT(1) : 0;
        assert(ss_dma_submit(0, 0, bufs.bytes) == 0);
        pump_owner(4);
        assert(ss_dma_submit(0, 0, bufs.bytes) == 1);
        assert(ss_dma_complete() == 0);
        sim_now_us += DMA0_COPY_TIMEOUT_US + 1000u;
        sim_wait_result = SUNSTONE_DEADLINE_EXPIRED;
        pump_owner(4);
        assert(os_dma0_is_failed() && ss_dma_complete() == -1);
        assert(ss_dma_owner_stats(&st) == 1 && st.retired == 0);
        assert(hw_dma.ch[1].enable == stuck && dma.contained == !stuck);
        if (stuck)
            assert(a733_clock_token_status(&providers.shared.clocks, &dma.token) == A733_CLOCK_OK);
        else
            assert(hw_irq_retired_flag == 1 && dma.token.id == 0);
        trigger_os_stop();
        assert(os_quiesce_result(&os_dma_owner.quiesce) == (stuck ? OS_QUIESCE_FAULT : OS_QUIESCE_DONE));
        if (stuck)
            assert(a733_clock_token_status(&providers.shared.clocks, &dma.token) == A733_CLOCK_OK);
    }
    puts("PASS test 8: DMA0 adoption refusal (unadmitted) and ch1 timeout containment (admitted)");
}

static void test_output(void)
{
    int16_t samples[2048];
    for (unsigned i = 0; i < 2048; ++i) samples[i] = (int16_t)(i + 1u);
    struct os_audio_stream_config cfg = {
        .format = {48000u, 2u, 16u, 0, 0}, .period_bytes = sizeof(samples), .playback = 1,
    };
    enum { GOOD, DELAYED, SHORT, STUCK, NO_PROGRESS, TOO_EARLY, TOO_LATE,
           UNDERRUN, LATE_UNDERRUN, CANCEL, PIN_BUSY, STOP_FAILED };
    for (unsigned mode = GOOD; mode <= STOP_FAILED; ++mode) {
        reset_all();
        boot_services(1);
        if (mode == GOOD) {
            /* Reuse sequence 1 at a new rate, then switch to stereo playback. */
            for (unsigned rate = 16000; rate <= 32000; rate *= 2) {
                const struct ss_audio_format fmt = {rate, 1, 16, 2048, 2048, 0};
                void *pcm;
                size_t bytes;
                assert(ss_capture_open(&fmt) == 1);
                assert(ss_capture(1, &pcm, &bytes) == 0 && ss_capture_close() == 0);
                pump_owner(4);
                assert(ss_capture_close() == 0);
                hw_deliver_i2s_period(0, 0, 2048000000u / rate);
                pump_owner(4);
                assert(ss_capture(1, &pcm, &bytes) == 1 && bytes == 4096);
                assert(ss_i2s_play(48000, 2, samples, sizeof samples) == -1);
                assert(ss_capture_close() == 1 && released_buffer == (uint8_t *)pcm - SS_CAPTURE_HEADROOM);
                assert(ss_capture(1, &pcm, &bytes) == -1 && ss_i2s_wait_until(sim_now_us) == -1);
            }
        }
        cfg.periods = 1;
        assert(!os_audio_stream_configure(&cfg));
        assert(ss_i2s_play_done() == -1 && ss_i2s_play_stop() == -1 && ss_i2s_wait_until(sim_now_us) == -1);
        assert(ss_i2s_play(44101, 2, samples, sizeof(samples)) == -1);
        assert(ss_i2s_play(48000, 2, samples, 0) == -1);
        assert(ss_i2s_play(48000, 2, samples, 8176u + 4u) == -1);
        assert(ss_i2s_play(48000, 2, samples, sizeof(samples) - 2u) == -1);
        assert(ss_i2s_play(48000, 2, samples, sizeof(samples)) == 1);
        assert(ss_i2s_play(48000, 2, samples, sizeof(samples)) == 0);
        assert(ss_i2s_play(48000, 1, samples, sizeof(samples)) == -1);
        const struct ss_audio_format mic = {16000, 1, 16, 2048, 2048, 0};
        assert(ss_capture_open(&mic) == -1);
        /* Simulate stale count and errors inherited at open. */
        reg_i2s[I2S_TXCNT / 4u] = 4096;
        reg_i2s[I2S_ISTA / 4u] = 0x60;
        inject_pin_fail = mode == PIN_BUSY;
        pump_owner(4);
        if (mode == PIN_BUSY) {
            assert(os_audio_failed() && !active_pin_leases && !hw_dma.ch[0].enable);
            continue;
        }
        assert(!ss_i2s_play_done() && active_pin_leases == 1);
        assert(!reg_i2s[I2S_TXCNT / 4u] && !reg_i2s[I2S_ISTA / 4u]);
        assert((reg_i2s[I2S_CTL / 4u] & 0x107u) == 0x105u && reg_i2s[I2S_ICTL / 4u] == 128u);
        assert(reg_i2s[0x34 / 4] == 0x110003u && reg_i2s[0x48 / 4] == 0x10u);
        const struct a733_dma_descriptor *d = (const void *)pa_to_host(hw_dma.ch[0].active_desc, sizeof(*d));
        assert(((desc_word(d, 0) >> 16) & 0x13fu) == 0x103u && desc_word(d, 2) == 0x02532020u);
        assert(desc_word(d, 3) == sizeof(samples) + 16u && desc_word(d, 5) == DMA_LINK_END);
        const uint16_t *src = (const void *)pa_to_host(desc_word(d, 1), desc_word(d, 3));
        assert(!memcmp(src, samples, sizeof(samples)));
        for (unsigned i = 2048; i < 2056; ++i) assert(!src[i]);
        if (mode == CANCEL || mode == STOP_FAILED) {
            reject_disable = mode == STOP_FAILED;
            assert(ss_i2s_wait_until(sim_now_us) == 0);
            assert(!ss_i2s_play_stop());
            assert(ss_i2s_wait_until(sim_now_us + 20000) == (reject_disable ? -1 : 1));
            assert(ss_i2s_play_stop() == (reject_disable ? -1 : 1));
            assert(ss_i2s_play_done() == -1 && os_audio_failed() == reject_disable);
            trigger_os_stop();
            assert(active_pin_leases == (mode == STOP_FAILED));
            continue;
        }
        if (mode == GOOD) verify_copy_still_works();
        const unsigned before_audio = task_wakes;
        hw_dma.ch[0].enable = 0;
        hw_dma.ch[0].pending |= 4u;
        /* A full 128-word FIFO plus one frame in flight leaves 65 of
         * 1028 stereo frames outstanding. Test both limits and one beyond. */
        const int delayed = mode == DELAYED || mode == UNDERRUN || mode == LATE_UNDERRUN;
        uint32_t queued = delayed ? 1028u : 963u;
        if (mode == NO_PROGRESS) queued = 0;
        if (mode == TOO_EARLY) queued = 962;
        if (mode == TOO_LATE) queued = 1029;
        reg_i2s[I2S_TXCNT / 4u] = queued;
        reg_i2s[I2S_FSTA / 4u] = (delayed ? 128u : 0u) << 16;
        underrun_at_drq_disable = mode == LATE_UNDERRUN;
        if (mode == UNDERRUN) reg_i2s[I2S_ISTA / 4u] = BIT(6);
        pump_owner(4);
        const int good = mode == GOOD || mode == DELAYED;
        if (good || mode == STUCK || mode == SHORT) {
            assert(!ss_i2s_play_done() && active_pin_leases && !reg_i2s[I2S_ICTL / 4u]);
            if (mode != STUCK) reg_i2s[I2S_FSTA / 4u] = 128u << 16;
            reg_i2s[I2S_TXCNT / 4u] = mode == SHORT ? 1027u : queued + 65u;
            reg_i2s[I2S_ISTA / 4u] = BIT(6);
            sim_now_us += 1355; /* 65 frames take 1354.17 us, plus clock truncation. */
            pump_owner(4);
            assert(!ss_i2s_play_done() && active_pin_leases);
            ++sim_now_us;
            pump_owner(4);
        }
        assert(ss_i2s_play_done() == (good ? 1 : -1));
        if (mode == SHORT) assert(audio_quiesce.value == ((AUD_F_TX_DRAIN_COUNT << 24) | 1027u));
        if (mode == NO_PROGRESS || mode == TOO_EARLY || mode == TOO_LATE)
            assert(audio_quiesce.value == ((AUD_F_TX_QUEUE_COUNT << 24) | queued));
        if (mode == GOOD) {
            /* A single stereo frame fits before the first clock. The caller
             * can recycle its source, and a busy submit must leave it intact. */
            assert(task_wakes == before_audio + 1);
            /* Cancellation before the owner runs also wakes the submitter.
             * No hardware starts, and a new request can use the same pages. */
            assert(ss_i2s_play(48000, 2, samples, sizeof samples) == 1);
            assert(!ss_i2s_play_stop());
            pump_owner(4);
            assert(task_wakes == before_audio + 2 && ss_i2s_play_stop() == 1 && ss_i2s_play_done() == -1);
            assert(!hw_dma.ch[0].enable && !active_pin_leases);
            int16_t frame[2] = {13, -7};
            assert(ss_i2s_play(48000, 2, frame, sizeof frame) == 1);
            frame[0] = 0;
            assert(ss_i2s_play(48000, 2, samples, sizeof samples) == 0);
            pump_owner(4);
            assert(desc_word(d, 3) == 32 && src[0] == 13 && (int16_t)src[1] == -7);
            for (unsigned i = 2; i < 16; ++i) assert(!src[i]);
            hw_dma.ch[0].enable = 0;
            hw_dma.ch[0].pending = 4;
            reg_i2s[I2S_FSTA / 4u] = 112u << 16;
            pump_owner(4);
            assert(!ss_i2s_play_done());
            reg_i2s[I2S_FSTA / 4u] = 128u << 16;
            reg_i2s[I2S_TXCNT / 4u] = 8;
            sim_now_us = audio->period_deadline_us;
            pump_owner(4);
            assert(ss_i2s_play_done() == 1 && task_wakes == before_audio + 3);

            /* Rebind the drained stereo clip to raw mono capture, then
             * reuse its samples in a stream with 256-word periods. */
            struct ss_audio_format wide = {44100, 1, 32, 1023, 1023, 33};
            void *pcm;
            size_t bytes;
            assert(ss_capture_open(&wide) == -1);
            wide.valid_bits = 24;
            assert(ss_capture_open(&wide) == 1 && ss_i2s_play_done() == -1);
            assert(ss_capture(1, &pcm, &bytes) == 0);
            pump_owner(4);
            assert(reg_i2s[I2S_FMT0 / 4] == 0x1f77 && (desc_word(d, 0) & 0x06000600) == 0x04000400);
            assert((reg_ccu[0x280/4] & BIT(31)) && reg_ccu[0x260/4] == 0xf8134a00);
            assert(reg_ccu[0x268/4] == 0xa002872b && reg_ccu[0x26c/4] == 0xb8000000);
            assert(reg_ccu[0x1200/4] == (BIT(31) | 3) && reg_i2s[I2S_CLK/4] == (5u << 4));
            assert(audio->audio_token.shared == (A733_CLOCK_AUDIO0 | A733_CLOCK_AUDIO5 | A733_CLOCK_AUDIO1 | A733_CLOCK_REF | A733_CLOCK_OSC));
            hw_deliver_i2s_period(0, 0, 23220);
            pump_owner(4);
            assert(ss_capture(1, &pcm, &bytes) == 1 && bytes == 4092);
            assert(((uint32_t *)pcm)[0] == 0x0032000d);
            uint32_t captured[256];
            memcpy(captured, pcm, sizeof captured);
            assert(ss_capture_close() == 1);
            assert(ss_i2s_submit(&wide, captured, 1020, SS_I2S_PERIOD) == -1);
            assert(ss_i2s_submit(&wide, captured, 1024, SS_I2S_PERIOD) == 1);
            assert(ss_i2s_submit(&wide, captured, 512, SS_I2S_PERIOD) == -1);
            wide.valid_bits = 32;
            assert(ss_i2s_submit(&wide, captured, 4, SS_I2S_LAST) == -1);
            wide.valid_bits = 24;
            assert(ss_i2s_submit(&wide, captured, 4, SS_I2S_LAST) == 1);
            pump_owner(4);
            assert(desc_word(d, 3) == 1024 && !memcmp(src, captured, sizeof captured));
            assert((desc_word(d, 0) & 0x06000600) == 0x04000400);
            assert(!ss_i2s_play_stop());
            pump_owner(4);
            assert(ss_i2s_play_stop() == 1 && ss_capture_open(&mic) == 1 && ss_capture_close() == 1);
            assert(audio->clock == &audio48 && reg_ccu[0x260/4] == 0xf8134a00);
        }
        assert(!active_pin_leases && !hw_dma.ch[0].enable && !hw_dma.ch[0].irq_en);
        trigger_os_stop();
        assert(reg_ccu[0x260/4] == 0x40145500 && !reg_ccu[0x268/4] && reg_ccu[0x26c/4] == 0x30000000);
    }
    reset_all();
    boot_services(1);
    const struct ss_audio_format mono = {.rate_hz = 16000, .channels = 1, .bits = 16};
    void *pcm, *ending;
    const size_t bytes = SS_I2S_PERIOD_WORDS * sizeof(int16_t);
    assert(ss_i2s_play_reserve(&mono, bytes, SS_I2S_PERIOD, &pcm) == 1);
    assert(ss_i2s_capture_start(&mono, 1) == -1 && ss_i2s_write(16000, 1, samples) == -1);
    cur_task = worker;
    assert(ss_i2s_play_commit() == -1 && ss_i2s_play_cancel() == -1 && ss_i2s_play_stop() == -1);
    cur_task = main_task_handle;
    assert(ss_i2s_play_cancel() == 1 && ss_i2s_play_commit() == -1);
    assert(ss_i2s_play_reserve(&mono, bytes, SS_I2S_PERIOD, &pcm) == 1);
    memset(pcm, 0x35, bytes);
    pump_owner(4);
    assert(!hw_dma.ch[0].enable && ss_i2s_play_commit() == 1);
    /* Queue a one-word ending before startup. Its padded transfer adds
     * 16 frames, even though the first DMA still owns the other slot. */
    assert(ss_i2s_write_last(16000, 1, samples, sizeof samples) == -1);
    assert(ss_i2s_play_reserve(&mono, 2, SS_I2S_LAST, &ending) == 1 && ending != pcm);
    *(int16_t *)ending = 1;
    assert(ss_i2s_play_commit() == 1);
    pump_owner(4);
    const struct a733_dma_descriptor *first = (const void *)pa_to_host(hw_dma.ch[0].active_desc, sizeof(*first));
    assert(pa_to_host(desc_word(first, 1), bytes) == pcm && desc_word(first, 3) == bytes);
    reg_i2s[I2S_TXCNT / 4u] = 960;
    hw_dma.ch[0].enable = 0;
    hw_dma.ch[0].pending = 4;
    pump_owner(4);
    const struct a733_dma_descriptor *last = (const void *)pa_to_host(hw_dma.ch[0].active_desc, sizeof(*last));
    const int16_t *tail = (const void *)pa_to_host(desc_word(last, 1), 32);
    assert(tail == ending && desc_word(last, 3) == 32 && tail[0] == 1 && !ss_i2s_wait_until(sim_now_us));
    for (unsigned i = 1; i < 16; ++i) assert(!tail[i]);
    hw_dma.ch[0].enable = 0;
    hw_dma.ch[0].pending = 4;
    pump_owner(4);
    assert(!ss_i2s_play_done() && !reg_i2s[I2S_ICTL / 4u]);
    reg_i2s[I2S_TXCNT / 4u] = 1040;
    reg_i2s[I2S_FSTA / 4u] = 128u << 16;
    sim_now_us = audio->period_deadline_us;
    pump_owner(4);
    assert(ss_i2s_play_done() == 1);
    assert(ss_i2s_write(16000, 1, samples) == 1);
    pump_owner(4);
    /* The owner can starve while the application still holds a refill. */
    assert(ss_i2s_play_reserve(&mono, bytes, SS_I2S_PERIOD, &pcm) == 1);
    reg_i2s[I2S_TXCNT / 4u] = 960;
    hw_dma.ch[0].enable = 0;
    hw_dma.ch[0].pending = 4;
    pump_owner(4);
    assert(ss_i2s_play_commit() == -1 && !hw_dma.ch[0].enable);
    assert(ss_i2s_wait_until(sim_now_us) == -1 && ss_i2s_play_done() == -1);
    assert(ss_i2s_write(16000, 1, samples) == -1 && ss_i2s_play_stop() == 1);
    assert(ss_i2s_play_reserve(&mono, bytes, SS_I2S_CLIP, &pcm) == 1);
    assert(ss_i2s_play_stop() == 1 && ss_i2s_play_commit() == -1);
    assert(ss_i2s_write(16000, 1, samples) == 1);
    pump_owner(4);
    assert(ss_i2s_play_reserve(&mono, bytes, SS_I2S_PERIOD, &pcm) == 1);
    assert(!ss_i2s_play_stop() && ss_i2s_play_commit() == -1);
    pump_owner(4);
    assert(ss_i2s_play_stop() == 1);
    trigger_os_stop();
    puts("PASS test 9: TX PCM and silence, shared DMA, tail drain, cancellation and fault retention");
}

#include <setjmp.h>
#include "../apps/i2s-loopback/main.c"
static FILE *reports;
static jmp_buf finished;
static enum { MONO, STEREO, SWAPPED, BAD_LAST, BAD_TAIL, RX_STALL, STREAM, STEREO_STREAM, STEREO_44100 } scenario;
int ss_file_stat(const char *path, uint64_t *size, int *directory)
{
    *directory = 0;
    if (!strcmp(path, "/input/stream")) return scenario >= STREAM ? 0 : -1;
    if (!strcmp(path, "/input/44100")) return scenario == STEREO_44100 ? 0 : -1;
    assert(!strcmp(path, "/input/stereo"));
    return scenario == MONO || scenario == STREAM ? -1 : 0;
}
static unsigned phase;
static uint64_t tx_start_us;
uint64_t ss_counter_ticks(void) { return sim_now_us * 24u; }
int ss_main_task(unsigned priority, uint32_t stack, uint32_t affinity) { return 1; }
int ss_progress_window(uint64_t us) { return 1; }
void ss_finish(const void *record, size_t bytes)
{
    assert(record == &result && bytes == 48);
    if (reports) assert(fwrite(record, bytes, 1, reports) == 1);
    longjmp(finished, 1);
}

void ss_fail(uint32_t detail) { fprintf(stderr, "loopback failure %#x\n", detail); abort(); }
static int os_application_wait_unless(uint64_t until, int (*ready)(void))
{
    /* Deliver either the command reply or the IRQ before the worker
     * registers. The predicate must catch each missed notification. */
    if (cur_task == worker) {
        unsigned before = task_wakes;
        pump_owner(1);
        assert(task_wakes == before + 1 && ready());
        return SUNSTONE_DEADLINE_NOTIFIED;
    }
    if (atomic_load(&audio->halted) == audio->run && audio->running) {
        if (loopback) assert(hw_dma.ch[0].enable && hw_dma.ch[2].enable);
        pump_owner(4);
        assert(ready());
    } else if (!ready()) ss_wait_until(until);
    return SUNSTONE_DEADLINE_NOTIFIED;
}

void ss_wait_until(uint64_t until)
{
    assert(sim_now_us < until);
    if (scenario >= STEREO_STREAM && !audio->client.playback) {
        pump_owner(4);
        assert(audio->capture.active && audio->plan.format.channels == 1 && audio->plan.format.rate_hz == 16000 && !hw_dma.ch[2].enable);
        hw_deliver_i2s_period(0, 0, 128000);
        pump_owner(4);
        return;
    }
    if (copy_has_pending_req() || atomic_load(&dma.copy.phase) == COPY_RUNNING) {
        if (dma.copy.op == COPY_REQ_SUBMIT)
            assert(hw_dma.ch[0].enable && hw_dma.ch[2].enable);
        ++sim_now_us;
        pump_owner(4);
        return;
    }
    const unsigned channels = scenario == MONO || scenario == STREAM ? 1u : 2u;
    const unsigned rate = scenario == STEREO_44100 ? 44100u : 16000u;
    if (scenario >= STREAM && phase < 5) {
        pump_owner(4);
        assert(audio->plan.format.rate_hz == rate && ss_i2s_write(rate, channels, pattern) == 0);
        if (rate == 44100) assert(reg_ccu[0x1200/4] == (BIT(31) | 3) && reg_i2s[I2S_CLK/4] == (5u << 4));
        const unsigned period = phase ? phase - 1 : 0;
        const struct a733_dma_descriptor *tx = (const void *)pa_to_host(hw_dma.ch[0].active_desc, sizeof(*tx));
        const struct a733_dma_descriptor *rx = (const void *)pa_to_host(hw_dma.ch[2].active_desc, sizeof(*rx));
        assert(hw_dma.ch[0].enable && (reg_i2s[I2S_CTL / 4u] & 7u) == 7u);
        const unsigned tail = period == 3 && channels == 1 ? 8 : 0;
        assert(reg_i2s[I2S_ICTL / 4u] == 0x88u && desc_word(tx, 3) == 2048 + 2 * tail && desc_word(rx, 3) == 8192);
        const int16_t *src = (const void *)pa_to_host(desc_word(tx, 1), 2048 + 2 * tail);
        memcpy(pa_to_host(desc_word(rx, 2) + period * 2048, 2048), src, 2048);
        for (unsigned i = 0; i < tail; ++i) assert(!src[1024 + i]);
        if (!period) tx_start_us = sim_now_us;
        ++phase;
        hw_dma.ch[0].enable = 0;
        hw_dma.ch[0].pending = 4;
        reg_i2s[I2S_TXCNT / 4u] = ((period + 1) * 1024 + tail - 64) / channels;
        sim_now_us = tx_start_us + (reg_i2s[I2S_TXCNT / 4u] * 1000000ull + rate - 1) / rate;
        reg_i2s[I2S_FSTA / 4u] = (64u + channels) << 16;
        pump_owner(4);
        return;
    }
    const unsigned samples = scenario == MONO ? 4088u : 514u;
    const unsigned words = scenario == MONO ? 4096u : 528u;
    if (!phase++) {
        pump_owner(4);
        assert((reg_i2s[I2S_CTL / 4u] & 0x10fu) == 0x10fu && reg_i2s[I2S_ICTL / 4u] == 0x88u);
        assert(hw_dma.ch[0].enable && hw_dma.ch[2].enable && hw_dma.ch[2].irq_en == 12);
        assert(reg_i2s[I2S_CHCFG / 4u] == (channels == 2 ? 0x11u : 0u));
        assert(reg_i2s[I2S_TXSEL / 4u] == (channels == 2 ? 0x110003u : 0x100001u));
        assert(reg_i2s[I2S_RXSEL / 4u] == (channels == 2 ? 0x110000u : 0x100000u));
        assert(reg_i2s[I2S_TXMAP1 / 4u] == (channels == 2 ? 0x10u : 0u));
        assert(reg_i2s[I2S_RXMAP3 / 4u] == (channels == 2 ? 0x100u : 0u));
        const struct a733_dma_descriptor *tx = (const void *)pa_to_host(hw_dma.ch[0].active_desc, sizeof(*tx));
        const struct a733_dma_descriptor *rx = (const void *)pa_to_host(hw_dma.ch[2].active_desc, sizeof(*rx));
        assert(desc_word(rx, 1) == 0x02532010u && desc_word(tx, 2) == 0x02532020u);
        assert(desc_word(tx, 3) == words * 2 && desc_word(rx, 3) == words * 2 && desc_word(rx, 5) == DMA_LINK_END);
        assert(desc_word(tx, 1) + words * 2 <= desc_word(rx, 2));
        int16_t *dst = (void *)pa_to_host(desc_word(rx, 2), words * 2);
        const int16_t *src = (const void *)pa_to_host(desc_word(tx, 1), words * 2);
        for (unsigned i = 0; i < words; ++i) {
            if (i >= samples) assert(!src[i]);
            else if (channels == 2) assert((i & 1u) ? src[i] < 0 : src[i] > 0);
            dst[i] = src[scenario == SWAPPED ? i ^ 1u : i];
        }
        if (scenario == BAD_LAST) dst[samples - 1] ^= 1;
        if (scenario == BAD_TAIL) dst[words - 1] ^= 1;
        tx_start_us = sim_now_us;
        /* A frame is in flight and the FIFO holds the remaining words. */
        sim_now_us += (words - 64u) * 1000000u / (rate * channels);
        hw_dma.ch[0].enable = 0;
        hw_dma.ch[0].pending = 4;
        reg_i2s[I2S_FSTA / 4u] = (128u - (64u - channels)) << 16;
    } else if (phase == (scenario >= STREAM ? 6 : 2)) {
        assert(reg_i2s[I2S_ICTL / 4u] == 8u && active_pin_leases);
        sim_now_us += (64u / channels * 1000000u + rate - 1) / rate;
        reg_i2s[I2S_FSTA / 4u] = 128u << 16;
        if (scenario != RX_STALL) {
            hw_dma.ch[2].enable = 0;
            hw_dma.ch[2].pending = 4;
        }
    } else {
        assert(phase == (scenario >= STREAM ? 7 : 3));
        sim_now_us = audio->period_deadline_us;
        reg_i2s[I2S_ISTA / 4u] = BIT(6);
    }
    reg_i2s[I2S_TXCNT / 4u] = (uint32_t)((sim_now_us - tx_start_us) * rate / 1000000u);
    pump_owner(4);
}

static void test_loopback(void)
{
    loopback = 1;
    for (scenario = MONO; scenario <= STEREO_44100; ++scenario) {
        reset_all();
        boot_services(1);
        memset(&result, 0, sizeof(result));
        phase = 0;
        if (!setjmp(finished)) i2s_loopback_main();
        if (scenario != MONO && scenario < STREAM) assert(result.copy_ticks && os_dma_return_ready());
        assert(task_wakes && result.queued == 1 && result.done == (scenario == RX_STALL ? -1 : 1));
        if (scenario >= STREAM) {
            assert(phase == 7 && result.stream_periods == 4 && !result.mismatches);
            assert(pin_lease_count == (scenario >= STEREO_STREAM ? 3u : 2u));
        } else if (scenario != RX_STALL) {
            const unsigned words = scenario == MONO ? 4096u : 528u;
            assert(result.channels == (scenario == MONO ? 1 : 2));
            assert(result.queue_end.txcnt == (words - 64u) / result.channels && !result.queue_end.ista);
            assert((result.queue_end.txcnt + 1u) * result.channels + 128u - (result.queue_end.fsta >> 16) == words);
            assert(result.drain.txcnt > words / result.channels && result.drain.ista == BIT(6));
            assert(result.drain.fsta == (128u << 16));
            assert(!result.leading && result.silent == (scenario == MONO ? 8u : 14u) - (scenario == BAD_TAIL));
            assert(result.mismatches == (scenario == SWAPPED ? 514 : scenario == BAD_LAST));
            if (scenario == SWAPPED) assert(result.first == -2048 && result.last == 1 + 17 * 256);
            if (scenario == BAD_LAST) assert(result.first_mismatch == 513);
        }
        assert(!active_pin_leases && !hw_dma.ch[0].enable && !hw_dma.ch[2].enable);
        assert(!hw_dma.ch[2].irq_en && !hw_dma.ch[2].desc && !reg_i2s[I2S_ICTL / 4u]);
        trigger_os_stop();
        assert(os_quiesce_result(&audio_quiesce) == OS_QUIESCE_DONE);
    }
    loopback = 0;
    puts("PASS test 10: internal loopback application, finite clips, corruption, missing RX completion and double-buffered restart");
}

static void test_hdmi_output(void)
{
    loopback = 0;
    reset_all();
    boot_services(1);
    void *pcm;
    assert(ss_hdmi_audio_reserve(16, SS_I2S_CLIP, &pcm) == 1);
    memset(pcm, 0, 16);
    assert(ss_i2s_play_commit() == 1);
    pump_owner(4);
    assert(ss_i2s_play_done() == -1 && !os_audio_failed() && !hw_dma.ch[0].enable && !audio->outputs);
    assert(ss_i2s_wait_until(sim_now_us) == -1 && ss_i2s_play_stop() == 1);
    sink_ready = 1;
    assert(ss_hdmi_audio_reserve(1024, SS_I2S_PERIOD, &pcm) == 1);
    memset(pcm, 0x25, 1024);
    assert(ss_i2s_play_commit() == 1);
    const struct ss_audio_format stereo = {.rate_hz=48000, .channels=2, .bits=16};
    assert(ss_i2s_play_reserve(&stereo, 4, SS_I2S_LAST, &pcm) == -1);
    assert(ss_hdmi_audio_reserve(4, SS_I2S_LAST, &pcm) == 1);
    memset(pcm, 0x45, 4);
    assert(ss_i2s_play_commit() == 1);
    pump_owner(4);
    assert(sink_held && !active_pin_leases && audio->local_token.exclusive == A733_CLOCK_I2S3);
    assert(reg_ccu[0x1230/4] == 0x82000018 && reg_ccu[0x123c/4] == 0x10001 && !reg_ccu[0x1200/4]);
    assert(reg_i2s[I2S_FCTL/4] == 0x80040075 && reg_i2s[I2S_TXMAP1/4] == 0x10);
    const struct a733_dma_descriptor *d = (const void *)pa_to_host(hw_dma.ch[0].active_desc, sizeof(*d));
    assert(((desc_word(d,0) >> 16) & 0x13fu) == 0x106u && desc_word(d,2) == 0x02535020u);
    assert(desc_word(d,3) == 1024);
    reg_i2s[I2S_TXCNT/4] = 240;
    hw_dma.ch[0].enable = 0;
    hw_dma.ch[0].pending = 4;
    pump_owner(4);
    assert(hw_dma.ch[0].enable && desc_word(d,3) == 32 && pa_to_host(desc_word(d,1), 32) == pcm);
    hw_dma.ch[0].enable = 0;
    hw_dma.ch[0].pending = 4;
    pump_owner(4);
    assert(sink_held && !ss_i2s_play_done());
    reg_i2s[I2S_TXCNT/4] = 264;
    reg_i2s[I2S_FSTA/4] = 128u << 16;
    sim_now_us = audio->period_deadline_us;
    pump_owner(4);
    assert(ss_i2s_play_done() == 1 && !sink_held && !hw_dma.ch[0].enable);
    assert(ss_hdmi_audio_reserve(16, SS_I2S_CLIP, &pcm) == 1);
    memset(pcm, 0, 16);
    assert(ss_i2s_play_commit() == 1);
    pump_owner(4);
    assert(sink_held && hw_dma.ch[0].enable);
    cur_task = worker;
    assert(ss_i2s_play_stop() == -1);
    cur_task = main_task_handle;
    sink_ready = 0;
    hw_dma.ch[0].pending = 4;
    pump_owner(4);
    assert(ss_i2s_play_done() == -1 && !sink_held && !hw_dma.ch[0].enable && !os_audio_failed());
    assert(ss_i2s_wait_until(sim_now_us) == -1 && ss_i2s_play_stop() == 1);
    const int16_t pair[2]={0};
    assert(ss_i2s_play(48000, 2, pair, sizeof pair) == 1);
    pump_owner(4);
    assert(active_pin_leases && !(reg_i2s[I2S_FCTL/4] & BIT(31)));
    trigger_os_stop();
    puts("PASS HDMI owner: sink refusal, stereo I2S3 stream, FIFO drain, hot unplug and header reuse");
}

int main(int argc, char **argv)
{
    if (argc > 1) assert((reports = fopen(argv[1], "wb")));
    test_untouched_and_idle_stop();
    test_ram_copy_lifecycle();
    test_scalar_capture();
    test_stream_finite_and_ring();
    test_stream_cyclic();
    test_concurrent_i2s_and_copy();
    test_audio_fault_containment();
    test_dma_faults_and_stats_distinction();
    test_output();
    test_loopback();
    test_hdmi_output();
    if (reports) assert(!fclose(reports));
    puts("PASS dma-audio-owner: all 11 real-owner test suites passed");
    return 0;
}
