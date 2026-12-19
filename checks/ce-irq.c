/* Verify the real Crypto Engine owner (apps/os/ce.c) on the real FreeRTOS kernel (host_rtos),
 * real deadline runtime (runtime/deadline.c), real quiesce coordinator (apps/os/quiesce.c),
 * and real clock lease registry (drivers/clock/a733_clock_leases.c).
 *
 * Exercises:
 * 1. Asynchronous INTID 200 completion firing while ce_task is blocked in sunstone_deadline_wait_until.
 * 2. Spurious task notification arriving mid-task: ce_task resumes waiting and completes on INTID 200.
 * 3. Fast completion (CE_ISR ready before wait): finishes with zero sleep.
 * 4. Concurrent entropy consumer task (os_ce_entropy_want/ready/bytes) + application ss_ce_hash/ss_ce_cipher
 *    over the real inter-task owner queue and real a733_clock_leases exclusive/shared arbitration.
 * 5. Real OS quiesce (os_quiesce_step_to): drains calls, retires INTID 200, gates CE clocks, releases
 *    the real clock lease and umem buffer, and completes OS_QUIESCE_CLOSED. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "host_rtos.h"
#include "sunstone_deadline.h"
#include "sunstone_ce.h"
#include "a733_clock_leases.h"
#include "a733_board.h"
#include "umem.h"
#include "quiesce.h"
#include "device-owner.h"

#define DMA_PA_BASE UINT64_C(0x44000000)
static _Alignas(4096) uint8_t dma_page[4096];

#define CE_GIC_ROUTE_DEFINED
static uint64_t ce_gic_route(uintptr_t a) { assert(a == UINT32_C(0x03400000) + 0x6640u); return 0; }
#define CE_DMA_PA_DEFINED
static uint64_t ce_dma_pa(uint64_t base) { assert(base == (uint64_t)(uintptr_t)dma_page); return DMA_PA_BASE; }

#include "../apps/os/ce.c"

struct board_application board;
struct board_provider providers;
static struct a733_clock_holder clock_holders[8];
static struct umem fake_ledger;
static int umem_allocd, umem_dev;
static int service_running_flag, service_stopped, stop_req;
int os_stop_requested(void) { return stop_req; }

static int clock_now(void *v, uint64_t *out) { (void)v; *out = host_time_us(); return 1; }
int a733_counter_clock_now(void *v, uint64_t *out) { return clock_now(v, out); }
int os_service_open(enum os_service s) { assert(s == OS_SERVICE_CE); return service_stopped ? -1 : 0; }
void os_service_ready(enum os_service s) { assert(s == OS_SERVICE_CE); service_running_flag = 1; }
int os_service_running(enum os_service s) { assert(s == OS_SERVICE_CE); return service_running_flag; }
int os_service_failed(enum os_service s) { (void)s; service_stopped = 1; return 0; }
void os_service_absent(enum os_service s) { (void)s; service_stopped = 1; }
void os_service_stop_done(enum os_service s) { (void)s; service_stopped = 1; }
int os_service_started(enum os_service s) { (void)s; return 1; }
int os_stop_critical(uint32_t s, uint32_t v, const void *c) { (void)s; (void)v; (void)c; return 0; }

void *os_guarded_task_stack(uint32_t words)
{
    (void)words;
    static StackType_t stack[2048];
    return stack;
}
TaskHandle_t os_task_create_static_affinity_set(const void *sp, TaskFunction_t entry, const char *name,
    uint32_t words, void *arg, UBaseType_t prio, StackType_t *stk, StaticTask_t *tcb, UBaseType_t aff)
{
    (void)sp; (void)aff;
    return xTaskCreateStatic(entry, name, words, arg, prio, stk, tcb);
}

/* Real FreeRTOS inter-task call queue matching apps/os/device-owner.c. */
struct os_owner_call {
    unsigned op;
    void *arg;
    int result;
    atomic_uint done;
    TaskHandle_t waiter;
    struct os_owner_call *next;
};
static enum os_quiesce_result ce_quiesce_step(struct os_quiesce *q)
{
    if (ce_owner.task) xTaskNotifyGive(ce_owner.task);
    return os_quiesce_result(q);
}
int os_owner_register(struct os_owner *o, enum os_quiesce_owner owner, enum os_service s)
{
    o->quiesce.owner = owner;
    o->quiesce.order = OS_QUIESCE_DEVICES;
    o->quiesce.device = OS_QUIESCE_DEVICE(s);
    o->quiesce.step = ce_quiesce_step;
    return os_quiesce_register(&o->quiesce);
}
void os_owner_begin(struct os_owner *o)
{
    (void)o;
    assert(sunstone_deadline_register() == 1);
}
int os_owner_start(struct os_owner *o) { return o && o->task && os_service_open(OS_SERVICE_CE) >= 0; }
void os_owner_fault(struct os_owner *o, unsigned step, uint32_t detail)
{
    (void)step; (void)detail;
    atomic_store_explicit(&o->unserved, 1, memory_order_release);
}
void os_owner_closed(struct os_owner *o, int ok)
{
    atomic_store_explicit(&o->unserved, 1, memory_order_release);
    if (ok > 0) os_quiesce_complete(&o->quiesce);
    else (void)os_quiesce_fault(&o->quiesce, 0, 0, NULL);
}
void os_owner_notify_from_isr(const struct os_owner *o)
{
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(o->task, &woken);
    portYIELD_FROM_ISR(woken);
}
struct os_owner_call *os_owner_take(struct os_owner *o)
{
    taskENTER_CRITICAL();
    struct os_owner_call *c = o->head;
    if (c) { o->head = c->next; if (!o->head) o->tail = NULL; }
    taskEXIT_CRITICAL();
    return c;
}
unsigned os_owner_call_op(const struct os_owner_call *c) { return c->op; }
void *os_owner_call_arg(const struct os_owner_call *c) { return c->arg; }
void os_owner_finish(struct os_owner_call *c, int r)
{
    c->result = r;
    TaskHandle_t w = c->waiter;
    atomic_store_explicit(&c->done, 1, memory_order_release);
    xTaskNotifyGive(w);
}
struct os_owner_call *os_owner_next_until(struct os_owner *o, uint64_t until, int *stop)
{
    *stop = 0;
    if (os_quiesce_requested(&o->quiesce) && os_quiesce_result(&o->quiesce) == OS_QUIESCE_PENDING) {
        *stop = 1;
        return NULL;
    }
    struct os_owner_call *c = os_owner_take(o);
    if (c) return c;
    (void)sunstone_deadline_wait_until(until);
    if (os_quiesce_requested(&o->quiesce) && os_quiesce_result(&o->quiesce) == OS_QUIESCE_PENDING) {
        *stop = 1;
        return NULL;
    }
    return os_owner_take(o);
}
int os_owner_call_for(struct os_owner *o, unsigned op, void *arg, uint64_t extra_us)
{
    (void)extra_us;
    if (!o || !o->task) return -1;
    struct os_owner_call c = {.op = op, .arg = arg, .result = -1, .waiter = xTaskGetCurrentTaskHandle()};
    atomic_init(&c.done, 0);
    taskENTER_CRITICAL();
    if (atomic_load_explicit(&o->unserved, memory_order_relaxed)) { taskEXIT_CRITICAL(); return -1; }
    if (o->tail) o->tail->next = &c; else o->head = &c;
    o->tail = &c;
    taskEXIT_CRITICAL();
    xTaskNotifyGive(o->task);
    while (!atomic_load_explicit(&c.done, memory_order_acquire))
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    return c.result;
}
int os_owner_clock(uint64_t owner, a733_clock_mask_t shared, a733_clock_mask_t exclusive, struct a733_clock_token *t)
{
    const uint64_t limit = host_time_us() + OS_OWNER_LEASE_US;
    return a733_clock_acquire(&providers.shared.clocks, owner, shared, exclusive, limit, t) == A733_CLOCK_OK;
}
int os_owner_clock_release(struct a733_clock_token *t)
{
    if (!t->id) return 1;
    const uint64_t limit = host_time_us() + OS_OWNER_LEASE_US;
    if (a733_clock_release(&providers.shared.clocks, t, limit) != A733_CLOCK_OK) return 0;
    *t = (struct a733_clock_token){0};
    return 1;
}
uint64_t os_owner_now_us(void) { return host_time_us(); }
void os_owner_sleep_us(uint64_t us) { (void)sunstone_deadline_wait_until(host_time_us() + us); }

