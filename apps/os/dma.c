/* DMA0 owner and RAM-copy service (include/sunstone_dma.h, apps/os/dma-internal.h):
 * one straight-line device owner task on core 0 serving DMA0 (0x04601000, GIC INTID 143):
 * - Channel 0: I2S0 capture or finite output (apps/os/audio.c)
 * - Channel 1: Up to 4 KiB RAM-to-RAM copy service (ss_dma_*)
 *
 * Secure EL3 opens DMA0 before EL1 starts (apps/os/dma-open.c: SEC=0xffff, AUTO_GATE=4,
 * CPU_ROUTE=0xffff, MCU_ROUTE=0, bus and MBUS gates open, all channels quiet). Until the
 * first RAM-copy or I2S open, EL1 touches neither DMA0 nor its clock lease. On first use
 * the owner validates static MMIO and buffer mappings and the GIC route once, leases
 * A733_CLOCK_DMA0 and fabric parents, and verifies the EL3-adopted state. Private DMA0
 * channel registers use plain os_owner_rd/os_owner_wr without the global register lock;
 * shared CCU snapshot reads at adoption and retirement take A733_PLATFORM_REGISTER_LOCK.
 *
 * A DMA0 fault stays with DMA0: active channels stop through the vendor pause-disable-resume
 * sequence, INTID 143 is masked, waiters are woken, later calls return -1, and the board runs on. */
#include "sunstone_accel_obs.h"
#include "os.h"
#include "dma-internal.h"
#include "os-task.h"
#include "sunstone_task_capacity.h"
#include "application.h"
#include "board.h"
#include "a733_board.h"
#include "a733_dma.h"
#include "a733_dma_regs.h"
#include "a733_gic_priority.h"
#include "a733_mapping_check.h"
#include "a733_mmio.h"
#include "a733_platform_locks.h"
#include "a733_rt_partition.h"
#include "dma_address_width.h"
#include "owner-memory.h"
#include "sunstone_dma.h"
#include "sunstone_deadline.h"
#include <string.h>

#define DMA0_BASE UINT32_C(0x04601000)
#define DMA0_CCU  UINT32_C(0x02002000)
#define DMA0_XO   UINT32_C(0x07090160)
#define DMA0_GIC  UINT32_C(0x03400000)
#define DMA0_INTID 143u
#define DMA0_GIC_WORD ((DMA0_INTID / 32u) * 4u)
#define DMA0_GIC_BIT  (UINT32_C(1) << (DMA0_INTID % 32u))
#define DMA0_IRQ_STORED_PRIORITY 0xd8u
#if defined(portPRIORITY_SHIFT)
_Static_assert(DMA0_IRQ_STORED_PRIORITY >= A733_GIC_STORED_API_FLOOR(configMAX_API_CALL_INTERRUPT_PRIORITY << portPRIORITY_SHIFT),
    "DMA0 route priority must permit FreeRTOS FromISR calls");
#endif

#define DMA0_STOP_TIMEOUT_US 10000u   /* 240,000 ticks at 24 MHz */
#define DMA0_COPY_TIMEOUT_US 500000u  /* 0.5 s per 4 KiB copy */
#define DMA0_COPY_BYTES      4096u

/* Bound for synchronous calls on os_dma_owner (adoption + PLL_AUDIO1 bring-up + pins). */
#define DMA0_OWNER_BOUND_US (4u * OS_OWNER_LEASE_US + 24u * OS_OWNER_LOCK_US + 200000u)

enum dma_fault_step {
    DMA_F_NONE, DMA_F_MAP, DMA_F_GIC, DMA_F_CLOCK, DMA_F_ADOPT,
    DMA_F_CH_CLAIM, DMA_F_CH_SUBMIT, DMA_F_CH_STOP, DMA_F_CH_TIMEOUT,
    DMA_F_CACHE, DMA_F_DEADLINE, DMA_F_RETIRE,
};

enum copy_phase {
    COPY_CLOSED, COPY_READY, COPY_RUNNING, COPY_RESULT_OK, COPY_FAULT,
};
enum copy_req_op {
    COPY_REQ_OPEN, COPY_REQ_SUBMIT, COPY_REQ_REAP, COPY_REQ_CLOSE,
};

enum copy_request { COPY_IDLE, COPY_PENDING, COPY_ACCEPTED, COPY_REFUSED };

struct os_owner os_dma_owner = {.bound_us = DMA0_OWNER_BOUND_US};
static StaticTask_t dma_tcb;
SS_LINKED_TASKS(dma_task, dma_tcb);
static const struct gicv3_spi dma_line = {DMA0_GIC, DMA0_INTID};

static struct {
    struct a733_clock_token token;
    unsigned up, irq_started, irq_masked, contained;
    atomic_uint admitted, failed, irq_pending, irq_failed, copy_retired;
    /* Advisory owner wait/IRQ counters (include/sunstone_dma.h). */
    struct {
        atomic_uint_fast64_t waits, wakes, idle_us, idle_notifications, idle_timeouts, deadline_expiries, irqs;
        atomic_uint waiting;
    } stats;
    /* Channel 1 RAM-copy buffers (taken in os_dma_memory before the scheduler). */
    uint8_t *copy_data;       /* 2 * 4096 B: source, destination */
    struct a733_dma_descriptor *copy_desc; /* 1 * 4096 B below A733_DMA0_DESCRIPTOR_LIMIT */
    uint64_t copy_src_pa, copy_dst_pa, copy_desc_pa;
    /* Acknowledgement and completion are separate. The request stays
     * immutable through COPY_RUNNING, including the final invalidate. */
    struct {
        _Atomic(TaskHandle_t) client;
        atomic_uint phase, request;
        enum copy_req_op op;
        uint32_t src, dst, bytes;
        unsigned claimed, was_opened;
        uint32_t saved_desc;
        uint64_t deadline_us;
    } copy;
} dma = {.irq_masked = 1};

