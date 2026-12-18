/* Verify that GPADC (apps/os/adc.c) can open after the thermal service (apps/os/thermal.c)
 * configures GPADC0_24M from off, using the real a733_clock_leases registry and shared MMIO state.
 * Also checks warm-boot adoption (GPADC0_24M already on), 26 MHz DCXO (mux 0), and fault containment
 * before vs after a733_clock_publish_stable. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "host_rtos.h"
#include "sunstone_adc.h"
#include "../apps/os/thermal.c"

struct board_application board;
struct board_provider providers;
static struct a733_clock_holder clock_holders[8];
static struct os_thermal_reading ring_rows[16];

/* Shared modeled register bank for CCU, RTC XO_CTRL0, SID, THS, and GPADC0. */
static struct {
    uint32_t xo, pll_ref, apb1, gpadc24m, gpadc_bgr, ths_bgr;
    uint32_t sid[3];
    uint32_t ths[0x35];
    uint32_t adc_sr, adc_ctrl, adc_cs, adc_intc, adc_ints, adc_data[SS_ADC_CHANNELS];
    int adc_gic;
    unsigned gpadc24m_writes, ccu_lock_updates, ths_writes_without_lock;
} hw;

static int clock_now(void *v, uint64_t *out) { (void)v; *out = host_time_us(); return 1; }
int a733_counter_clock_now(void *v, uint64_t *out) { return clock_now(v, out); }
int board_live(void *v) { (void)v; return 1; }
uint32_t board_live_refusal(void) { return 0; }
int os_stop_requested(void) { return 0; }
int os_stop_critical(uint32_t s, uint32_t v, const void *c) { (void)s; (void)v; (void)c; return 0; }
unsigned os_application_activity_generation(void) { return 1; }
void os_application_wake_main(void) {}
int os_cpu_clock_step(const struct a733_thermal_policy *p) { (void)p; return 1; }
int os_cpu_clock_busy(void) { return 0; }
int os_cpu_admit(void) { return 1; }
int os_cpu_quiesce_register(void) { return 1; }
void os_npu_thermal(int a, int s, uint64_t u, uint64_t n, enum os_npu_stop_issuer i)
{ (void)a; (void)s; (void)u; (void)n; (void)i; }
void board_fail_at(uint32_t s, uint32_t v, const void *c) { (void)s; (void)v; (void)c; abort(); }
int gicv3_spi_mask(const struct gicv3_spi *irq) { (void)irq; return 1; }
int gicv3_spi_rearm(const struct gicv3_spi *irq) { (void)irq; return 1; }
int os_adc_start(void);
void os_adc_irq(void);
int aarch64_device_translate(uintptr_t a, int w, struct aarch64_translation *t)
{
    (void)w;
    *t = (struct aarch64_translation){.physical = a, .attributes = A733_MAIR_DEVICE_NGNRNE,
        .shareability = 2};
    return 1;
}
static struct os_boot boot_rec = {.epoch = 1, .generation = 1};
const struct os_boot *os_boot(void) { return &boot_rec; }
void *os_owner_memory_below(uint64_t b, uint64_t a, unsigned at, uint64_t l)
{ (void)b; (void)a; (void)at; (void)l; return ring_rows; }
void *os_guarded_task_stack(uint32_t words)
{ (void)words; static StackType_t stk[2048]; return stk; }
TaskHandle_t os_task_create_static_affinity_set(const void *sp, TaskFunction_t entry, const char *name,
    uint32_t words, void *arg, UBaseType_t prio, StackType_t *stk, StaticTask_t *tcb, UBaseType_t aff)
{ (void)sp; (void)entry; (void)name; (void)words; (void)arg; (void)prio; (void)stk; (void)aff; return tcb; }