struct umem *os_large_umem(void) { return &fake_ledger; }
int umem_alloc(struct umem *u, const struct umem_request *req, struct umem_buf *out)
{
    (void)u; (void)req;
    assert(!umem_allocd);
    umem_allocd = 1;
    out->base = (uint64_t)(uintptr_t)dma_page;
    out->bytes = 4096;
    out->generation = 3;
    return UMEM_OK;
}
int umem_ready(const struct umem *u, const struct umem_buf *b) { (void)u; return b->generation == 3; }
int umem_handoff(struct umem *u, const struct umem_buf *b, enum umem_state from, enum umem_state to,
    const struct umem_range *r, unsigned n)
{
    (void)u; (void)b; (void)r; (void)n;
    if (from == UMEM_CPU && to == UMEM_DEVICE) { assert(!umem_dev); umem_dev = 1; return UMEM_OK; }
    if (from == UMEM_DEVICE && to == UMEM_CPU) { assert(umem_dev); umem_dev = 0; return UMEM_OK; }
    abort();
}
int umem_free(struct umem *u, const struct umem_buf *b)
{ (void)u; (void)b; assert(umem_allocd && !umem_dev); umem_allocd = 0; return UMEM_OK; }

int aarch64_device_translate(uintptr_t va, int write, struct aarch64_translation *out)
{
    (void)write;
    const uintptr_t dma_va = (uintptr_t)dma_page;
    if (va >= dma_va && va < dma_va + sizeof(dma_page)) {
        *out = (struct aarch64_translation){DMA_PA_BASE + (va - dma_va), A733_MAIR_NORMAL_WB, 3u};
        return 1;
    }
    *out = (struct aarch64_translation){va, A733_MAIR_DEVICE_NGNRNE, 2u};
    return 1;
}
int aarch64_device_cache(enum aarch64_cache_op op, uintptr_t va, size_t bytes)
{ (void)op; assert((va & 63u) == 0 && bytes && (bytes & 63u) == 0); return 1; }