#ifndef DMA_GIC_ROUTE_DEFINED
static uint64_t dma_gic_route(uintptr_t a)
{
    uint64_t v;
    __asm__ volatile("dsb sy" ::: "memory");
    v = *(volatile uint64_t *)a;
    __asm__ volatile("dsb sy" ::: "memory");
    return v;
}
#endif
#ifndef DMA_PA_DEFINED
uint64_t os_dma0_pa(const void *p) { return (uint64_t)(uintptr_t)p; }
#endif
#ifndef DMA_BARRIER_DEFINED
void os_dma0_barrier(void) { a733_mmio_dsb_sy(); }
#endif

int os_dma0_cache(enum aarch64_cache_op op, const void *base, size_t bytes)
{
    return aarch64_device_cache(op, (uintptr_t)base, bytes) == 1;
}

static uintptr_t ch_addr(unsigned ch, unsigned offset)
{
    return (uintptr_t)DMA0_BASE + A733_DMA_REG_CHANNELS + ch * A733_DMA_REG_CHANNEL_STRIDE + offset;
}
uint32_t os_dma0_ch_rd(unsigned ch, unsigned offset) { return os_owner_rd(ch_addr(ch, offset)); }
static void ch_wr(unsigned ch, unsigned offset, uint32_t value) { os_owner_wr(ch_addr(ch, offset), value); }

int os_dma0_is_failed(void)
{
    return atomic_load_explicit(&dma.failed, memory_order_acquire) ||
           atomic_load_explicit(&os_dma_owner.unserved, memory_order_acquire);
}

void os_dma0_notify(void)
{
    if (os_dma_owner.task) xTaskNotifyGive(os_dma_owner.task);
}

/* --- interrupt control ---------------------------------------------------------------------------------------------- */
/* ISR touches no DMA0 registers: mask INTID 143 in GICD, latch pending, count IRQ, notify owner on core 0. */
void os_dma0_irq(void)
{
    UBaseType_t saved = taskENTER_CRITICAL_FROM_ISR();
    if (!dma.irq_masked) {
        dma.irq_masked = 1;
        if (!gicv3_spi_mask(&dma_line))
            atomic_store_explicit(&dma.irq_failed, 1, memory_order_release);
    } else {
        (void)gicv3_spi_mask(&dma_line);
    }
    atomic_store_explicit(&dma.irq_pending, 1, memory_order_release);
    atomic_fetch_add_explicit(&dma.stats.irqs, 1, memory_order_relaxed);
    taskEXIT_CRITICAL_FROM_ISR(saved);
    os_owner_notify_from_isr(&os_dma_owner);
}

/* Unmask INTID 143 while masked and no latched IRQ is already waiting to be serviced. */
static int dma_irq_arm(void)
{
    for (unsigned tries = 0; tries < 100u; ++tries) {
        int r = 1;
        taskENTER_CRITICAL();
        if (dma.irq_masked && !atomic_load_explicit(&dma.irq_pending, memory_order_acquire)) {
            r = gicv3_spi_rearm(&dma_line);
            if (r == 1) dma.irq_masked = 0;
        }
        taskEXIT_CRITICAL();
        if (r > 0) return 1;
        if (r < 0) return 0;
        os_owner_sleep_us(10);
    }
    return 0;
}

static int dma_irq_disarm(void)
{
    int ok = 1;
    taskENTER_CRITICAL();
    if (!dma.irq_masked) {
        dma.irq_masked = 1;
        ok = gicv3_spi_mask(&dma_line);
    }
    taskEXIT_CRITICAL();
    return ok;
}

static int dma_irq_retire(void)
{
    if (!dma.irq_started) return 1;
    if (!dma_irq_disarm()) return 0;
    for (unsigned tries = 0; tries < 100u; ++tries) {
        const int masked = gicv3_spi_masked(&dma_line);
        if (masked < 0) return 0;
        if (masked) break;
        if (tries == 99u) return 0;
        os_owner_sleep_us(10);
    }
    os_owner_wr(DMA0_GIC + 0x280u + DMA0_GIC_WORD, DMA0_GIC_BIT);
    return !((os_owner_rd(DMA0_GIC + 0x200u + DMA0_GIC_WORD) |
              os_owner_rd(DMA0_GIC + 0x300u + DMA0_GIC_WORD)) & DMA0_GIC_BIT);
}

/* --- channel operations (owner task only, private DMA0 MMIO) -------------------------------------------------------- */
static int ch_routed(unsigned ch)
{
    const uint32_t bit = UINT32_C(1) << ch;
    return (os_owner_rd(DMA0_BASE + A733_DMA_REG_CPU_ROUTE) & bit) != 0 &&
           (os_owner_rd(DMA0_BASE + A733_DMA_REG_MCU_ROUTE) & bit) == 0;
}

static int ch_idle(unsigned ch)
{
    return os_dma0_ch_rd(ch, A733_DMA_REG_ENABLE) == 0 &&
           (os_owner_rd(DMA0_BASE + A733_DMA_REG_BUSY) & (UINT32_C(1) << ch)) == 0;
}

