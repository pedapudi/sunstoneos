#include "probe.h"
#include "a733_clock_reference.h"
#include "a733_deinterlace.h"
#include "a733_i2c.h"
#include "a733_iommu_owner.h"
#include "a733_memory_uncached.h"
#include "a733_mmio.h"
#include "boot.h"
#include "device_memory_pool.h"
#include "gicv3_spi.h"
#include "sunstone_probe.h"
#include "FreeRTOS.h"
#include "task.h"
#include "platform.h"
#include <stdatomic.h>
#include <string.h>

#define CCU UINT32_C(0x02002000)
#define DI_CLK (CCU + 0xa20u)
#define DI_BGR (CCU + 0xa24u)
#define DI_START (A733_DEINTERLACE_BASE + 0x10u)
#define DI_IRQ (A733_DEINTERLACE_BASE + 0x14u)
#define DI_STATUS (A733_DEINTERLACE_BASE + 0x18u)
#define DI_FINISH 1u
#define DI_BUSY (1u << 8)
#define CCU_MODULE_ENABLE (1u << 31)
#define CCU_DEASSERT (1u << 16)
#define CCU_BUS_ENABLE 1u
#define DI_MASTER 9u
#define DI_MASTER_MASK (1u << DI_MASTER)
#define IOMMU0_GATE (CCU + 0x58cu)
#define IOMMU1_GATE (CCU + 0x5b4u)
#define IOMMU_GATE 0x10007u
#define DCDC2_800MV 30u
#define PAGE DEVICE_MEMORY_PAGE
#define FRAME A733_DEINTERLACE_FRAME_BYTES
#define MAPPED ((FRAME + PAGE - 1u) & ~(PAGE - 1u))
#define GUARDED (MAPPED + 2u * PAGE)
#define GUARD_VALUE UINT64_C(0xa5a5a5a5a5a5a5a5)

/* Normal startup clears .bss, while this input is supplied by the runner. */
__attribute__((section(".monitor_state"), aligned(64))) uint8_t sunstone_probe_input[FRAME];
_Alignas(64) struct di_probe_report sunstone_probe_payload;
SUNSTONE_PROBE_IMAGE((uintptr_t)&sunstone_probe_payload, sizeof(sunstone_probe_payload),
                     (uintptr_t)&sunstone_probe_input, sizeof(sunstone_probe_input),
                     A733_DEINTERLACE_SESSION_SECONDS);

static struct a733_deinterlace_plan plan;
static struct a733_iommu_owner iommu;
static struct device_memory_pool *pool;
static struct device_memory_lease buffer[2], tables[3]; /* Directory and one leaf per IOVA window. */
static struct device_memory_extent image[2], table[3];
static struct a733_iommu_span span[2];
static uint32_t saved_clk, saved_bgr;
static const uint32_t saved_offsets[] = {
    /* Only the configurations the shared owner's first attach changes. */
    0x1c, 0x20, 0x2c, 0x40, 0x60, 0x80, 0x404, 0x430,
    0x1001c, 0x10020, 0x1002c, 0x10040, 0x10060, 0x10080, 0x10a04, 0x10a30,
};
static uint32_t saved_iommu[sizeof(saved_offsets) / sizeof(saved_offsets[0])];
static TaskHandle_t owner;
static StaticTask_t task_buffer;
static StackType_t stack[2048];
static atomic_uint armed, irq_seen;
static unsigned hardware_owned, retired;
static const struct gicv3_spi spi = {GICD_BASE, DI_PROBE_INTID};
static const volatile struct sunstone_probe_session *const session =
    (const void *)(uintptr_t)SUNSTONE_PROBE_SESSION_ADDRESS;
#define OUT (&sunstone_probe_payload)

static uint32_t rd(uintptr_t a) { return a733_mmio_read32_dsb_sy_both(a); }
static void wr(uintptr_t a, uint32_t value) { a733_mmio_write32_dsb_sy_both(a, value); }

static void expect_word(uintptr_t address, uint32_t value, unsigned site)
{
    const uint32_t observed = rd(address);
    if (observed != value) sunstone_probe_fail(site, ((uint64_t)address << 32) | observed);
}

static void set_word(uintptr_t address, uint32_t value, unsigned site)
{
    wr(address, value);
    expect_word(address, value, site);
}