/* Device-owner helpers shared by apps/os/thermal.c and apps/os/adc.c. */
uint32_t os_owner_rd(uintptr_t a)
{
    if (a == THS_XO) return hw.xo;
    if (a == THS_CCU) return hw.pll_ref;
    if (a == THS_CCU + 0x518) return hw.apb1;
    if (a == THS_CCU + 0xfc0) return hw.gpadc24m;
    if (a == THS_CCU + 0xfc4) return hw.gpadc_bgr;
    if (a == THS_CCU + 0xfe4) return hw.ths_bgr;
    if (a >= THS_SID && a < THS_SID + 12) return hw.sid[(a - THS_SID) / 4];
    if (a >= THS_BASE && a <= THS_BASE + 0xd0) return hw.ths[(a - THS_BASE) / 4];
    if (a == UINT32_C(0x02521000)) return hw.adc_sr;
    if (a == UINT32_C(0x02521004)) return hw.adc_ctrl;
    if (a == UINT32_C(0x02521008)) return hw.adc_cs;
    if (a == UINT32_C(0x02521028)) return hw.adc_intc;
    if (a == UINT32_C(0x02521038)) return hw.adc_ints;
    if (a >= UINT32_C(0x02521080) && a < UINT32_C(0x02521080) + 4 * SS_ADC_CHANNELS)
        return hw.adc_data[(a - UINT32_C(0x02521080)) / 4];
    fprintf(stderr, "unexpected read %#lx\n", (unsigned long)a);
    abort();
}
void os_owner_wr(uintptr_t a, uint32_t v)
{
    if (a >= THS_BASE && a <= THS_BASE + 0xd0) {
        const unsigned idx = (unsigned)((a - THS_BASE) / 4);
        /* THS status registers +0x20..+0x2c are W1C. */
        if (idx >= 8 && idx <= 11) hw.ths[idx] &= ~v;
        else hw.ths[idx] = v;
        ++hw.ths_writes_without_lock;
        return;
    }
    if (a == UINT32_C(0x02521000)) { hw.adc_sr = v; return; }
    if (a == UINT32_C(0x02521004)) { hw.adc_ctrl = v; return; }
    if (a == UINT32_C(0x02521008)) { hw.adc_cs = v; return; }
    if (a == UINT32_C(0x02521028)) { hw.adc_intc = v; return; }
    if (a == UINT32_C(0x02521038)) { hw.adc_ints &= ~v; return; }
    fprintf(stderr, "unexpected direct write %#lx\n", (unsigned long)a);
    abort();
}
int os_owner_update(uintptr_t a, uint32_t mask, uint32_t value)
{
    ++hw.ccu_lock_updates;
    if (a == THS_CCU + 0xfc0) {
        ++hw.gpadc24m_writes;
        hw.gpadc24m = (hw.gpadc24m & ~mask) | (value & mask);
        return 1;
    }
    if (a == THS_CCU + 0xfc4) {
        hw.gpadc_bgr = (hw.gpadc_bgr & ~mask) | (value & mask);
        if (!(hw.gpadc_bgr & (UINT32_C(1) << 16))) {
            hw.adc_sr = UINT32_C(0x01df002f); hw.adc_ctrl = UINT32_C(0x00800000);
            hw.adc_cs = hw.adc_intc = hw.adc_ints = 0;
            memset(hw.adc_data, 0, sizeof(hw.adc_data));
        }
        return 1;
    }
    if (a == THS_CCU + 0xfe4) {
        hw.ths_bgr = (hw.ths_bgr & ~mask) | (value & mask);
        return 1;
    }
    fprintf(stderr, "unexpected update %#lx\n", (unsigned long)a);
    abort();
}
uint64_t os_owner_now_us(void) { return host_time_us(); }
void os_owner_sleep_us(uint64_t us) { host_advance_us(us); }
int os_owner_wait(int (*ready)(void *), void *ctx, uint64_t until)
{
    if (!ready(ctx) && (hw.adc_ctrl & (UINT32_C(1) << 16)) && hw.adc_gic) {
        host_advance_us(40);
        for (unsigned n = 0; n < SS_ADC_CHANNELS; ++n)
            if (hw.adc_cs & (1u << n)) { hw.adc_data[n] = 200u + n; hw.adc_ints |= 1u << n; }
        if (hw.adc_ints & hw.adc_intc) os_adc_irq();
    }
    if (ready(ctx)) return 1;
    host_reset_time_us(until);
    return 0;
}
void os_owner_notify_from_isr(const struct os_owner *o) { (void)o; }
int os_owner_clock(uint64_t owner_id, a733_clock_mask_t shared, a733_clock_mask_t exclusive,
    struct a733_clock_token *token)
{
    /* Exercise the real clock lease registry: do not hide a busy GPADC24M lease behind an infinite retry. */
    return a733_clock_acquire(&providers.shared.clocks, owner_id, shared, exclusive,
        host_time_us() + OS_OWNER_LEASE_US, token) == A733_CLOCK_OK;
}
int os_owner_clock_release(struct a733_clock_token *token)
{
    if (!token->id) return 1;
    if (a733_clock_release(&providers.shared.clocks, token, host_time_us() + OS_OWNER_LEASE_US) != A733_CLOCK_OK)
        return 0;
    *token = (struct a733_clock_token){0};
    return 1;
}
uint32_t os_owner_apb1_hz(a733_clock_mask_t *shared)
{
    *shared = A733_CLOCK_FABRIC | A733_CLOCK_OSC | A733_CLOCK_REF;
    return hw.apb1 == 0 ? 24000000u : 0;
}
int os_owner_gic_enable(const struct gicv3_spi *g) { assert(g->intid == 70); hw.adc_gic = 1; return 1; }
int os_owner_gic_disable(const struct gicv3_spi *g) { assert(g->intid == 70); hw.adc_gic = 0; return 1; }

