/* Crypto Engine service (include/sunstone_ce.h, apps/os/os.h): one straight-line device owner on core 0
 * driving the A733 (sun60iw2) non-secure CE bank (0x04603000) via GIC INTID 200.
 *
 * The owner serves two kinds of work, one engine task at a time:
 * - An unqualified TRNG entropy reservoir (256 bytes, bring-up only) for the radio station and SSH service
 *   (os_ce_entropy_want, os_ce_entropy_ready, os_ce_entropy_failed, os_ce_entropy_bytes, os_ce_entropy_stats).
 * - Application hashes, HMACs and AES ECB/CBC/CTR calls (ss_ce_hash, ss_ce_cipher) queued on ce_owner.
 *
 * Until the first consumer or application calls CE, the engine stays untouched. On first use the owner checks
 * static MMIO and DMA-page mappings and the GIC route once, leases the CE clock and parents, cycles reset and
 * gates if boot left CE running, enables CE at 400 MHz (PLL_PERI0_400M) and sets CE_LPC bit 1 (double-entropy
 * source; the secure bank at 0x04603800 is never touched and health tests run at hardware defaults). Shared CCU
 * writes go through os_owner_update under the common register lock; private CE registers use plain os_owner_rd
 * and os_owner_wr without the global lock. A fault stays with CE: the block is reset and gated, waiters are
 * woken, later calls return -1, and the board runs on. */
#include "os.h"
#include "device-owner.h"
#include "os-task.h"
#include "os_priority_order.h"
#include "sunstone_task_capacity.h"
#include "sunstone_ce.h"
#include "board.h"
#include "a733_board.h"
#include "a733_ce.h"
#include "a733_gic_priority.h"
#include "a733_mapping_check.h"
#include "a733_rt_partition.h"
#include "aarch64_device_memory.h"
#include "sunstone_deadline.h"
#include "umem.h"
#include <string.h>

struct umem *os_large_umem(void);

#define CE_OWNER    UINT64_C(0x434550524f4245) /* "CEPROBE" */
#define CE_CCU      UINT32_C(0x02002000)
#define CE_RTC_XO   UINT32_C(0x07090160)
#define CE_GIC      UINT32_C(0x03400000)
#define CE_NS       A733_CE_NS_BASE
#define CE_BIT200   (UINT32_C(1) << 8)
#define CE_BIT201   (UINT32_C(1) << 9)
#define CE_WAITERS  2u
#define CE_IRQ_STORED_PRIORITY 0xd8u
#if defined(portPRIORITY_SHIFT)
_Static_assert(CE_IRQ_STORED_PRIORITY >= A733_GIC_STORED_API_FLOOR(configMAX_API_CALL_INTERRUPT_PRIORITY << portPRIORITY_SHIFT),
    "CE route priority must permit FreeRTOS FromISR calls");
#endif

/* Base bound for one call (device-owner.h): clock lease, bring-up CCU updates, and one task timeout.
 * Application calls add their chunk count via os_owner_call_for. */
#define CE_BASE_BOUND_US (OS_OWNER_LEASE_US + 14u * OS_OWNER_LOCK_US + A733_CE_TASK_TIMEOUT_US)

enum ce_fault_step {
    CE_F_NONE, CE_F_MAP, CE_F_GIC, CE_F_CLOCK, CE_F_PARENTS, CE_F_CCU,
    CE_F_QUIET, CE_F_LPC, CE_F_ALLOC, CE_F_CACHE, CE_F_TIMEOUT, CE_F_DEADLINE,
    CE_F_ENGINE, CE_F_TRNG_ZERO,
};

static struct os_owner ce_owner = {.bound_us = CE_BASE_BOUND_US};
static StaticTask_t ce_tcb;
SS_LINKED_TASKS(ce_task, ce_tcb);
static const struct gicv3_spi ce_line = {CE_GIC, A733_CE_NS_INTID};

static struct {
    struct a733_clock_token token;
    struct umem_buf buffer;
    struct a733_ce_memory *mem;
    uint64_t pa;
    unsigned up, clocks_touched, buffer_device, contained, irq_started, irq_masked;
    unsigned blocks, wait_wakes, wait_deadline_wakes;
    atomic_uint wanted, failed, irq_pending, irq_failed, irqs;
    TaskHandle_t waiters[CE_WAITERS];
} ce = {.irq_masked = 1};

/* Unqualified TRNG reservoir (bring-up only): owner appends, consumers draw under the kernel critical section. */
static struct {
    _Alignas(64) uint8_t bytes[256];
    unsigned count, failed;
} pool;
_Static_assert(sizeof(struct a733_ce_memory) <= 4096u &&
    offsetof(struct a733_ce_memory, iv) + 64u == offsetof(struct a733_ce_memory, input) &&
    (sizeof(struct a733_ce_memory) % 64u) == 0, "CE DMA page layout");

static void wipe(void *p, size_t n)
{
    volatile uint8_t *b = p;
    while (n--) *b++ = 0;
}

static size_t round64(size_t n)
{
    return (n + 63u) & ~(size_t)63u;
}

static int ce_cache(enum aarch64_cache_op op, const void *base, size_t bytes)
{
    return aarch64_device_cache(op, (uintptr_t)base, bytes) == 1;
}