static void set_bits(uintptr_t address, uint32_t mask, uint32_t value, unsigned site)
{
    set_word(address, (rd(address) & ~mask) | value, site);
}

static int inherited_clocks(void)
{
    /* No PPU MMIO until its R_CCU clock has been checked. The DE_SYS parent
     * and its shared reset remain in the booted state for this diagnostic. */
    if (!(rd(0x070101acu) & 1u) || (rd(0x07061000u) & 15u) != 8u ||
        (rd(0x07061008u) & 15u) != 8u || !(rd(CCU + 0xa74u) & CCU_DEASSERT) ||
        !(rd(CCU + 0x5c0u) & (1u << 5)) || !(rd(CCU + 0x5e0u) & (1u << 11)))
        return 0;
    if ((rd(IOMMU0_GATE) & IOMMU_GATE) != IOMMU_GATE ||
        (rd(IOMMU1_GATE) & IOMMU_GATE) != IOMMU_GATE ||
        !a733_clock_ref24_valid(rd(0x07090160u), rd(CCU))) return 0;
    if (!a733_clock_peri0_valid(rd(CCU + 0xa0u)) ||
        (rd(CCU + 0xa8u) & 0x80000000u) || (rd(CCU + 0xacu) & 0x8e000000u) ||
        (rd(CCU + 0x1908u) & 0x0a000a00u) != 0x0a000a00u ||
        (rd(CCU + 0x1988u) & 0x0a000000u) != 0x0a000000u) return 0;
    /* All other media masters stay clocked off through the ownership window.
     * USB remains on its standard bypass path while the image uses FEL only. */
    static const uint32_t other_modules[] = {0x1840, 0x1860, 0xa80, 0xa88, 0xa00, 0xa40, 0xa60};
    for (size_t i = 0; i < sizeof(other_modules) / sizeof(other_modules[0]); ++i)
        if (rd(CCU + other_modules[i]) & CCU_MODULE_ENABLE) return 0;
    saved_clk = rd(DI_CLK);
    saved_bgr = rd(DI_BGR);
    return !(saved_clk & CCU_MODULE_ENABLE) && !(saved_bgr & (CCU_DEASSERT | CCU_BUS_ENABLE));
}

static int inherited_supply(void)
{
    struct a733_i2c bus;
    if (a733_i2c_open(&bus) != I2C_OK) return 0;
    uint8_t page, chip, version, enable, selector;
    const int verified = a733_i2c_read8(&bus, 0x36, 0xff, &page) == I2C_OK && page == 0 &&
        a733_i2c_read8(&bus, 0x36, 0x0e, &chip) == I2C_OK && chip == 3 &&
        a733_i2c_read8(&bus, 0x36, 0x0f, &version) == I2C_OK && version == 0 &&
        a733_i2c_read8(&bus, 0x36, 0x10, &enable) == I2C_OK && (enable & 2u) &&
        a733_i2c_read8(&bus, 0x36, 0x13, &selector) == I2C_OK && (selector & 127u) == DCDC2_800MV &&
        a733_i2c_read8(&bus, 0x36, 0xff, &page) == I2C_OK && page == 0;
    if (!bus.opened) sunstone_probe_fail(DI_PROBE_SUPPLY, bus.last_status);
    a733_i2c_close(&bus);
    return verified;
}

static int iommu_now(void *unused, uint64_t *us)
{
    (void)unused;
    const uint64_t now = counter();
    *us = now / (COUNTER_HZ / 1000000u);
    return now < sunstone_probe_deadline ? 1 : -1;
}

static int iommu_read(void *unused, uint32_t offset, uint32_t *value)
{
    (void)unused;
    if (offset >= 2 * A733_IOMMU_BANK_BYTES || (offset & 3u)) return -1;
    *value = rd(A733_IOMMU_BASE + offset);
    return 1;
}

static int iommu_write(void *unused, uint32_t offset, uint32_t value)
{
    (void)unused;
    if (offset >= 2 * A733_IOMMU_BANK_BYTES || (offset & 3u)) return -1;
    wr(A733_IOMMU_BASE + offset, value);
    return 1;
}

static int iommu_clock(void *unused, int take)
{
    (void)take;
    (void)unused;
    /* The probe borrows the inherited open gates without changing them. */
    return (rd(IOMMU0_GATE) & IOMMU_GATE) == IOMMU_GATE &&
           (rd(IOMMU1_GATE) & IOMMU_GATE) == IOMMU_GATE ? 1 : -1;
}