static int ch_quiet(unsigned ch)
{
    return ch_routed(ch) && ch_idle(ch) &&
           os_dma0_ch_rd(ch, A733_DMA_REG_PAUSE) == 0 &&
           os_dma0_ch_rd(ch, A733_DMA_REG_IRQ_ENABLE) == 0 &&
           os_dma0_ch_rd(ch, A733_DMA_REG_PENDING) == 0 &&
           os_dma0_ch_rd(ch, A733_DMA_REG_MODE) == 0 &&
           os_dma0_ch_rd(ch, A733_DMA_REG_DESCRIPTOR_HIGH) == 0;
}

static int dma_all_quiet(void)
{
    static const unsigned offsets[] = {A733_DMA_QUIET_REGISTERS};
    if (os_owner_rd(DMA0_BASE + A733_DMA_REG_BUSY)) return 0;
    for (unsigned ch = 0; ch < 16u; ++ch)
        for (unsigned i = 0; i < sizeof(offsets) / sizeof(*offsets); ++i)
            if (os_dma0_ch_rd(ch, offsets[i])) return 0;
    return os_owner_rd(DMA0_BASE + A733_DMA_REG_BUSY) == 0;
}

int os_dma0_ch_claim(unsigned ch, uint32_t *saved_desc)
{
    if (!dma.up || ch >= 16u || !saved_desc || !ch_quiet(ch)) return 0;
    *saved_desc = os_dma0_ch_rd(ch, A733_DMA_REG_DESCRIPTOR);
    return 1;
}

int os_dma0_ch_release(unsigned ch, uint32_t saved_desc)
{
    return dma.up && ch < 16u && ch_quiet(ch) &&
           os_dma0_ch_rd(ch, A733_DMA_REG_DESCRIPTOR) == saved_desc;
}

int os_dma0_ch_submit(unsigned ch, uint64_t desc_pa, uint32_t irq_mask, int cyclic)
{
    if (!dma.up || ch >= 16u || desc_pa >= A733_DMA0_DESCRIPTOR_LIMIT || !ch_quiet(ch))
        return 0;
    ch_wr(ch, A733_DMA_REG_DESCRIPTOR, (uint32_t)desc_pa);
    ch_wr(ch, A733_DMA_REG_IRQ_ENABLE, irq_mask);
    if (os_dma0_ch_rd(ch, A733_DMA_REG_DESCRIPTOR) != (uint32_t)desc_pa ||
        os_dma0_ch_rd(ch, A733_DMA_REG_IRQ_ENABLE) != irq_mask)
        return 0;
    ch_wr(ch, A733_DMA_REG_ENABLE, 1u);
    if (cyclic && os_dma0_ch_rd(ch, A733_DMA_REG_PACKAGES) != 0)
        return 0;
    return 1;
}

/* Vendor sunxi-dma.c terminate sequence: mask IRQ, pause, disable, resume, drain, restore descriptor. */
int os_dma0_ch_stop(unsigned ch, uint32_t saved_desc)
{
    if (ch >= 16u) return 0;
    ch_wr(ch, A733_DMA_REG_IRQ_ENABLE, 0);
    ch_wr(ch, A733_DMA_REG_PAUSE, 1u);
    ch_wr(ch, A733_DMA_REG_ENABLE, 0);
    ch_wr(ch, A733_DMA_REG_PAUSE, 0);
    const uint64_t deadline = os_owner_now_us() + DMA0_STOP_TIMEOUT_US;
    for (;;) {
        const uint32_t p = os_dma0_ch_rd(ch, A733_DMA_REG_PENDING);
        if (p & ~15u) return 0;
        if (p) ch_wr(ch, A733_DMA_REG_PENDING, p);
        if (ch_idle(ch) && os_dma0_ch_rd(ch, A733_DMA_REG_PENDING) == 0) break;
        if (os_owner_now_us() >= deadline) return 0;
        os_owner_sleep_us(20);
    }
    ch_wr(ch, A733_DMA_REG_DESCRIPTOR, saved_desc);
    return ch_quiet(ch) && os_dma0_ch_rd(ch, A733_DMA_REG_DESCRIPTOR) == saved_desc;
}

int os_dma0_ch_check_active(unsigned ch, uint32_t *pending_out)
{
    if (ch >= 16u || !pending_out) return 0;
    if (!ch_routed(ch) || os_dma0_ch_rd(ch, A733_DMA_REG_MODE) ||
        os_dma0_ch_rd(ch, A733_DMA_REG_DESCRIPTOR_HIGH))
        return 0;
    const uint32_t p = os_dma0_ch_rd(ch, A733_DMA_REG_PENDING);
    if (p & ~15u) return 0;
    *pending_out = p;
    return 1;
}

void os_dma0_ch_ack(unsigned ch, uint32_t pending)
{
    if (pending) ch_wr(ch, A733_DMA_REG_PENDING, pending);
}