#ifndef CE_GIC_ROUTE_DEFINED
static uint64_t ce_gic_route(uintptr_t a)
{
    uint64_t v;
    __asm__ volatile("dsb sy" ::: "memory");
    v = *(volatile uint64_t *)a;
    __asm__ volatile("dsb sy" ::: "memory");
    return v;
}
#endif
#ifndef CE_DMA_PA_DEFINED
static uint64_t ce_dma_pa(uint64_t base) { return base; }
#endif

static int ce_is_failed(void)
{
    return atomic_load_explicit(&ce.failed, memory_order_acquire) ||
           atomic_load_explicit(&ce_owner.unserved, memory_order_acquire);
}

static void notify_waiters(void)
{
    for (unsigned i = 0; i < CE_WAITERS; ++i) {
        TaskHandle_t w = __atomic_load_n(&ce.waiters[i], __ATOMIC_ACQUIRE);
        if (w) xTaskNotifyGive(w);
    }
}

/* Zero the reservoir and clean it to DRAM so seeded entropy does not linger. */
static void wipe_pool(void)
{
    taskENTER_CRITICAL();
    wipe(pool.bytes, sizeof(pool.bytes));
    pool.count = 0;
    pool.failed = 1;
    taskEXIT_CRITICAL();
    (void)ce_cache(AARCH64_CACHE_CLEAN, pool.bytes, sizeof(pool.bytes));
}

/* --- interrupt control ---------------------------------------------------------------------------------------------- */
/* ISR touches no CE registers: mask INTID 200 in GICD, latch pending, notify owner task on core 0. */
void os_ce_irq(void)
{
    UBaseType_t saved = taskENTER_CRITICAL_FROM_ISR();
    if (!ce.irq_masked) {
        ce.irq_masked = 1;
        if (!gicv3_spi_mask(&ce_line))
            atomic_store_explicit(&ce.irq_failed, 1, memory_order_release);
    } else {
        (void)gicv3_spi_mask(&ce_line);
    }
    atomic_store_explicit(&ce.irq_pending, 1, memory_order_release);
    atomic_fetch_add_explicit(&ce.irqs, 1, memory_order_relaxed);
    taskEXIT_CRITICAL_FROM_ISR(saved);
    os_owner_notify_from_isr(&ce_owner);
}

static int irq_arm(void)
{
    for (unsigned tries = 0; tries < 100u; ++tries) {
        int r = 1;
        taskENTER_CRITICAL();
        atomic_store_explicit(&ce.irq_pending, 0, memory_order_release);
        if (ce.irq_masked) {
            r = gicv3_spi_rearm(&ce_line);
            if (r == 1) ce.irq_masked = 0;
        }
        taskEXIT_CRITICAL();
        if (r > 0) return 1;
        if (r < 0) return 0;
        os_owner_sleep_us(10);
    }
    return 0;
}

static int irq_disarm(void)
{
    int ok = 1;
    taskENTER_CRITICAL();
    if (!ce.irq_masked) {
        ce.irq_masked = 1;
        ok = gicv3_spi_mask(&ce_line);
    }
    atomic_store_explicit(&ce.irq_pending, 0, memory_order_release);
    taskEXIT_CRITICAL();
    return ok;
}

static int irq_retire(void)
{
    if (!ce.irq_started) return 1;
    if (!irq_disarm()) return 0;
    for (unsigned tries = 0; tries < 100u; ++tries) {
        const int masked = gicv3_spi_masked(&ce_line);
        if (masked < 0) return 0;
        if (masked) break;
        if (tries == 99u) return 0;
        os_owner_sleep_us(10);
    }
    os_owner_wr(CE_GIC + 0x298, CE_BIT200);
    return !((os_owner_rd(CE_GIC + 0x218) | os_owner_rd(CE_GIC + 0x318)) & CE_BIT200) &&
           !(os_owner_rd(CE_GIC + 0x118) & CE_BIT201);
}

/* --- clock, reset and fault containment ----------------------------------------------------------------------------- */
/* Reverse of vendor bring-up: bus sys gate, CE MBUS gate (bit 2, preserving neighbors), module clock gate,
 * bus gate, both resets (CE_SYS_RST bit 17 and CE_RST bit 16), then clock source/divider. */
static int clock_down(void)
{
    static const struct { uint32_t off, mask; } steps[] = {
        {0xac4, 2u}, {0x5e4, 4u}, {0xac0, UINT32_C(1) << 31},
        {0xac4, 1u}, {0xac4, 0x30000u}, {0xac0, 0x0700001fu},
    };
    for (unsigned i = 0; i < sizeof(steps) / sizeof(*steps); ++i) {
        const uintptr_t a = CE_CCU + steps[i].off;
        if ((os_owner_rd(a) & steps[i].mask) && !os_owner_update(a, steps[i].mask, 0))
            return 0;
    }
    return (os_owner_rd(CE_CCU + 0xac0) & 0x8700001fu) == 0 &&
           (os_owner_rd(CE_CCU + 0xac4) & 0x30003u) == 0 &&
           (os_owner_rd(CE_CCU + 0x5e4) & 4u) == 0;
}

/* Vendor sun60iw2 bring-up order to 400 MHz (PLL_PERI0_400M / 1). */
static int clock_up(void)
{
    static const struct { uint32_t off, mask, val; } steps[] = {
        {0xac0, 0x8700001fu, 0x01000000u},
        {0xac4, 0x00030000u, 0x00030000u},
        {0xac4, 0x00000001u, 0x00000001u},
        {0xac0, 0x80000000u, 0x80000000u},
        {0x5e4, 0x00000004u, 0x00000004u},
        {0xac4, 0x00000002u, 0x00000002u},
    };
    for (unsigned i = 0; i < sizeof(steps) / sizeof(*steps); ++i)
        if (!os_owner_update(CE_CCU + steps[i].off, steps[i].mask, steps[i].val))
            return 0;
    return 1;
}