static int iommu_publish(void *unused)
{
    (void)unused;
    __asm__ volatile("dsb sy" ::: "memory");
    return 1;
}

static int iommu_table(void *unused, size_t bytes, size_t align, uint32_t **cpu, uint64_t *physical)
{
    (void)unused;
    for (size_t i = 0; i < sizeof(tables) / sizeof(tables[0]); ++i) {
        if (tables[i].pool) continue;
        if (!device_memory_acquire_aligned(pool, session->lease, bytes, align, &tables[i], &table[i])) return -1;
        *cpu = (void *)table[i].cpu;
        *physical = table[i].physical;
        return 1;
    }
    return -1;
}

static void iommu_release(void *unused, uint32_t *cpu, uint64_t physical, size_t bytes)
{
    (void)unused;
    for (size_t i = 0; i < sizeof(tables) / sizeof(tables[0]); ++i) {
        if (table[i].cpu != (uintptr_t)cpu || table[i].physical != physical || table[i].bytes != bytes) continue;
        if (!device_memory_release(pool, tables[i])) break;
        tables[i] = (struct device_memory_lease){0};
        return;
    }
    sunstone_probe_fail(DI_PROBE_POOL, physical);
}

static void prepare_memory(void)
{
    pool = a733_memory_uncached_init();
    if (!pool) sunstone_probe_fail(DI_PROBE_POOL, 0);
    for (unsigned i = 0; i < 2; ++i) {
        if (!device_memory_acquire(pool, session->lease, GUARDED, &buffer[i], &image[i]))
            sunstone_probe_fail(DI_PROBE_POOL, i + 1u);
        memset((void *)image[i].cpu, 0xa5, GUARDED);
        span[i] = (struct a733_iommu_span){i ? A733_DEINTERLACE_OUTPUT_IOVA : A733_DEINTERLACE_SOURCE_IOVA,
             image[i].physical + PAGE, MAPPED, i ? A733_IOMMU_READ | A733_IOMMU_WRITE : A733_IOMMU_READ};
    }
    memcpy((void *)(image[0].cpu + PAGE), sunstone_probe_input, FRAME);
    memset((void *)(image[1].cpu + PAGE), 0, FRAME);
    __asm__ volatile("dsb sy" ::: "memory");
}

static void attach(void)
{
    for (size_t i = 0; i < sizeof(saved_offsets) / sizeof(saved_offsets[0]); ++i)
        saved_iommu[i] = rd(A733_IOMMU_BASE + saved_offsets[i]);
    static const struct a733_iommu_owner_ops ops = {
        iommu_now, iommu_read, iommu_write, iommu_table, iommu_release, iommu_publish, iommu_clock
    };
    if (a733_iommu_owner_init(&iommu, &ops, NULL) != 1 ||
        a733_iommu_owner_attach(&iommu, DI_MASTER_MASK, span, 2) != 1)
        sunstone_probe_fail(DI_PROBE_IOMMU, (uint64_t)(iommu.fault_step | iommu.refused_word << 8) << 32 | iommu.fault_word);
}

static int guard(uintptr_t address, size_t bytes)
{
    const volatile uint64_t *word = (const void *)address;
    for (size_t i = 0; i < bytes / sizeof(*word); ++i)
        if (word[i] != GUARD_VALUE) return 0;
    return 1;
}

static int guard_clean(void)
{
    for (unsigned i = 0; i < 2; ++i)
        if (!guard(image[i].cpu, PAGE) || !guard(image[i].cpu + PAGE + FRAME, PAGE + MAPPED - FRAME))
            return 0;
    return 1;
}

void di_probe_interrupt(void)
{
    const uint64_t arrived = counter();
    if (!gicv3_spi_mask(&spi) || !atomic_load_explicit(&armed, memory_order_acquire))
        sunstone_probe_fail(DI_PROBE_IRQ, 0);
    const uint32_t status = rd(DI_STATUS);
    if ((status & (DI_FINISH | DI_BUSY)) != DI_FINISH) sunstone_probe_fail(DI_PROBE_IRQ, status);
    wr(DI_STATUS, DI_FINISH); /* DI301 status bit 0 is write-one-to-clear. */
    OUT->finish_status = status;
    OUT->irq_ticks = arrived;
    ++OUT->irq_count;
    atomic_store_explicit(&irq_seen, 1, memory_order_release);
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(owner, &woken);
    portYIELD_FROM_ISR(woken);
}