/* --- adoption, verification and fault containment ------------------------------------------------------------------- */
/* Snapshot shared CCU registers under the register lock, then verify DMA0 adopted state. */
static int verify_adopted(void)
{
    uint64_t now = 0;
    if (a733_counter_clock_now(&providers.shared.counter, &now) != 1) return 0;
    if (a733_platform_lock_enter(&providers.shared.locks, A733_PLATFORM_REGISTER_LOCK,
            now + OS_OWNER_LOCK_US) != 1)
        return 0;
    const uint32_t osc = os_owner_rd(DMA0_XO);
    const uint32_t ref = os_owner_rd(DMA0_CCU);
    const uint32_t peri0 = os_owner_rd(DMA0_CCU + 0xa0u);
    const uint32_t pat0 = os_owner_rd(DMA0_CCU + 0xa8u);
    const uint32_t pat1 = os_owner_rd(DMA0_CCU + 0xacu);
    const uint32_t gate_cfg = os_owner_rd(DMA0_CCU + 0x1908u);
    const uint32_t gate_stat = os_owner_rd(DMA0_CCU + 0x1988u);
    const uint32_t fabric[3] = {
        os_owner_rd(DMA0_CCU + 0x500u),
        os_owner_rd(DMA0_CCU + 0x580u),
        os_owner_rd(DMA0_CCU + 0x588u),
    };
    const uint32_t dma_bus = os_owner_rd(DMA0_CCU + 0x704u);
    const uint32_t mbus_gate = os_owner_rd(DMA0_CCU + 0x5e4u);
    a733_platform_lock_leave(&providers.shared.locks, A733_PLATFORM_REGISTER_LOCK);

    static const uint32_t expected_fabric[3] = A733_BOARD_FABRIC;
    if (!a733_dma_parents_valid(osc, ref, peri0, pat0, pat1, gate_cfg, gate_stat,
            fabric, expected_fabric, dma_bus, mbus_gate))
        return 0;
    return dma_all_quiet() &&
           (os_owner_rd(DMA0_BASE + A733_DMA_REG_CPU_ROUTE) & 0xffffu) == OS_DMA0_CPU_ROUTE &&
           (os_owner_rd(DMA0_BASE + A733_DMA_REG_MCU_ROUTE) & 0xffffu) == 0 &&
           os_owner_rd(DMA0_BASE + A733_DMA_REG_AUTO_GATE) == 4u;
}

static int copy_has_pending_req(void)
{
    return atomic_load_explicit(&dma.copy.request, memory_order_acquire) == COPY_PENDING;
}

static void copy_wake(void)
{
    TaskHandle_t client = atomic_load_explicit(&dma.copy.client, memory_order_acquire);
    if (client) os_application_wake_task(client);
}

static void copy_finish_req(int result)
{
    if (copy_has_pending_req())
        atomic_store_explicit(&dma.copy.request, result > 0 ? COPY_ACCEPTED : COPY_REFUSED, memory_order_release);
    copy_wake();
}

static int dma_fault(unsigned step, uint32_t detail)
{
    if (!atomic_exchange_explicit(&dma.failed, 1, memory_order_acq_rel)) {
        (void)dma_irq_disarm();
        int ok = 1;
        if (dma.copy.claimed) {
            if (atomic_load_explicit(&dma.copy.phase, memory_order_relaxed) == COPY_RUNNING) {
                if (!os_dma0_ch_stop(DMA0_CH_COPY, dma.copy.saved_desc)) ok = 0;
            }
            if (ok && !os_dma0_ch_release(DMA0_CH_COPY, dma.copy.saved_desc)) ok = 0;
            dma.copy.claimed = 0;
        }
        atomic_store_explicit(&dma.copy.phase, COPY_FAULT, memory_order_release);
        os_audio_on_dma_fault();
        dma.up = 0;
        if (dma.token.id) {
            if (ok && verify_adopted() && dma_irq_retire() && os_owner_clock_release(&dma.token)) {
                dma.contained = 1;
            } else {
                if (a733_clock_retain(&providers.shared.clocks, &dma.token) != A733_CLOCK_BUSY)
                    dma.token = (struct a733_clock_token){0};
                dma.contained = 0;
            }
        } else {
            dma.contained = (unsigned)ok;
        }
        if (dma.contained) os_quiesce_contained(&os_dma_owner.quiesce);
        os_owner_fault(&os_dma_owner, step, detail);
        copy_finish_req(-1);
    }
    return 0;
}