static void scrub_dma_data(void)
{
    if (!ce.mem) return;
    const size_t span = sizeof(*ce.mem) - offsetof(struct a733_ce_memory, output);
    wipe(ce.mem->output, span);
    (void)ce_cache(AARCH64_CACHE_CLEAN, ce.mem->output, round64(span));
}

static int ce_fault(unsigned step, uint32_t detail)
{
    if (!atomic_exchange_explicit(&ce.failed, 1, memory_order_acq_rel)) {
        (void)irq_disarm();
        ce.up = 0;
        if (ce.clocks_touched) {
            ce.contained = (unsigned)clock_down();
            if (ce.contained && !os_owner_clock_release(&ce.token))
                ce.contained = 0;
            if (!ce.contained && ce.token.id) {
                if (a733_clock_retain(&providers.shared.clocks, &ce.token) != A733_CLOCK_BUSY)
                    ce.token = (struct a733_clock_token){0};
            }
            if (ce.contained) scrub_dma_data();
        } else {
            ce.contained = (unsigned)os_owner_clock_release(&ce.token);
        }
        wipe_pool();
        os_owner_fault(&ce_owner, step, detail);
        notify_waiters();
    }
    return 0;
}

/* One-time bring-up on first use: verify static mappings and GIC route, acquire clock lease, verify parents,
 * cycle reset/gates to exclude any prior boot-ROM DMA, enable CE at 400 MHz and allocate the 4 KiB DMA page. */
static int bring_up(void)
{
    static const struct a733_mapping_rule dev = {A733_MAPPING_WRITE, 1, {{A733_MAIR_DEVICE_NGNRNE, A733_SH_OUTER}}, 0, 1};
    static const uintptr_t mmio[] = {0x02002000, 0x02003000, CE_RTC_XO, CE_NS, CE_GIC + 0x118, CE_GIC + 0x6640};
    for (unsigned i = 0; i < sizeof(mmio) / sizeof(*mmio); ++i)
        if (!a733_mapping_check(aarch64_device_translate, mmio[i], mmio[i], &dev))
            return ce_fault(CE_F_MAP, i + 1u);

    /* Verify EL3 GIC route (apps/os/image-tables.c): INTID 200 level-sensitive, priority 0xd8, routed to this core,
     * quiet (disabled, not pending, not active), and secure INTID 201 permanently masked. */
    const uint64_t route = ce_gic_route(CE_GIC + 0x6640);
    const unsigned core = (unsigned)(route >> 8) & 255u;
    if ((os_owner_rd(CE_GIC + 0xc30) & (3u << 16)) ||
        (os_owner_rd(CE_GIC + 0x4c8) & 255u) != A733_GIC_NS_VIEW(CE_IRQ_STORED_PRIORITY) ||
        (route & ~(UINT64_C(255) << 8)) || core != (unsigned)portGET_CORE_ID() ||
        ((os_owner_rd(CE_GIC + 0x118) | os_owner_rd(CE_GIC + 0x218) | os_owner_rd(CE_GIC + 0x318)) & CE_BIT200) ||
        (os_owner_rd(CE_GIC + 0x118) & CE_BIT201))
        return ce_fault(CE_F_GIC, 0);
    ce.irq_started = 1;

    if (!os_owner_clock(CE_OWNER,
            A733_CLOCK_PERI0 | A733_CLOCK_REF | A733_CLOCK_OSC | A733_CLOCK_FABRIC | A733_CLOCK_RC16M,
            A733_CLOCK_CE, &ce.token))
        return ce_fault(CE_F_CLOCK, 0);

    static const uint32_t expected_fabric[3] = A733_BOARD_FABRIC;
    const uint32_t fabric[3] = {
        os_owner_rd(CE_CCU + 0x500), os_owner_rd(CE_CCU + 0x580), os_owner_rd(CE_CCU + 0x588),
    };
    if (!a733_ce_parents_valid(os_owner_rd(CE_RTC_XO), os_owner_rd(CE_CCU),
            os_owner_rd(CE_CCU + 0xa0), os_owner_rd(CE_CCU + 0xa8), os_owner_rd(CE_CCU + 0xac),
            fabric, expected_fabric, os_owner_rd(CE_CCU + 0x1908), os_owner_rd(CE_CCU + 0x1988), 1u))
        return ce_fault(CE_F_PARENTS, 0);

    ce.clocks_touched = 1;
    if (!clock_down() || !clock_up())
        return ce_fault(CE_F_CCU, os_owner_rd(CE_CCU + 0xac4));

    if ((os_owner_rd(CE_NS + A733_CE_REG_ICR) & 0xfu) ||
        (os_owner_rd(CE_NS + A733_CE_REG_ISR) & 0xffu) ||
        os_owner_rd(CE_NS + A733_CE_REG_ERR) ||
        (os_owner_rd(CE_NS + A733_CE_REG_TLR) & A733_CE_TLR_BUSY_MASK))
        return ce_fault(CE_F_QUIET, os_owner_rd(CE_NS + A733_CE_REG_ISR));

    /* Enable the TRNG double-entropy source (CE_REG_LPC bit 1); refuse low-power mode (bit 0). */
    const uint32_t lpc = os_owner_rd(CE_NS + A733_CE_REG_LPC);
    if (lpc & 1u) return ce_fault(CE_F_LPC, lpc);
    if (!(lpc & 2u)) {
        os_owner_wr(CE_NS + A733_CE_REG_LPC, lpc | 2u);
        if (os_owner_rd(CE_NS + A733_CE_REG_LPC) != (lpc | 2u))
            return ce_fault(CE_F_LPC, os_owner_rd(CE_NS + A733_CE_REG_LPC));
    }

    struct umem *ledger = os_large_umem();
    if (!ledger) return ce_fault(CE_F_ALLOC, 1);
    struct umem_request req = {
        .bytes = 4096, .align = 4096, .window = 4096,
        .device_mask = UMEM_DEV_CRYPTO, .owner = UMEM_OWNER_KERNEL,
        .policy = UMEM_WB, .flags = UMEM_RAW,
    };
    int status = umem_alloc(ledger, &req, &ce.buffer);
    if (status != UMEM_OK) return ce_fault(CE_F_ALLOC, 2u | ((unsigned)(-status) << 4));
    if (!umem_ready(ledger, &ce.buffer)) return ce_fault(CE_F_ALLOC, 3);
    ce.mem = (struct a733_ce_memory *)(uintptr_t)ce.buffer.base;
    ce.pa = ce_dma_pa(ce.buffer.base);
    if (!ce.pa || (ce.pa & 63u) || ce.pa >= (UINT64_C(1) << 40) ||
        sizeof(*ce.mem) > (UINT64_C(1) << 40) - ce.pa)
        return ce_fault(CE_F_ALLOC, 5);
    static const struct a733_mapping_rule wb = {A733_MAPPING_WRITE, 1, {{A733_MAIR_NORMAL_WB, A733_SH_INNER}}, 0, 1};
    if (!a733_mapping_check_stride(aarch64_device_translate, (uintptr_t)ce.mem, ce.pa, sizeof(*ce.mem), 64, &wb))
        return ce_fault(CE_F_MAP, 0x10u);
    wipe(ce.mem, 4096);
    if (!ce_cache(AARCH64_CACHE_CLEAN_INVALIDATE, ce.mem, 4096))
        return ce_fault(CE_F_CACHE, 0);
    status = umem_handoff(ledger, &ce.buffer, UMEM_CPU, UMEM_DEVICE, NULL, 0);
    if (status != UMEM_OK) return ce_fault(CE_F_ALLOC, 4u | ((unsigned)(-status) << 4));
    ce.buffer_device = 1;
    ce.up = 1;
    return 1;
}