/* Inline device-owner dispatch for apps/os/adc.c (device-owner.c queue is tested separately). */
static struct os_owner *adc_owner;
static int (*adc_dispatch_fn)(unsigned, void *);
int os_owner_register(struct os_owner *o, enum os_quiesce_owner who, enum os_service svc)
{ (void)who; (void)svc; adc_owner = o; return 1; }
int os_owner_start(struct os_owner *o) { return o && o->task && !os_quiesce_recorded(&o->quiesce); }
int os_owner_call(struct os_owner *o, unsigned op, void *arg)
{ (void)o; assert(adc_dispatch_fn); return adc_dispatch_fn(op, arg); }
int os_owner_open(struct os_owner *o, unsigned op, void *arg)
{ return os_owner_start(o) ? os_owner_call(o, op, arg) : -1; }
void os_owner_fault(struct os_owner *o, unsigned step, uint32_t detail)
{ (void)step; (void)detail; atomic_store(&o->quiesce.fault_state, 1); }
void os_owner_begin(struct os_owner *o) { (void)o; }
struct os_owner_call *os_owner_next(struct os_owner *o) { (void)o; abort(); }
unsigned os_owner_call_op(const struct os_owner_call *c) { (void)c; abort(); }
void *os_owner_call_arg(const struct os_owner_call *c) { (void)c; abort(); }
void os_owner_finish(struct os_owner_call *c, int r) { (void)c; (void)r; abort(); }
void os_owner_closed(struct os_owner *o, int r) { (void)o; (void)r; abort(); }

/* adc.c dispatches through its static dispatch(), exposed here via a tiny helper in a second unit. */
int test_adc_call(unsigned op, void *arg);
static int adc_bridge(unsigned op, void *arg) { return test_adc_call(op, arg); }

static void reset_board(uint32_t xo, uint32_t pll_ref, uint32_t gpadc24m)
{
    memset(&hw, 0, sizeof(hw));
    memset(&thermal, 0, sizeof(thermal));
    memset(&readings, 0, sizeof(readings));
    memset(&window, 0, sizeof(window));
    memset(&providers, 0, sizeof(providers));
    memset(&board, 0, sizeof(board));
    memset(clock_holders, 0, sizeof(clock_holders));
    atomic_store_explicit(&thermal_quiesce.fault_state, 0, memory_order_relaxed);
    thermal_quiesce.visited = 0;
    host_reset_time_us(1000000);
    assert(a733_clock_leases_init(&providers.shared.clocks, clock_now, NULL,
        A733_CLOCK_HOLDERS(clock_holders)) == 1);
    readings.rows = ring_rows;
    readings.capacity = 16;
    hw.xo = xo;
    hw.pll_ref = pll_ref;
    hw.apb1 = 0;
    hw.gpadc24m = gpadc24m;
    hw.sid[0] = UINT32_C(0x739730fa);
    hw.sid[1] = UINT32_C(0x39739739);
    hw.sid[2] = UINT32_C(0x00000297);
    hw.adc_sr = UINT32_C(0x01df002f);
    hw.adc_ctrl = UINT32_C(0x00800000);
}