static void launch(void)
{
    const struct a733_deinterlace_session geometry = {
        .width = 640, .height = 480, .y_stride = 640, .uv_stride = 640,
        .format = A733_DEINTERLACE_FORMAT_NV12, .mode = A733_DEINTERLACE_WEAVE, .top_field_first = 1,
    };
    OUT->program_ticks = counter();
    if (!a733_deinterlace_commands(&plan, &geometry)) sunstone_probe_fail(DI_PROBE_PROGRAM, 0);
    const uint32_t entry = rd(DI_STATUS);
    if ((entry & DI_BUSY) || rd(DI_START) || (rd(DI_IRQ) & DI_FINISH))
        sunstone_probe_fail(DI_PROBE_PROGRAM, entry);
    wr(DI_STATUS, DI_FINISH);
    if (rd(DI_STATUS) & (DI_FINISH | DI_BUSY)) sunstone_probe_fail(DI_PROBE_PROGRAM, rd(DI_STATUS));
    size_t count;
    const struct a733_deinterlace_word *words = a733_deinterlace_words(&count);
    if (!words || count < A733_DEINTERLACE_WEAVE_WORDS) sunstone_probe_fail(DI_PROBE_PROGRAM, count);
    for (size_t i = 0; i < A733_DEINTERLACE_WEAVE_WORDS; ++i) {
        const unsigned off = words[i].offset;
        set_bits(A733_DEINTERLACE_BASE + off, words[i].mask, plan.words[off / 4] & words[i].mask, DI_PROBE_PROGRAM);
    }
    /* The common probe SMC also arms a two-second secure compare. That exact
     * hardware deadline and the watchdog stay independent of this blocked task. */
    sunstone_probe_progress();
    taskENTER_CRITICAL();
    if (gicv3_spi_rearm(&spi) != 1) sunstone_probe_fail(DI_PROBE_IRQ, 1);
    set_bits(DI_IRQ, DI_FINISH, DI_FINISH, DI_PROBE_IRQ);
    atomic_store_explicit(&armed, 1, memory_order_release);
    OUT->arm_ticks = counter();
    wr(DI_START, 1);
    taskEXIT_CRITICAL();
    /* Check before blocking, since a completed frame can interrupt START. */
    while (!atomic_load_explicit(&irq_seen, memory_order_acquire))
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    atomic_store_explicit(&armed, 0, memory_order_release);
}

static void mark_buffers(enum device_memory_state state)
{
    for (unsigned i = 0; i < 2; ++i) {
        struct device_memory_allocation *allocation = device_memory_lookup(pool, buffer[i]);
        if (!allocation) sunstone_probe_fail(DI_PROBE_POOL, i);
        allocation->state = state;
    }
}