static int ce_close(void)
{
    wipe_pool();
    notify_waiters();
    if (!ce.clocks_touched && !ce.token.id && !ce.buffer.generation)
        return ce_is_failed() ? (int)ce.contained : 1;
    int ok = 1;
    if (ce.irq_started && !irq_retire()) ok = 0;
    if (ce.up) {
        if (!clock_down()) ok = 0;
        ce.up = 0;
    } else if (ce_is_failed() && !ce.contained) {
        ok = 0;
    }
    if (!os_owner_clock_release(&ce.token)) ok = 0;
    if (ce.buffer.generation && ok) {
        struct umem *ledger = os_large_umem();
        if (!ledger) ok = 0;
        else {
            if (ce.buffer_device) {
                if (umem_handoff(ledger, &ce.buffer, UMEM_DEVICE, UMEM_CPU, NULL, 0) != UMEM_OK) ok = 0;
                else ce.buffer_device = 0;
            }
            if (ok) {
                wipe(ce.mem, 4096);
                (void)ce_cache(AARCH64_CACHE_CLEAN_INVALIDATE, ce.mem, 4096);
                if (umem_free(ledger, &ce.buffer) != UMEM_OK) ok = 0;
                else { memset(&ce.buffer, 0, sizeof(ce.buffer)); ce.mem = NULL; ce.pa = 0; }
            }
        }
    }
    return ok;
}