int os_dma0_ensure(void)
{
    if (dma.up) return 1;
    if (os_dma0_is_failed()) return 0;

    static const struct a733_mapping_rule dev = {A733_MAPPING_WRITE, 1, {{A733_MAIR_DEVICE_NGNRNE, A733_SH_OUTER}}, 0, 1};
    static const uintptr_t mmio[] = {
        DMA0_CCU, DMA0_CCU + 0x1000u, DMA0_XO, DMA0_BASE,
        DMA0_GIC + 0x100u + DMA0_GIC_WORD, DMA0_GIC + 0x6000u + DMA0_INTID * 8u,
    };
    for (unsigned i = 0; i < sizeof(mmio) / sizeof(*mmio); ++i)
        if (!a733_mapping_check(aarch64_device_translate, mmio[i], mmio[i], &dev))
            return dma_fault(DMA_F_MAP, i + 1u);

    /* Verify EL3 GIC route (apps/os/image-tables.c): INTID 143 level-sensitive, priority 0xd8, core 0, quiet. */
    const uint64_t route = dma_gic_route(DMA0_GIC + 0x6000u + DMA0_INTID * 8u);
    const unsigned core = (unsigned)(route >> 8) & 255u;
    const unsigned cfg_shift = (DMA0_INTID % 16u) * 2u;
    const unsigned pri_shift = (DMA0_INTID & 3u) * 8u;
    if ((os_owner_rd(DMA0_GIC + 0xc00u + (DMA0_INTID / 16u) * 4u) & (3u << cfg_shift)) ||
        ((os_owner_rd(DMA0_GIC + 0x400u + (DMA0_INTID & ~3u)) >> pri_shift) & 255u) !=
            A733_GIC_NS_VIEW(DMA0_IRQ_STORED_PRIORITY) ||
        (route & ~(UINT64_C(255) << 8)) || core != (unsigned)portGET_CORE_ID() ||
        ((os_owner_rd(DMA0_GIC + 0x100u + DMA0_GIC_WORD) |
          os_owner_rd(DMA0_GIC + 0x200u + DMA0_GIC_WORD) |
          os_owner_rd(DMA0_GIC + 0x300u + DMA0_GIC_WORD)) & DMA0_GIC_BIT))
        return dma_fault(DMA_F_GIC, 0);
    dma.irq_started = 1;

    if (!os_owner_clock(OS_DMA0_OWNER,
            A733_CLOCK_FABRIC | A733_CLOCK_OSC | A733_CLOCK_REF | A733_CLOCK_PERI0,
            A733_CLOCK_DMA0, &dma.token))
        return dma_fault(DMA_F_CLOCK, 0);

    if (!verify_adopted())
        return dma_fault(DMA_F_ADOPT, os_owner_rd(DMA0_BASE + A733_DMA_REG_BUSY));

    /* Validate static RAM-copy pages once at adoption (if allocated for an application image). */
    if (dma.copy_data && dma.copy_desc) {
        static const struct a733_mapping_rule wb = {A733_MAPPING_WRITE, 1, {{A733_MAIR_NORMAL_WB, A733_SH_INNER}}, 0, 1};
        const uint64_t src_pa = os_dma0_pa(dma.copy_data);
        const uint64_t dst_pa = os_dma0_pa(dma.copy_data + DMA0_COPY_BYTES);
        const uint64_t desc_pa = os_dma0_pa(dma.copy_desc);
        if (!src_pa || !dst_pa || !desc_pa ||
            ((src_pa | dst_pa | desc_pa) & 63u) ||
            desc_pa >= A733_DMA0_DESCRIPTOR_LIMIT - A733_DMA_DESCRIPTOR_BYTES ||
            src_pa >= A733_DMA0_DATA_LIMIT - DMA0_COPY_BYTES ||
            dst_pa >= A733_DMA0_DATA_LIMIT - DMA0_COPY_BYTES ||
            !a733_mapping_check_stride(aarch64_device_translate, (uintptr_t)dma.copy_data, src_pa, 2u * DMA0_COPY_BYTES, 4096, &wb) ||
            !a733_mapping_check_stride(aarch64_device_translate, (uintptr_t)dma.copy_desc, desc_pa, 4096, 4096, &wb))
            return dma_fault(DMA_F_MAP, 0x10u);
        dma.copy_src_pa = src_pa;
        dma.copy_dst_pa = dst_pa;
        dma.copy_desc_pa = desc_pa;
    }

    dma.up = 1;
    atomic_store_explicit(&dma.admitted, 1, memory_order_release);
    return 1;
}

static int dma_close_all(void)
{
    copy_finish_req(-1);
    if (!dma.up && !dma.token.id && !dma.irq_started)
        return os_dma0_is_failed() ? (int)dma.contained : 1;
    int ok = 1;
    if (dma.copy.claimed) {
        if (atomic_load_explicit(&dma.copy.phase, memory_order_relaxed) == COPY_RUNNING) {
            if (!os_dma0_ch_stop(DMA0_CH_COPY, dma.copy.saved_desc)) ok = 0;
        }
        if (ok && !os_dma0_ch_release(DMA0_CH_COPY, dma.copy.saved_desc)) ok = 0;
        dma.copy.claimed = 0;
        atomic_store_explicit(&dma.copy.phase, COPY_CLOSED, memory_order_release);
    }
    if (!dma_irq_retire()) ok = 0;
    if (dma.up) {
        if (!verify_adopted()) ok = 0;
        dma.up = 0;
    } else if (os_dma0_is_failed() && !dma.contained) {
        ok = 0;
    }
    if (!os_owner_clock_release(&dma.token)) ok = 0;
    if (ok) atomic_store_explicit(&dma.copy_retired, 1, memory_order_release);
    return ok;
}

/* --- channel 1 RAM-copy service (owner task side) ------------------------------------------------------------------- */
/* Both pages belong to the transfer. Maintain only the lines that touch
 * each range, preserving dirty bytes on both sides of the destination. */
static int copy_cache(enum aarch64_cache_op op, uint32_t offset)
{
    return aarch64_device_cache_rect(op, (uintptr_t)(dma.copy_data + offset), dma.copy.bytes, dma.copy.bytes, 1);
}