static void drain(void)
{
    set_bits(DI_IRQ, DI_FINISH, 0, DI_PROBE_DRAIN);
    const uint64_t limit = counter() + COUNTER_HZ / 10;
    int masked;
    do {
        masked = gicv3_spi_masked(&spi);
        if (counter() >= limit) sunstone_probe_fail(DI_PROBE_DRAIN, 0);
    } while (masked == 0);
    if (masked != 1 || rd(DI_START) || (rd(DI_STATUS) & (DI_FINISH | DI_BUSY)))
        sunstone_probe_fail(DI_PROBE_DRAIN, rd(DI_STATUS));
    if (a733_iommu_owner_scan(&iommu, DI_MASTER) != 1)
        sunstone_probe_fail(DI_PROBE_IOMMU, iommu.faulted);
    /* The source gives its client the finished buffers after IRQ acknowledgment
     * (di_driver.c:894–920, di_client.c:646,674). Recheck idle and the mapping
     * before taking CPU ownership of both buffers. */
    mark_buffers(DEVICE_MEMORY_CPU);
    OUT->guards_ok = guard_clean();
    if (!OUT->guards_ok) sunstone_probe_fail(DI_PROBE_DRAIN, 0);
    memcpy(OUT->frame, (const void *)(image[1].cpu + PAGE), FRAME);
    OUT->copied_ticks = counter();
    if (memcmp((const void *)(image[0].cpu + PAGE), sunstone_probe_input, FRAME))
        sunstone_probe_fail(DI_PROBE_DRAIN, 1);
    if (a733_iommu_owner_detach(&iommu, DI_MASTER_MASK) != 1 || iommu.faulted || iommu.directory)
        sunstone_probe_fail(DI_PROBE_RESTORE, iommu.fault_word);
    for (size_t i = 0; i < sizeof(saved_offsets) / sizeof(saved_offsets[0]); ++i)
        set_word(A733_IOMMU_BASE + saved_offsets[i], saved_iommu[i], DI_PROBE_RESTORE);
    for (uint32_t bank = 0; bank < 2 * A733_IOMMU_BANK_BYTES; bank += A733_IOMMU_BANK_BYTES) {
        static const uint32_t quiet[] = {0x14, 0x88, 0xb0, 0xb4}; /* Enable and fault/walk status. */
        for (size_t i = 0; i < sizeof(quiet) / sizeof(quiet[0]); ++i)
            expect_word(A733_IOMMU_BASE + bank + quiet[i], 0, DI_PROBE_RESTORE);
    }
    expect_word(A733_IOMMU_BASE + 0x10a38, 0, DI_PROBE_RESTORE); /* DI micro status. */
    /* Vendor di_clk_disable: module gate, bus gate, local reset. The shared
     * DE_SYS reset stays released as it was at entry. */
    set_word(DI_CLK, saved_clk, DI_PROBE_RESTORE);
    set_word(DI_BGR, saved_bgr | CCU_DEASSERT, DI_PROBE_RESTORE);
    set_word(DI_BGR, saved_bgr, DI_PROBE_RESTORE);
    for (unsigned i = 0; i < 2; ++i) {
        if (!device_memory_release(pool, buffer[i])) sunstone_probe_fail(DI_PROBE_POOL, i + 3u);
        buffer[i] = (struct device_memory_lease){0};
    }
    OUT->retired_ticks = counter();
    OUT->restored = retired = 1;
}

uint64_t sunstone_probe_quiesce(void)
{
    if (!hardware_owned) return SUNSTONE_PROBE_READY;
    return retired && gicv3_spi_masked(&spi) == 1 && rd(DI_CLK) == saved_clk && rd(DI_BGR) == saved_bgr &&
        !buffer[0].pool && !buffer[1].pool && iommu.state == A733_IOMMU_OWNER_IDLE ? SUNSTONE_PROBE_READY : 0;
}

static void probe_task(void *unused)
{
    (void)unused;
    OUT->magic = DI_PROBE_MAGIC;
    OUT->version = 1;
    OUT->bytes = sizeof(*OUT);
    OUT->begin_ticks = counter();
    if (!inherited_clocks()) OUT->refusal = DI_PROBE_CLOCKS;
    else if (!inherited_supply()) OUT->refusal = DI_PROBE_SUPPLY;
    if (OUT->refusal) sunstone_probe_complete(1, offsetof(struct di_probe_report, frame));
    prepare_memory();
    hardware_owned = 1;
    set_word(DI_BGR, saved_bgr | CCU_DEASSERT, DI_PROBE_CLOCKS);
    const uint32_t configured = (saved_clk & ~0x0700001fu) | A733_DEINTERLACE_MODULE;
    set_word(DI_CLK, configured, DI_PROBE_CLOCKS);
    set_word(DI_BGR, saved_bgr | CCU_DEASSERT | CCU_BUS_ENABLE, DI_PROBE_CLOCKS);
    set_word(DI_CLK, configured | CCU_MODULE_ENABLE, DI_PROBE_CLOCKS);
    OUT->clock_hz = 300000000u;
    attach();
    mark_buffers(DEVICE_MEMORY_DEVICE);
    launch();
    drain();
    size_t differences = 0;
    for (size_t i = 0; i < FRAME; ++i) differences += OUT->frame[i] != sunstone_probe_input[i];
    OUT->differences = differences;
    sunstone_probe_complete(OUT->differences != 0, sizeof(*OUT));
}

void vApplicationStackOverflowHook(TaskHandle_t task, char *name)
{
    (void)task;
    platform_panic(name, 0);
}

void kernel_main(void)
{
    platform_init();
    owner = xTaskCreateStatic(probe_task, "di-probe", sizeof(stack) / sizeof(stack[0]), NULL, 3, stack, &task_buffer);
    configASSERT(owner);
    vTaskStartScheduler();
    platform_panic("scheduler returned", 0);
}