/* --- single-task engine runner -------------------------------------------------------------------------------------- */
/* Run one prepared descriptor on channel 2, waiting for INTID 200 without holding the global register lock. */
static int run_task(uint32_t doorbell)
{
    if ((os_owner_rd(CE_NS + A733_CE_REG_ICR) & 0xfu) ||
        (os_owner_rd(CE_NS + A733_CE_REG_ISR) & 0xffu) ||
        os_owner_rd(CE_NS + A733_CE_REG_ERR) ||
        (os_owner_rd(CE_NS + A733_CE_REG_TLR) & A733_CE_TLR_BUSY_MASK))
        return ce_fault(CE_F_QUIET, os_owner_rd(CE_NS + A733_CE_REG_ISR));

    /* Unmask INTID 200 while CE_ICR/CE_ISR are quiet, before CE_TLR launches the task. */
    if (!irq_arm()) return ce_fault(CE_F_GIC, 1);

    os_owner_wr(CE_NS + A733_CE_REG_TSK0, (uint32_t)ce.pa);
    os_owner_wr(CE_NS + A733_CE_REG_TSK1, (os_owner_rd(CE_NS + A733_CE_REG_TSK1) & ~0xffu) | (uint32_t)(ce.pa >> 32));
    os_owner_wr(CE_NS + A733_CE_REG_ICR, (os_owner_rd(CE_NS + A733_CE_REG_ICR) & ~4u) | 4u);
    const uint64_t deadline = os_owner_now_us() + A733_CE_TASK_TIMEOUT_US;
    os_owner_wr(CE_NS + A733_CE_REG_TLR, doorbell);

    for (;;) {
        if (atomic_load_explicit(&ce.irq_failed, memory_order_acquire))
            return ce_fault(CE_F_GIC, 2);
        if (atomic_load_explicit(&ce.irq_pending, memory_order_acquire))
            break;
        if (os_owner_rd(CE_NS + A733_CE_REG_ISR) & 0x30u)
            break;
        if (os_owner_now_us() >= deadline)
            return ce_fault(CE_F_TIMEOUT, os_owner_rd(CE_NS + A733_CE_REG_ISR));
        const int w = sunstone_deadline_wait_until(deadline);
        if (w == SUNSTONE_DEADLINE_ERROR)
            return ce_fault(CE_F_DEADLINE, 0);
        ++ce.wait_wakes;
        if (w == SUNSTONE_DEADLINE_EXPIRED)
            ++ce.wait_deadline_wakes;
    }

    if (!irq_disarm()) return ce_fault(CE_F_GIC, 3);
    const uint32_t isr = os_owner_rd(CE_NS + A733_CE_REG_ISR);
    const uint32_t err = os_owner_rd(CE_NS + A733_CE_REG_ERR);
    if (err || (isr & ~0x30u) || ((isr >> 4) & 3u) != 1u)
        return ce_fault(CE_F_ENGINE, ((err & 0xffffu) << 16) | (isr & 0xffffu));
    os_owner_wr(CE_NS + A733_CE_REG_ISR, 0x30u);
    os_owner_wr(CE_NS + A733_CE_REG_ICR, os_owner_rd(CE_NS + A733_CE_REG_ICR) & ~4u);
    if (os_owner_rd(CE_NS + A733_CE_REG_ICR) & 0xfu)
        return ce_fault(CE_F_ENGINE, 0xffffffu);
    return 1;
}

/* --- TRNG reservoir ------------------------------------------------------------------------------------------------- */
static int pool_needs_refill(void)
{
    taskENTER_CRITICAL();
    const int need = !pool.failed && pool.count + A733_CE_RANDOM_BYTES <= sizeof(pool.bytes);
    taskEXIT_CRITICAL();
    return need;
}

static int refill_one(void)
{
    const uint64_t out_pa = ce.pa + offsetof(struct a733_ce_memory, output);
    a733_ce_desc_trng(ce.mem->descriptor, out_pa, A733_CE_RANDOM_BYTES);
    if (!ce_cache(AARCH64_CACHE_CLEAN, ce.mem->descriptor, sizeof(ce.mem->descriptor)) ||
        !ce_cache(AARCH64_CACHE_CLEAN_INVALIDATE, ce.mem->output, sizeof(ce.mem->output)))
        return ce_fault(CE_F_CACHE, 1);
    if (!run_task(A733_CE_TLR_HASH_RBG)) return 0;
    if (!ce_cache(AARCH64_CACHE_INVALIDATE, ce.mem->output, sizeof(ce.mem->output)))
        return ce_fault(CE_F_CACHE, 2);

    uint8_t block[A733_CE_RANDOM_BYTES];
    memcpy(block, ce.mem->output, sizeof(block));
    wipe(ce.mem->output, sizeof(ce.mem->output));
    if (!ce_cache(AARCH64_CACHE_CLEAN, ce.mem->output, sizeof(ce.mem->output))) {
        wipe(block, sizeof(block));
        return ce_fault(CE_F_CACHE, 3);
    }
    if (ce.blocks == 0) {
        uint8_t any = 0;
        for (unsigned i = 0; i < sizeof(block); ++i) any |= block[i];
        if (!any) { wipe(block, sizeof(block)); return ce_fault(CE_F_TRNG_ZERO, 0); }
    }
    ++ce.blocks;
    taskENTER_CRITICAL();
    if (!pool.failed && pool.count + sizeof(block) <= sizeof(pool.bytes)) {
        memcpy(pool.bytes + pool.count, block, sizeof(block));
        pool.count += sizeof(block);
    }
    taskEXIT_CRITICAL();
    wipe(block, sizeof(block));
    return 1;
}

/* --- application hash / HMAC ---------------------------------------------------------------------------------------- */
static struct {
    unsigned method, block;
    uint64_t done, message;
    size_t queued;
    uint8_t state[64];
    uint8_t buffer[A733_CE_HASH_CHUNK + 128u];
} h;