static int copy_step(int irq_event, int *active_out, uint64_t *deadline_out)
{
    *active_out = 0;
    *deadline_out = OS_NO_DEADLINE_US;
    if (os_dma0_is_failed()) return 0;

    unsigned phase = atomic_load_explicit(&dma.copy.phase, memory_order_relaxed);

    /* 1. Handle completion or timeout of a running copy on channel 1 (IRQ-driven). */
    if (phase == COPY_RUNNING) {
        const uint64_t now = os_owner_now_us();
        const int timed_out = now >= dma.copy.deadline_us;
        if (irq_event || timed_out) {
            uint32_t pending = 0;
            if (!os_dma0_ch_check_active(DMA0_CH_COPY, &pending)) {
                dma_fault(DMA_F_CH_STOP, 1);
                return 0;
            }
            os_dma0_ch_ack(DMA0_CH_COPY, pending);
            if ((pending & 8u) || (!(pending & 4u) && timed_out)) {
                os_accel_event(OS_ACCEL_DMA, OS_ACCEL_CANCEL, 0);
                dma_fault(DMA_F_CH_TIMEOUT, pending);
                return 0;
            }
            if (pending & 4u) {
                if (!os_dma0_ch_stop(DMA0_CH_COPY, dma.copy.saved_desc)) {
                    dma_fault(DMA_F_CH_STOP, 2);
                    return 0;
                }
                if (!copy_cache(AARCH64_CACHE_INVALIDATE, DMA0_COPY_BYTES + dma.copy.dst)) {
                    dma_fault(DMA_F_CACHE, 2);
                    return 0;
                }
                os_accel_event(OS_ACCEL_DMA, OS_ACCEL_COMPLETE, 0);
                atomic_store_explicit(&dma.copy.phase, COPY_RESULT_OK, memory_order_release);
                copy_wake();
                return 1;
            }
        }
        *active_out = 1;
        *deadline_out = dma.copy.deadline_us;
        return 0;
    }

    /* 2. Process one queued command from the application task. */
    if (!copy_has_pending_req()) return 0;
    int res = -1;
    switch (dma.copy.op) {
    case COPY_REQ_OPEN:
        if (phase != COPY_CLOSED || !dma.copy_data || !dma.copy_desc) break;
        if (!os_dma0_ensure()) return 0; /* dma_fault already completed the request with -1 */
        if (!os_dma0_ch_claim(DMA0_CH_COPY, &dma.copy.saved_desc)) {
            dma_fault(DMA_F_CH_CLAIM, DMA0_CH_COPY);
            return 0;
        }
        dma.copy.claimed = 1;
        dma.copy.was_opened = 1;
        os_service_ready(OS_SERVICE_DMA);
        atomic_store_explicit(&dma.copy.phase, COPY_READY, memory_order_release);
        res = 1;
        break;
    case COPY_REQ_SUBMIT:
        if (phase != COPY_READY || !dma.copy.claimed) break;
        {
            const uint32_t alignment = dma.copy.src | dma.copy.dst | dma.copy.bytes;
            const unsigned width = (alignment & 1u) ? 1 : (alignment & 2u) ? 2 : 4;
            const struct a733_dma_segment seg = {
                .source = {.address = dma.copy_src_pa + dma.copy.src, .width = width, .burst = 8},
                .destination = {.address = dma.copy_dst_pa + dma.copy.dst, .width = width, .burst = 8},
                .bytes = dma.copy.bytes,
            };
            if (a733_dma_build(dma.copy_desc, 1, dma.copy_desc_pa, &seg, 1) != A733_DMA_OK)
                break;
            if (!copy_cache(AARCH64_CACHE_CLEAN, dma.copy.src) ||
                !copy_cache(AARCH64_CACHE_CLEAN_INVALIDATE, DMA0_COPY_BYTES + dma.copy.dst) ||
                !os_dma0_cache(AARCH64_CACHE_CLEAN, dma.copy_desc, A733_DMA_DESCRIPTOR_BYTES)) {
                dma_fault(DMA_F_CACHE, 1);
                return 0;
            }
            if (!os_dma0_ch_submit(DMA0_CH_COPY, dma.copy_desc_pa, DMA0_IRQ_FINITE, 0)) {
                dma_fault(DMA_F_CH_SUBMIT, DMA0_CH_COPY);
                return 0;
            }
            dma.copy.deadline_us = os_owner_now_us() + DMA0_COPY_TIMEOUT_US;
            os_accel_event(OS_ACCEL_DMA, OS_ACCEL_SUBMIT, 0);
            atomic_store_explicit(&dma.copy.phase, COPY_RUNNING, memory_order_release);
            *active_out = 1;
            *deadline_out = dma.copy.deadline_us;
            res = 1;
        }
        break;
    case COPY_REQ_REAP:
        if (phase != COPY_RESULT_OK) break;
        atomic_store_explicit(&dma.copy.phase, COPY_READY, memory_order_release);
        res = 1;
        break;
    case COPY_REQ_CLOSE:
        if (phase != COPY_READY || !dma.copy.claimed) break;
        if (!os_dma0_ch_release(DMA0_CH_COPY, dma.copy.saved_desc)) {
            dma_fault(DMA_F_CH_STOP, 3);
            return 0;
        }
        dma.copy.claimed = 0;
        atomic_store_explicit(&dma.copy.phase, COPY_CLOSED, memory_order_release);
        res = 1;
        break;
    default:
        break;
    }
    copy_finish_req(res);
    return 0;
}

/* --- shared owner task loop and quiesce ----------------------------------------------------------------------------- */
static void drain_calls_fail(void)
{
    for (struct os_owner_call *c; (c = os_owner_take(&os_dma_owner));)
        os_owner_finish(c, -1);
}