static void run_scenarios(void *unused)
{
    (void)unused;
    adc_dispatch_fn = adc_bridge;
    assert(os_adc_start() == 1);

    /* Case 1: boot0 left GPADC0_24M OFF (0) on a 24 MHz crystal.
     * Thermal acquires GPADC24M exclusively, configures 0x81000000 (direct DCXO), and publishes it shared.
     * On the old code, ss_adc_open failed twice: A733_CLOCK_BUSY and rejecting 0x81000000. */
    reset_board(UINT32_C(0x10000002), UINT32_C(0xf8505000), 0);
    assert(construct() == 1);
    thermal.handle = xTaskGetCurrentTaskHandle();
    assert(thermal.configure_adc_clock == 1);
    assert((thermal.token.exclusive & A733_CLOCK_GPADC24M) != 0);
    /* Before thermal finishes startup, GPADC24M is still exclusive so ADC cannot steal it mid-config. */
    assert(ss_adc_open(0xf, 10000) == -1);
    /* First owner step runs ths_start(): configures CCU+0xfc0 = 0x81000000 and downgrades GPADC24M to shared. */
    assert(step() == 1 && thermal.active == 1);
    assert(hw.gpadc24m == UINT32_C(0x81000000));
    assert((thermal.token.exclusive & A733_CLOCK_GPADC24M) == 0);
    assert((thermal.token.shared & A733_CLOCK_GPADC24M) != 0);
    assert(hw.ths_writes_without_lock > 0);
    /* Now ADC opens, reads all four channels, and closes cleanly over the shared 0x81000000 clock. */
    assert(ss_adc_open(0xf, 10000) == 1);
    uint16_t code[SS_ADC_CHANNELS] = {0};
    assert(ss_adc_read(0xf, code) == 1 && code[0] == 200 && code[3] == 203);
    /* A thermal read runs lock-free (zero CCU updates). */
    const unsigned ccu_before_read = hw.ccu_lock_updates;
    hw.ths[0x20 / 4] = THS_MASK;
    for (unsigned i = 0; i < 5; ++i) hw.ths[(0xc0 / 4) + i] = 2177;
    assert(step() == 1 && hw.ccu_lock_updates == ccu_before_read);
    /* Thermal fault AFTER publish_stable must NOT gate off shared GPADC0_24M while ADC is open. */
    hw.ths[0x04 / 4] = 0; /* unexpected THS disable triggers runtime fault */
    host_advance_us(25000);
    assert(step() == -1 && thermal.hw_fault == 1 && thermal.contained == 1);
    assert(hw.ths_bgr == 0);
    assert(hw.gpadc24m == UINT32_C(0x81000000)); /* still enabled for ADC */
    assert(a733_clock_rise(&providers.shared.clocks) == A733_CLOCK_REFUSE_NO_TEMPERATURE);
    assert(ss_adc_read(0xf, code) == 1 && ss_adc_close() == 1);

    /* Case 2: boot0 left GPADC0_24M OFF (0) on a 26 MHz crystal (XO_CTRL0 bits 15:14 == 2).
     * Thermal configures 0x80000000 (normalized SYS_CLK24M, mux 0) and publishes shared; ADC opens. */
    /* PLL_REF: N = 96 (0x5f), M = 104 (0x67): 26 MHz * 96 == 24 MHz * 104. */
    reset_board(UINT32_C(0x10008002), UINT32_C(0xf8675f00), 0);
    assert(construct() == 1);
    thermal.handle = xTaskGetCurrentTaskHandle();
    assert(step() == 1 && thermal.active == 1);
    assert(hw.gpadc24m == UINT32_C(0x80000000));
    assert((thermal.token.exclusive & A733_CLOCK_GPADC24M) == 0);
    assert(ss_adc_open(1, 0) == 1 && ss_adc_close() == 1);

    /* Case 3: boot0 left GPADC0_24M already ON (both 0x80000000 and 0x81000000 on 24 MHz crystal).
     * Thermal adopts it shared without writing CCU+0xfc0; ADC opens cleanly. */
    for (unsigned i = 0; i < 2; ++i) {
        const uint32_t preset = i == 0 ? UINT32_C(0x80000000) : UINT32_C(0x81000000);
        reset_board(UINT32_C(0x10000002), UINT32_C(0xf8505000), preset);
        assert(construct() == 1 && thermal.configure_adc_clock == 0);
        thermal.handle = xTaskGetCurrentTaskHandle();
        assert(step() == 1 && thermal.active == 1 && hw.gpadc24m_writes == 0);
        assert(ss_adc_open(1, 0) == 1 && ss_adc_close() == 1);
    }

    /* Case 4: thermal startup fails BEFORE publish_stable (inherited THS enabled with GPADC0_24M cold).
     * Because GPADC24M is still exclusive, ths_contain() closes BOTH THS BGR and GPADC0_24M bit 31,
     * retains the THS token (setting no_temperature), and leaves clocks.failed clear. */
    reset_board(UINT32_C(0x10000002), UINT32_C(0xf8505000), 0);
    hw.ths[0x04 / 4] = 1; /* inherited enabled sensor */
    assert(construct() == 1);
    thermal.handle = xTaskGetCurrentTaskHandle();
    assert(step() == -1 && thermal.hw_fault == 1 && thermal.contained == 1 && thermal.fault_order > 0);
    assert(hw.ths_bgr == 0 && !(hw.gpadc24m & THS_BIT(31)));
    assert(!atomic_load(&providers.shared.clocks.failed));
    assert(a733_clock_rise(&providers.shared.clocks) == A733_CLOCK_REFUSE_NO_TEMPERATURE);

    puts("PASS thermal-adc-clock: cold 24MHz/26MHz share, warm adoption, lock-free reads, containment");
}

int main(void)
{
    assert(os_quiesce_register(&thermal_quiesce) == 1);
    host_rtos_run(run_scenarios, NULL, 2, 1000000);
    return 0;
}