static int hash_compress(size_t take)
{
    if (os_quiesce_requested(&ce_owner.quiesce)) return 0;
    const unsigned state_bytes = a733_ce_digest_state(h.method);
    const unsigned cont = h.done != 0;
    memcpy(ce.mem->input, h.buffer, take);
    if (cont) memcpy(ce.mem->iv, h.state, state_bytes);
    a733_ce_desc_hash(ce.mem->descriptor, h.method,
        ce.pa + offsetof(struct a733_ce_memory, input), (uint32_t)take,
        ce.pa + offsetof(struct a733_ce_memory, iv), cont, (h.done + take) * 8u,
        ce.pa + offsetof(struct a733_ce_memory, output), state_bytes);

    const void *src_base = cont ? (const void *)ce.mem->iv : (const void *)ce.mem->input;
    const size_t src_bytes = (cont ? sizeof(ce.mem->iv) : 0u) + round64(take);
    if (!ce_cache(AARCH64_CACHE_CLEAN, ce.mem->descriptor, sizeof(ce.mem->descriptor)) ||
        !ce_cache(AARCH64_CACHE_CLEAN, src_base, src_bytes) ||
        !ce_cache(AARCH64_CACHE_CLEAN_INVALIDATE, ce.mem->output, sizeof(ce.mem->output)))
        return ce_fault(CE_F_CACHE, 4);
    if (!run_task(A733_CE_TLR_HASH_RBG)) return 0;
    if (!ce_cache(AARCH64_CACHE_INVALIDATE, ce.mem->output, sizeof(ce.mem->output)))
        return ce_fault(CE_F_CACHE, 5);
    memcpy(h.state, ce.mem->output, state_bytes);
    h.done += take;
    h.queued -= take;
    if (h.queued) memmove(h.buffer, h.buffer + take, h.queued);
    return 1;
}

static void hash_begin(unsigned method)
{
    wipe(&h, sizeof(h));
    h.method = method;
    h.block = a733_ce_digest_block(method);
}

static int hash_absorb(const uint8_t *in, size_t n)
{
    while (n) {
        size_t take = A733_CE_HASH_CHUNK - h.queued;
        if (take > n) take = n;
        memcpy(h.buffer + h.queued, in, take);
        h.queued += take;
        h.message += take;
        in += take;
        n -= take;
        if (h.queued == A733_CE_HASH_CHUNK && !hash_compress(A733_CE_HASH_CHUNK))
            return 0;
    }
    return 1;
}

static int hash_finish(uint8_t *digest)
{
    const size_t padded = (h.queued + 1u + h.block / 8u + h.block - 1u) & ~(size_t)(h.block - 1u);
    h.buffer[h.queued] = 0x80u;
    memset(h.buffer + h.queued + 1u, 0, padded - h.queued - 1u);
    const uint64_t bits = h.message * 8u;
    for (unsigned i = 0; i < 8u; ++i)
        h.buffer[h.method == SS_CE_MD5 ? padded - 8u + i : padded - 1u - i] = (uint8_t)(bits >> (8u * i));
    h.queued = padded;
    while (h.queued)
        if (!hash_compress(h.queued > A733_CE_HASH_CHUNK ? A733_CE_HASH_CHUNK : h.queued))
            return 0;
    memcpy(digest, h.state, a733_ce_digest_size(h.method));
    return 1;
}

struct hash_args {
    unsigned method;
    const uint8_t *key;
    size_t key_bytes;
    const uint8_t *data;
    size_t bytes;
    uint8_t *digest;
};

static int hash_op(const struct hash_args *x)
{
    if (ce_is_failed()) return -1;
    if (!ce.up && !bring_up()) return -1;
    if (!os_service_running(OS_SERVICE_CE)) os_service_ready(OS_SERVICE_CE);

    const unsigned size = a733_ce_digest_size(x->method);
    uint8_t key[128] = {0}, inner[64], pad[128];
    int ok = 1;
    if (!x->key_bytes) {
        hash_begin(x->method);
        ok = hash_absorb(x->data, x->bytes) && hash_finish(x->digest);
    } else {
        const unsigned block = a733_ce_digest_block(x->method);
        if (x->key_bytes > block) {
            hash_begin(x->method);
            ok = hash_absorb(x->key, x->key_bytes) && hash_finish(key);
        } else {
            memcpy(key, x->key, x->key_bytes);
        }
        for (unsigned i = 0; i < block; ++i) pad[i] = key[i] ^ 0x36u;
        if (ok) {
            hash_begin(x->method);
            ok = hash_absorb(pad, block) && hash_absorb(x->data, x->bytes) && hash_finish(inner);
        }
        for (unsigned i = 0; i < block; ++i) pad[i] = key[i] ^ 0x5cu;
        if (ok) {
            hash_begin(x->method);
            ok = hash_absorb(pad, block) && hash_absorb(inner, size) && hash_finish(x->digest);
        }
        wipe(pad, sizeof(pad));
        wipe(inner, sizeof(inner));
        wipe(key, sizeof(key));
    }
    wipe(&h, sizeof(h));
    if (ce.up) scrub_dma_data();
    return ok ? 1 : -1;
}

/* --- application AES ------------------------------------------------------------------------------------------------ */
struct cipher_args {
    unsigned mode, decrypt;
    const uint8_t *key;
    size_t key_bytes;
    uint8_t *iv;
    const uint8_t *input;
    uint8_t *output;
    size_t bytes;
};