/* --- Modeled CE + CCU + GIC hardware with scheduled async INTID 200 delivery ---------------------------------------- */
static uint32_t ccu_ac0, ccu_ac4, ccu_5e4 = 0x00040302u;
static uint32_t gic_isenabler, gic_ispendr, gic_isactiver;
static uint32_t ce_tsk0, ce_tsk1, ce_icr, ce_isr, ce_lpc;
enum { MODE_ASYNC, MODE_SPURIOUS_WAKE, MODE_FAST_POLL };
static unsigned hw_mode = MODE_ASYNC;
static uint32_t prng = 0x2468ace1u;

int gicv3_spi_rearm(const struct gicv3_spi *s) { (void)s; gic_isenabler |= CE_BIT200; return 1; }
int gicv3_spi_mask(const struct gicv3_spi *s) { (void)s; gic_isenabler &= ~CE_BIT200; return 1; }
/* The distributor's answer (drivers/gpu/gicv3_spi.c): -1 while enabled, 0 while a handler is active. */
int gicv3_spi_masked(const struct gicv3_spi *s)
{ (void)s; return gic_isenabler & CE_BIT200 ? -1 : gic_isactiver & CE_BIT200 ? 0 : 1; }

static uint32_t rd_le32(const uint8_t *p)
{ return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint64_t rd_le40(const uint8_t *p)
{ return (uint64_t)rd_le32(p) | ((uint64_t)p[4] << 32); }

static void complete_dma_buffer(uint32_t doorbell)
{
    const uint64_t pa = ((uint64_t)(ce_tsk1 & 0xffu) << 32) | ce_tsk0;
    assert(pa == DMA_PA_BASE);
    if (doorbell == A733_CE_TLR_HASH_RBG) {
        const uint32_t cmd = rd_le32(dma_page + 4);
        const uint64_t out_pa = rd_le40(dma_page + 29);
        const uint32_t out_n = rd_le32(dma_page + 40);
        uint8_t *out = dma_page + (out_pa - DMA_PA_BASE);
        for (uint32_t i = 0; i < out_n; ++i) {
            prng = prng * 1664525u + 1013904223u;
            out[i] = (uint8_t)((prng >> 24) ^ cmd);
        }
        out[0] |= 1u;
    } else if (doorbell == A733_CE_TLR_SYMM) {
        const uint64_t src_pa = rd_le40(dma_page + 36);
        const uint64_t dst_pa = rd_le40(dma_page + 41);
        const uint32_t n = rd_le32(dma_page + 32);
        const uint8_t *src = dma_page + (src_pa - DMA_PA_BASE);
        uint8_t *dst = dma_page + (dst_pa - DMA_PA_BASE);
        for (uint32_t i = 0; i < n; ++i) dst[i] = src[i] ^ 0x5au;
    }
}

/* A handler that another core took before the close masked the line, and that returns 300 us later. */
static unsigned handler_returns;
static void handler_return(void *arg) { (void)arg; gic_isactiver &= ~CE_BIT200; ++handler_returns; }

static void fire_irq(void *arg)
{
    (void)arg;
    ce_isr = 0x10u;
    if (gic_isenabler & CE_BIT200) os_ce_irq();
}
static void fire_spurious_notify(void *arg)
{
    (void)arg;
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(ce_owner.task, &woken);
    portYIELD_FROM_ISR(woken);
}

uint32_t os_owner_rd(uintptr_t a)
{
    static const uint32_t fab[3] = A733_BOARD_FABRIC;
    if (a == CE_RTC_XO) return 0x10000003u;
    if (a == CE_CCU) return 0xf8000000u | (95u << 8) | (95u << 16);
    if (a == CE_CCU + 0xa0u) return 0xfe000000u | (99u << 8) | (1u << 20) | (2u << 16) | (4u << 2);
    if (a == CE_CCU + 0xa8u || a == CE_CCU + 0xacu) return 0;
    if (a == CE_CCU + 0x500u) return fab[0];
    if (a == CE_CCU + 0x580u) return fab[1];
    if (a == CE_CCU + 0x588u) return fab[2];
    if (a == CE_CCU + 0x5e4u) return ccu_5e4;
    if (a == CE_CCU + 0xac0u) return ccu_ac0;
    if (a == CE_CCU + 0xac4u) return ccu_ac4;
    if (a == CE_CCU + 0x1908u) return 0x0fff0fffu;
    if (a == CE_CCU + 0x1988u) return 0x0fff0000u;
    if (a == CE_GIC + 0x118u) return gic_isenabler;
    if (a == CE_GIC + 0x218u) return gic_ispendr;
    if (a == CE_GIC + 0x318u) return gic_isactiver;
    if (a == CE_GIC + 0x4c8u) return A733_GIC_NS_VIEW(CE_IRQ_STORED_PRIORITY);
    if (a == CE_GIC + 0xc30u) return 0;
    if (a == CE_NS + A733_CE_REG_TSK0) return ce_tsk0;
    if (a == CE_NS + A733_CE_REG_TSK1) return ce_tsk1;
    if (a == CE_NS + A733_CE_REG_ICR) return ce_icr;
    if (a == CE_NS + A733_CE_REG_ISR) return ce_isr;
    if (a == CE_NS + A733_CE_REG_TLR) return 0;
    if (a == CE_NS + A733_CE_REG_ERR) return 0;
    if (a == CE_NS + A733_CE_REG_LPC) return ce_lpc;
    fprintf(stderr, "unexpected rd %#lx\n", (unsigned long)a);
    abort();
}

void os_owner_wr(uintptr_t a, uint32_t v)
{
    if (a == CE_GIC + 0x298u) { gic_ispendr &= ~v; return; }
    if (a == CE_NS + A733_CE_REG_TSK0) { ce_tsk0 = v; return; }
    if (a == CE_NS + A733_CE_REG_TSK1) { ce_tsk1 = v; return; }
    if (a == CE_NS + A733_CE_REG_ICR) { ce_icr = v; return; }
    if (a == CE_NS + A733_CE_REG_ISR) { ce_isr &= ~v; return; }
    if (a == CE_NS + A733_CE_REG_LPC) { ce_lpc = v; return; }
    if (a == CE_NS + A733_CE_REG_TLR) {
        complete_dma_buffer(v);
        if (hw_mode == MODE_FAST_POLL) {
            ce_isr = 0x10u; /* completes before wait_until with no IRQ yet */
        } else if (hw_mode == MODE_SPURIOUS_WAKE) {
            host_run_at(host_time_us() + 100, fire_spurious_notify, NULL);
            host_run_at(host_time_us() + 400, fire_irq, NULL);
        } else {
            host_run_at(host_time_us() + 200, fire_irq, NULL);
        }
        return;
    }
    fprintf(stderr, "unexpected wr %#lx\n", (unsigned long)a);
    abort();
}

int os_owner_update(uintptr_t a, uint32_t mask, uint32_t value)
{
    uint32_t *r = a == CE_CCU + 0xac0u ? &ccu_ac0 : a == CE_CCU + 0xac4u ? &ccu_ac4 :
                  a == CE_CCU + 0x5e4u ? &ccu_5e4 : NULL;
    assert(r != NULL);
    assert(!(gic_isactiver & CE_BIT200)); /* no clock or reset changes while a handler may still read the engine */
    *r = (*r & ~mask) | (value & mask);
    if (r == &ccu_ac4 && !(ccu_ac4 & 0x30000u)) ce_icr = ce_isr = ce_lpc = 0;
    return 1;
}

static void note_fault(uint32_t s, uint32_t v, const void *c) { (void)s; (void)v; (void)c; abort(); }

static void driver_task(void *unused)
{
    (void)unused;
    assert(a733_clock_leases_init(&providers.shared.clocks, clock_now, NULL, clock_holders, 8) == 1);
    assert(os_ce_start() == 1);

    /* 1. Async INTID 200 completion: entropy reservoir fills on real FreeRTOS tasks via async IRQs. */
    hw_mode = MODE_ASYNC;
    const uint64_t t0 = host_time_us();
    assert(os_ce_entropy_want(xTaskGetCurrentTaskHandle()) == 1);
    while (!os_ce_entropy_ready())
        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
    const uint64_t dt_fill = host_time_us() - t0;
    /* 4 blocks of 32 bytes * 200 us = 800 us (well under 50 ms task timeout!). */
    assert(dt_fill >= 800 && dt_fill < 5000);
    unsigned blocks = 0, irqs = 0, ww = 0, wdw = 0;
    os_ce_entropy_stats(&blocks, &irqs, &ww, &wdw);
    assert(blocks >= 4u && irqs >= 4u && ww >= 4u && wdw == 0u);

    uint8_t rnd[128];
    assert(os_ce_entropy_bytes(NULL, rnd, sizeof(rnd)) == 1);
    /* Drawing emptied the pool and notified ce_task; background refill restores readiness. */
    while (!os_ce_entropy_ready())
        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
    assert(os_ce_entropy_bytes(NULL, rnd, 64) == 1);

    /* 2. Real clock lease arbitration while CE is up: second exclusive CE fails BUSY, shared PERI0 succeeds. */
    struct a733_clock_token clash = {0}, shared_tok = {0};
    assert(a733_clock_acquire(&providers.shared.clocks, 999, A733_CLOCK_PERI0, A733_CLOCK_CE,
        host_time_us() + 1000, &clash) == A733_CLOCK_BUSY);
    assert(a733_clock_acquire(&providers.shared.clocks, 999, A733_CLOCK_PERI0, 0,
        host_time_us() + 1000, &shared_tok) == A733_CLOCK_OK);
    assert(a733_clock_release(&providers.shared.clocks, &shared_tok, host_time_us() + 1000) == A733_CLOCK_OK);

    /* Wait for background reservoir fill to reach 256 bytes so ce_task is idle before isolated timing tests. */
    while (pool_needs_refill()) vTaskDelay(1);

    /* 3. Spurious notification mid-task: ss_ce_hash still waits for the real INTID 200 at +400 us. */
    hw_mode = MODE_SPURIOUS_WAKE;
    uint8_t digest[32];
    const uint64_t t1 = host_time_us();
    assert(ss_ce_hash(SS_CE_SHA256, NULL, 0, "hello", 5, digest, 32) == 1);
    const uint64_t dt_spur = host_time_us() - t1;
    assert(dt_spur >= 400 && dt_spur < 5000);

    /* 4. Fast completion racing wait_until: CE_ISR already set -> completes with zero wait. */
    hw_mode = MODE_FAST_POLL;
    uint8_t key[16] = {1}, in[32] = {2}, out[32] = {0};
    const unsigned ww_before = ce.wait_wakes;
    assert(ss_ce_cipher(SS_CE_ECB, 0, key, 16, NULL, in, out, 32) == 1);
    assert(ce.wait_wakes == ww_before && out[0] == (2u ^ 0x5au));

    /* 5. Real OS quiesce: ce_task drains, retires INTID 200, gates clocks, releases lease & umem. */
    stop_req = 1;
    gic_isactiver |= CE_BIT200;
    host_run_at(host_time_us() + 300, handler_return, NULL);
    unsigned at = 0;
    while (os_quiesce_step_to(note_fault, OS_QUIESCE_DEVICES, &at) == OS_QUIESCE_PENDING)
        vTaskDelay(1);
    assert(os_quiesce_result(&ce_owner.quiesce) == OS_QUIESCE_DONE);
    assert(ccu_ac0 == 0 && ccu_ac4 == 0 && ccu_5e4 == 0x00040302u && !umem_allocd);
    assert((gic_isenabler & CE_BIT200) == 0 && handler_returns == 1 && !gic_isactiver);
    /* Post-quiesce: calls fail and exclusive CE clock lease is free again. */
    assert(ss_ce_hash(SS_CE_SHA256, NULL, 0, "x", 1, digest, 32) == -1);
    assert(a733_clock_acquire(&providers.shared.clocks, 999, A733_CLOCK_PERI0, A733_CLOCK_CE,
        host_time_us() + 1000, &clash) == A733_CLOCK_OK);
    assert(a733_clock_release(&providers.shared.clocks, &clash, host_time_us() + 1000) == A733_CLOCK_OK);

    puts("PASS CE IRQ and real-FreeRTOS owner: async INTID 200 wakes, spurious wake, fast completion, clock lease arbitration and quiesce");
}

int main(void)
{
    host_timer_handler(sunstone_deadline_irq);
    host_rtos_run(driver_task, NULL, 3, 2000000);
    return 0;
}