static void dma_task_once(void)
{
    if (os_quiesce_requested(&os_dma_owner.quiesce) || os_audio_quiesce_requested()) {
        drain_calls_fail();
        os_audio_owner_stop();
        if (os_quiesce_requested(&os_dma_owner.quiesce) &&
            os_quiesce_result(&os_dma_owner.quiesce) == OS_QUIESCE_PENDING)
            os_owner_closed(&os_dma_owner, dma_close_all() ? 1 : -1);
        (void)sunstone_deadline_wait_until(OS_NO_DEADLINE_US);
        return;
    }

    struct os_owner_call *call = os_owner_take(&os_dma_owner);
    if (call) {
        os_owner_finish(call, os_audio_dispatch(os_owner_call_op(call), os_owner_call_arg(call)));
        return;
    }

    const int irq_event = (int)atomic_exchange_explicit(&dma.irq_pending, 0, memory_order_acq_rel);
    if (atomic_load_explicit(&dma.irq_failed, memory_order_acquire)) {
        dma_fault(DMA_F_GIC, 2);
        return;
    }

    int copy_active = 0, audio_active = 0;
    uint64_t copy_deadline = OS_NO_DEADLINE_US, audio_deadline = OS_NO_DEADLINE_US;
    const int copy_prog = copy_step(irq_event, &copy_active, &copy_deadline);
    os_audio_owner_step(irq_event, &audio_active, &audio_deadline);

    if (copy_prog || os_dma_owner.head)
        return;

    const int any_active = copy_active || audio_active;
    if (any_active) {
        if (!dma_irq_arm()) {
            dma_fault(DMA_F_GIC, 3);
            return;
        }
        if (atomic_load_explicit(&dma.irq_pending, memory_order_acquire))
            return;
    } else {
        (void)dma_irq_disarm();
    }

    if (os_quiesce_requested(&os_dma_owner.quiesce) || os_audio_quiesce_requested() ||
        copy_has_pending_req() || os_audio_has_pending_work() || os_dma_owner.head)
        return;

    const uint64_t until = copy_deadline < audio_deadline ? copy_deadline : audio_deadline;
    const int idle = !any_active && until == OS_NO_DEADLINE_US;
    const uint64_t began = os_owner_now_us();
    if (idle) atomic_store_explicit(&dma.stats.waiting, 1, memory_order_release);
    atomic_fetch_add_explicit(&dma.stats.waits, 1, memory_order_relaxed);
    const int w = sunstone_deadline_wait_until(until);
    if (idle) atomic_store_explicit(&dma.stats.waiting, 0, memory_order_release);
    atomic_fetch_add_explicit(&dma.stats.wakes, 1, memory_order_relaxed);
    if (w == SUNSTONE_DEADLINE_EXPIRED) {
        atomic_fetch_add_explicit(&dma.stats.deadline_expiries, 1, memory_order_relaxed);
        if (idle) atomic_fetch_add_explicit(&dma.stats.idle_timeouts, 1, memory_order_relaxed);
    } else if (w >= 0 && idle) {
        atomic_fetch_add_explicit(&dma.stats.idle_notifications, 1, memory_order_relaxed);
    }
    if (idle) {
        const uint64_t now = os_owner_now_us();
        if (now > began)
            atomic_fetch_add_explicit(&dma.stats.idle_us, now - began, memory_order_relaxed);
    }
    if (w == SUNSTONE_DEADLINE_ERROR)
        dma_fault(DMA_F_DEADLINE, 0);
}

static void dma_task(void *unused)
{
    (void)unused;
    os_owner_begin(&os_dma_owner);
    for (;;) dma_task_once();
}

static enum os_quiesce_result dma_quiesce_step(struct os_quiesce *q)
{
    if (atomic_load_explicit(&os_dma_owner.unserved, memory_order_relaxed) ||
        (!os_service_started(OS_SERVICE_DMA) && !os_service_started(OS_SERVICE_AUDIO) &&
         !atomic_load_explicit(&dma.admitted, memory_order_acquire) &&
         !atomic_load_explicit(&dma.failed, memory_order_acquire))) {
        os_quiesce_complete(q);
    } else if (os_quiesce_result(q) == OS_QUIESCE_PENDING) {
        os_dma0_notify();
    }
    return os_quiesce_result(q);
}

/* --- boot startup and public RAM-copy API --------------------------------------------------------------------------- */
int os_dma_pins(struct a733_pin_handoff *pins) { return pins != NULL; }

/* Called by apps/os/large.c before the scheduler: reserve the copy's source, destination and descriptor pages. */
int os_dma_memory(void);
int os_dma_memory(void)
{
    if (dma.copy_data) return 0;
    uint8_t *data = os_owner_memory_below(2u * DMA0_COPY_BYTES, 4096u, OS_MEMORY_CACHED, A733_DMA0_DATA_LIMIT);
    struct a733_dma_descriptor *desc = os_owner_memory_below(4096u, 4096u, OS_MEMORY_CACHED, A733_DMA0_DESCRIPTOR_LIMIT);
    if (!data || !desc) return 0;
    dma.copy_data = data;
    dma.copy_desc = desc;
    return 1;
}

int os_dma_start(void)
{
    if (os_dma_owner.task) return 0;
    if (!os_owner_register(&os_dma_owner, OS_QUIESCE_DMA, OS_SERVICE_DMA)) return 0;
    os_dma_owner.quiesce.step = dma_quiesce_step;
    /* Bound to the service core (core 0), where INTID 143 is routed (apps/os/image-tables.c) and os_dma0_ensure checks portGET_CORE_ID(). */
    os_dma_owner.priority = OS_PRIORITY_DMA;
    os_dma_owner.task = os_guarded_task_create_affinity(dma_task, "os-dma", 2048, NULL, os_dma_owner.priority, &dma_tcb,
                                                        (UBaseType_t)(1u << A733_SMP_SERVICE_CORE));
    if (!os_dma_owner.task) return 0;
    os_accel_event(OS_ACCEL_DMA, OS_ACCEL_ADMIT, 0);
    return 1;
}

int os_dma_return_ready(void)
{
    return atomic_load_explicit(&dma.copy_retired, memory_order_acquire) != 0;
}

static int copy_caller_ok(void)
{
    TaskHandle_t client = atomic_load_explicit(&dma.copy.client, memory_order_acquire);
    return client && client == xTaskGetCurrentTaskHandle() && !os_dma_return_ready() &&
           !os_quiesce_requested(&os_dma_owner.quiesce) && !os_dma0_is_failed();
}