static int cipher_op(const struct cipher_args *x)
{
    if (ce_is_failed()) return -1;
    if (!ce.up && !bring_up()) return -1;
    if (!os_service_running(OS_SERVICE_CE)) os_service_ready(OS_SERVICE_CE);

    uint8_t chain[16] = {0}, next[16];
    if (x->mode != SS_CE_ECB) memcpy(chain, x->iv, 16);

    /* Publish the key once for all chunks of this call; scrub once at the end. */
    wipe(ce.mem->key, sizeof(ce.mem->key));
    memcpy(ce.mem->key, x->key, x->key_bytes);
    int ok = ce_cache(AARCH64_CACHE_CLEAN, ce.mem->key, sizeof(ce.mem->key));
    if (!ok) (void)ce_fault(CE_F_CACHE, 6);

    const uint64_t key_pa = ce.pa + offsetof(struct a733_ce_memory, key);
    const uint64_t iv_pa = ce.pa + offsetof(struct a733_ce_memory, iv);
    const uint64_t next_iv_pa = ce.pa + offsetof(struct a733_ce_memory, output);
    const uint64_t in_pa = ce.pa + offsetof(struct a733_ce_memory, input);
    const uint64_t out_pa = ce.pa + offsetof(struct a733_ce_memory, cipher_output);

    for (size_t at = 0; ok && at < x->bytes;) {
        if (os_quiesce_requested(&ce_owner.quiesce)) { ok = 0; break; }
        const size_t take = x->bytes - at > A733_CE_CIPHER_CHUNK ? A733_CE_CIPHER_CHUNK : x->bytes - at;
        /* CBC decryption continues from the last ciphertext block, read before in-place output overwrites it. */
        if (x->mode == SS_CE_CBC && x->decrypt) memcpy(next, x->input + at + take - 16u, 16);

        memcpy(ce.mem->input, x->input + at, take);
        if (x->mode != SS_CE_ECB) {
            wipe(ce.mem->iv, sizeof(ce.mem->iv));
            memcpy(ce.mem->iv, chain, 16);
        }
        a733_ce_desc_aes(ce.mem->descriptor, x->mode, x->mode == SS_CE_CTR ? 0u : x->decrypt,
            (unsigned)x->key_bytes, x->mode == SS_CE_CTR ? 128u : 0u,
            key_pa, iv_pa, next_iv_pa, in_pa, out_pa, (uint32_t)take);

        const size_t span = round64(take);
        const void *src_base = x->mode != SS_CE_ECB ? (const void *)ce.mem->iv : (const void *)ce.mem->input;
        const size_t src_bytes = (x->mode != SS_CE_ECB ? sizeof(ce.mem->iv) : 0u) + span;
        if (!ce_cache(AARCH64_CACHE_CLEAN, ce.mem->descriptor, sizeof(ce.mem->descriptor)) ||
            !ce_cache(AARCH64_CACHE_CLEAN, src_base, src_bytes) ||
            !ce_cache(AARCH64_CACHE_CLEAN_INVALIDATE, ce.mem->cipher_output, span) ||
            (x->mode != SS_CE_ECB && !ce_cache(AARCH64_CACHE_CLEAN_INVALIDATE, ce.mem->output, sizeof(ce.mem->output)))) {
            ok = ce_fault(CE_F_CACHE, 7);
            break;
        }
        if (!run_task(A733_CE_TLR_SYMM)) { ok = 0; break; }
        if (!ce_cache(AARCH64_CACHE_INVALIDATE, ce.mem->cipher_output, span) ||
            (x->mode != SS_CE_ECB && !ce_cache(AARCH64_CACHE_INVALIDATE, ce.mem->output, sizeof(ce.mem->output)))) {
            ok = ce_fault(CE_F_CACHE, 8);
            break;
        }
        memcpy(x->output + at, ce.mem->cipher_output, take);
        if (x->mode == SS_CE_CBC && !x->decrypt) memcpy(next, x->output + at + take - 16u, 16);
        if (x->mode == SS_CE_CTR) {
            memcpy(next, chain, 16);
            uint64_t carry = take / 16u;
            for (unsigned i = 16; i-- && carry;) {
                carry += next[i];
                next[i] = (uint8_t)carry;
                carry >>= 8;
            }
        }
        if (x->mode != SS_CE_ECB) memcpy(chain, next, 16);
        at += take;
    }

    if (ce.up) scrub_dma_data();
    if (ok && x->mode != SS_CE_ECB) memcpy(x->iv, chain, 16);
    wipe(chain, sizeof(chain));
    wipe(next, sizeof(next));
    return ok ? 1 : -1;
}

/* --- owner task and public entry points ----------------------------------------------------------------------------- */
enum { CALL_HASH, CALL_CIPHER };
static int dispatch(unsigned op, void *arg)
{
    if (op == CALL_HASH) return hash_op(arg);
    if (op == CALL_CIPHER) return cipher_op(arg);
    return -1;
}

static void drain_calls_fail(void)
{
    for (struct os_owner_call *c; (c = os_owner_take(&ce_owner));)
        os_owner_finish(c, -1);
}

static void ce_task(void *unused)
{
    (void)unused;
    os_owner_begin(&ce_owner);
    for (;;) {
        if (os_quiesce_requested(&ce_owner.quiesce)) {
            if (os_quiesce_result(&ce_owner.quiesce) == OS_QUIESCE_PENDING) {
                drain_calls_fail();
                os_owner_closed(&ce_owner, ce_close() ? 1 : -1);
            } else {
                drain_calls_fail();
                (void)sunstone_deadline_wait_until(OS_NO_DEADLINE_US);
            }
            continue;
        }
        struct os_owner_call *call = os_owner_take(&ce_owner);
        if (call) {
            os_owner_finish(call, dispatch(os_owner_call_op(call), os_owner_call_arg(call)));
            continue;
        }
        if (atomic_load_explicit(&ce.wanted, memory_order_acquire) && !ce_is_failed() && pool_needs_refill()) {
            if (!ce.up && !bring_up()) continue;
            if (refill_one()) {
                if (!os_service_running(OS_SERVICE_CE) && os_ce_entropy_ready())
                    os_service_ready(OS_SERVICE_CE);
                notify_waiters();
            }
            continue;
        }
        int stop = 0;
        call = os_owner_next_until(&ce_owner, OS_NO_DEADLINE_US, &stop);
        if (call)
            os_owner_finish(call, dispatch(os_owner_call_op(call), os_owner_call_arg(call)));
    }
}

int os_ce_pins(struct a733_pin_handoff *pins) { return pins != NULL; }
int os_ce_start(void)
{
    if (!os_owner_register(&ce_owner, OS_QUIESCE_CE, OS_SERVICE_CE)) return 0;
    /* Bound to the service core (core 0), where INTID 200 is routed (apps/os/image-tables.c) and bring_up checks portGET_CORE_ID(). */
    ce_owner.priority = OS_PRIORITY_CE;
    ce_owner.task = os_guarded_task_create_affinity(ce_task, "os-ce", 2048, NULL, ce_owner.priority, &ce_tcb,
                                                    (UBaseType_t)(1u << A733_SMP_SERVICE_CORE));
    return ce_owner.task != NULL;
}

int os_ce_entropy_want(TaskHandle_t waiter)
{
    if (!ce_owner.task || !waiter || atomic_load_explicit(&ce_owner.unserved, memory_order_acquire))
        return 0;
    os_owner_priority_check(OS_PRIORITY_CE);
    unsigned i = 0;
    for (; i < CE_WAITERS; ++i) {
        TaskHandle_t empty = NULL;
        if (__atomic_compare_exchange_n(&ce.waiters[i], &empty, waiter, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ||
            empty == waiter)
            break;
    }
    if (i == CE_WAITERS) return 0;
    if (!atomic_exchange_explicit(&ce.wanted, 1, memory_order_acq_rel)) {
        (void)os_owner_start(&ce_owner);
        xTaskNotifyGive(ce_owner.task);
    }
    return 1;
}

int os_ce_entropy_ready(void)
{
    if (!ce.up || ce_is_failed()) return 0;
    taskENTER_CRITICAL();
    const int ready = !pool.failed && pool.count >= 128u;
    taskEXIT_CRITICAL();
    return ready;
}

int os_ce_entropy_failed(void)
{
    return ce_is_failed();
}

void os_ce_entropy_stats(unsigned *blocks, unsigned *irqs, unsigned *wait_wakes, unsigned *wait_deadline_wakes)
{
    if (blocks) *blocks = ce.blocks;
    if (irqs) *irqs = atomic_load_explicit(&ce.irqs, memory_order_relaxed);
    if (wait_wakes) *wait_wakes = ce.wait_wakes;
    if (wait_deadline_wakes) *wait_deadline_wakes = ce.wait_deadline_wakes;
}

int os_ce_entropy_bytes(void *context, uint8_t *out, size_t n)
{
    (void)context;
    int taken = 0;
    taskENTER_CRITICAL();
    if (out && n && n <= pool.count && !pool.failed) {
        memcpy(out, pool.bytes, n);
        memmove(pool.bytes, pool.bytes + n, pool.count - n);
        wipe(pool.bytes + pool.count - n, n);
        pool.count -= (unsigned)n;
        taken = 1;
    }
    taskEXIT_CRITICAL();
    if (taken && ce_owner.task) xTaskNotifyGive(ce_owner.task);
    return taken;
}

static uint64_t chunks_bound_us(uint64_t chunks)
{
    const uint64_t max_chunks = (UINT64_MAX - CE_BASE_BOUND_US - 1u) / A733_CE_TASK_TIMEOUT_US;
    return (chunks > max_chunks ? max_chunks : chunks) * A733_CE_TASK_TIMEOUT_US;
}

int ss_ce_hash(unsigned method, const void *key, size_t key_bytes, const void *data, size_t bytes,
    uint8_t *digest, size_t digest_bytes)
{
    if (!a733_ce_digest_block(method) || !digest || digest_bytes != a733_ce_digest_size(method) ||
        (bytes && !data) || (key_bytes && !key) || key_bytes > SS_CE_HMAC_KEY_MAX ||
        bytes > (UINT64_MAX >> 3) - A733_CE_HASH_CHUNK - SS_CE_HMAC_KEY_MAX ||
        !os_owner_start(&ce_owner))
        return -1;
    struct hash_args x = {method, key, key_bytes, data, bytes, digest};
    const uint64_t chunks = (bytes + 128u + A733_CE_HASH_CHUNK - 1u) / A733_CE_HASH_CHUNK + (key_bytes ? 4u : 0u);
    return os_owner_call_for(&ce_owner, CALL_HASH, &x, chunks_bound_us(chunks));
}

int ss_ce_cipher(unsigned mode, unsigned decrypt, const uint8_t *key, size_t key_bytes, uint8_t iv[16],
    const void *input, void *output, size_t bytes)
{
    if (mode > SS_CE_CTR || decrypt > 1u || !key ||
        (key_bytes != 16u && key_bytes != 24u && key_bytes != 32u) ||
        (mode != SS_CE_ECB && !iv) || !input || !output || !bytes || (bytes % 16u) ||
        !os_owner_start(&ce_owner))
        return -1;
    struct cipher_args x = {mode, decrypt, key, key_bytes, iv, input, output, bytes};
    const uint64_t chunks = (bytes + A733_CE_CIPHER_CHUNK - 1u) / A733_CE_CIPHER_CHUNK;
    return os_owner_call_for(&ce_owner, CALL_CIPHER, &x, chunks_bound_us(chunks));
}