static int copy_post(enum copy_req_op op, uint32_t src, uint32_t dst, uint32_t bytes)
{
    if (!copy_caller_ok()) return -1;
    const unsigned request = atomic_load_explicit(&dma.copy.request, memory_order_acquire);
    if (request != COPY_IDLE) {
        if (op != dma.copy.op || src != dma.copy.src || dst != dma.copy.dst || bytes != dma.copy.bytes) return -1;
        if (request == COPY_PENDING) return 0;
        atomic_store_explicit(&dma.copy.request, COPY_IDLE, memory_order_relaxed);
        return request == COPY_ACCEPTED ? 1 : -1;
    }
    if (atomic_load_explicit(&dma.copy.phase, memory_order_acquire) == COPY_RUNNING) return -1;
    dma.copy.op = op;
    dma.copy.src = src;
    dma.copy.dst = dst;
    dma.copy.bytes = bytes;
    atomic_store_explicit(&dma.copy.request, COPY_PENDING, memory_order_release);
    os_dma0_notify();
    return 0;
}

int ss_dma_open(struct ss_dma_buffers *out)
{
    if (!out || !os_dma_owner.task || !dma.copy_data || !xTaskGetApplicationTaskTag(NULL)) return -1;
    /* Claim before touching the single request slot. An open racing retirement
     * must observe the retirement published before the client was cleared. */
    TaskHandle_t empty = NULL;
    if (atomic_compare_exchange_strong_explicit(&dma.copy.client, &empty, xTaskGetCurrentTaskHandle(),
                                               memory_order_acq_rel, memory_order_acquire)) {
        if (!copy_caller_ok() || (!os_service_started(OS_SERVICE_DMA) && os_service_open(OS_SERVICE_DMA) < 0)) {
            atomic_store_explicit(&dma.copy.client, NULL, memory_order_release);
            return -1;
        }
    }
    const int r = copy_post(COPY_REQ_OPEN, 0, 0, 0);
    if (r != 1) return r;
    *out = (struct ss_dma_buffers){dma.copy_data, dma.copy_data + DMA0_COPY_BYTES, DMA0_COPY_BYTES, 0};
    return 1;
}

int ss_dma_submit(uint32_t src, uint32_t dst, uint32_t bytes)
{
    if (!bytes || bytes > DMA0_COPY_BYTES || src > DMA0_COPY_BYTES - bytes || dst > DMA0_COPY_BYTES - bytes)
        return -1;
    return copy_post(COPY_REQ_SUBMIT, src, dst, bytes);
}

int ss_dma_complete(void)
{
    if (!copy_caller_ok()) return -1;
    const unsigned phase = atomic_load_explicit(&dma.copy.phase, memory_order_acquire);
    if (phase == COPY_RUNNING) return 0;
    return phase == COPY_RESULT_OK ? 1 : -1;
}

/* An acknowledgement lets the caller collect its command even while DMA
 * runs. Once collected, only the transfer ending can finish a copy wait. */
static int copy_ready(void)
{
    if (os_dma0_is_failed() || os_quiesce_requested(&os_dma_owner.quiesce) || os_application_live() != 1)
        return -1;
    unsigned request = atomic_load_explicit(&dma.copy.request, memory_order_acquire);
    if (request != COPY_IDLE) return request != COPY_PENDING;
    return atomic_load_explicit(&dma.copy.phase, memory_order_acquire) != COPY_RUNNING;
}

int ss_dma_wait_until(uint64_t until_us)
{
    if (!copy_caller_ok()) return -1;
    int ready;
    while (!(ready = copy_ready())) {
        if (os_owner_now_us() >= until_us) return 0;
        if (os_application_wait_unless(until_us, copy_ready) == SUNSTONE_DEADLINE_ERROR) return -1;
    }
    return ready;
}

int ss_dma_reap(void) { return copy_post(COPY_REQ_REAP, 0, 0, 0); }

int ss_dma_close(void) { return copy_post(COPY_REQ_CLOSE, 0, 0, 0); }

int ss_dma_retire(void)
{
    if (os_dma_return_ready()) return 1;
    if (!copy_caller_ok() || atomic_load_explicit(&dma.copy.request, memory_order_acquire) != COPY_IDLE ||
        atomic_load_explicit(&dma.copy.phase, memory_order_acquire) != COPY_CLOSED || !dma.copy.was_opened)
        return -1;
    atomic_store_explicit(&dma.copy_retired, 1, memory_order_release);
    atomic_store_explicit(&dma.copy.client, NULL, memory_order_release);
    return 1;
}

int os_dma_stats_snapshot(struct ss_dma_owner_stats *out)
{
    if (!out || !atomic_load_explicit(&dma.admitted, memory_order_acquire)) return 0;
    *out = (struct ss_dma_owner_stats){
        .waits = atomic_load_explicit(&dma.stats.waits, memory_order_acquire),
        .wakes = atomic_load_explicit(&dma.stats.wakes, memory_order_acquire),
        .idle_us = atomic_load_explicit(&dma.stats.idle_us, memory_order_acquire),
        .idle_notifications = atomic_load_explicit(&dma.stats.idle_notifications, memory_order_acquire),
        .idle_timeouts = atomic_load_explicit(&dma.stats.idle_timeouts, memory_order_acquire),
        .deadline_expiries = atomic_load_explicit(&dma.stats.deadline_expiries, memory_order_acquire),
        .irqs = atomic_load_explicit(&dma.stats.irqs, memory_order_acquire),
        .waiting = atomic_load_explicit(&dma.stats.waiting, memory_order_acquire),
        .retired = os_dma_return_ready() != 0,
    };
    return 1;
}

int ss_dma_owner_stats(struct ss_dma_owner_stats *out)
{
    TaskHandle_t self = xTaskGetCurrentTaskHandle();
    if (!out || !self || (self != os_application_main_task() &&
        self != atomic_load_explicit(&dma.copy.client, memory_order_acquire)) ||
        os_quiesce_requested(&os_dma_owner.quiesce))
        return 0;
    return os_dma_stats_snapshot(out);
}
