/* Bench-only microSD boot-area writer probe on the native probe ABI
 * (apps/sd-boot-write-probe/README.md), forked from apps/sd-backup-probe.
 *
 * It runs the production SD0 provider with the production clock, pin, rail and
 * PMIC providers as two FreeRTOS tasks, identifies the card at 50 MHz
 * (high speed at 3.3 V or SDR25 on reentry), verifies the runner-delivered
 * storage_boot_area bounds blob and raw-extent input against the live card's
 * CID, MBR and backup sectors (0:1 16:496) before binding the bounds object or
 * issuing any write command, verifies the extent by readback,
 * closes the card and returns struct sbw_report through the probe ABI.
 *
 * Unlike apps/sd-backup-probe, this image builds the write-capable SD core
 * (A733_MMC_BOUNDED_WRITER=1, without SUNXI_MMC_READ_ONLY); the verified
 * a733_storage_bounds object bound through a733_mmc_platform_native_bind_bounds
 * is the one enforcement for CMD25 in the SD core and register filter. */
#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include "platform.h"
#include "boot.h"
#include "a733_range.h"
#include "a733_counter_clock.h"
#include "a733_platform_locks.h"
#include "a733_clock_leases.h"
#include "a733_pins_native.h"
#include "a733_gpu_resources_native.h"
#include "a733_rail_leases.h"
#include "a733_pmic_native.h"
#include "a733_mmc_platform_native.h"
#include "a733_mapping_check.h"
#include "a733_el3_mbus.h"
#include "aarch64_device_memory.h"
#include "sunxi_smhc.h"
#include "sunstone_probe.h"
#include "probe.h"
#include "write_extent.h"
#include <stdatomic.h>
#include <stddef.h>
#include <string.h>

/* Input lives in .data (not .bss) so arch/aarch64/start.S does not zero it after
 * sunstone_probe_begin() checks its FNV-1a hash. The report lives in .bss. */
struct sbw_input sunstone_probe_input __attribute__((section(".data.sbw_probe_input")));
struct sbw_report sunstone_probe_payload;
SUNSTONE_PROBE_IMAGE_FLAGS((uintptr_t)&sunstone_probe_payload, sizeof(struct sbw_report),
    (uintptr_t)&sunstone_probe_input, sizeof(sunstone_probe_input), SUNSTONE_PROBE_RETURNABLE);
#define REPORT ((volatile struct sbw_report *)&sunstone_probe_payload)

#define IDENTIFY_US 3000000u
#define READ_US     200000u
#define WRITE_STOP_US 500000u
#define CLOSE_US    IDENTIFY_US
#define PMIC_OWNER  2u

/* One 128 KiB DMA buffer (256 sectors) and a 257-slot block-granular write
 * descriptor chain in the uncached 2 MiB block at 0x42000000..0x42200000. */
#define DMA_BLOCKS  256u
#define DMA_BUFFER  (DMA_BLOCKS * 512u)
#define DMA_SLOTS   (DMA_BLOCKS + 1u)
static uint8_t dma_buf[DMA_BUFFER] __attribute__((aligned(4096)));
#define DESCRIPTORS ((volatile struct sunxi_mmc_dma_descriptor *)(uintptr_t)UINT64_C(0x42100000))
static StaticTask_t tasks[2];
static StackType_t stacks[2][4096];

static uint32_t raw_flags(uint32_t ir)
{
    return ((ir >> 8) & 1u) | (((ir >> 6) & 1u) << 1) | (((ir >> 1) & 1u) << 2) | (((ir >> 2) & 1u) << 3) |
           (((ir & SUNXI_SMHC_MMC_ERRORS & ~((1u << 8) | (1u << 6) | (1u << 1))) ? 1u : 0u) << 4);
}

static struct {
    struct a733_counter_clock counter;
    struct a733_platform_locks locks;
    struct a733_clock_leases clocks;
    struct a733_pins_native pin_native;
    struct a733_pin_handoff handoff;
    struct a733_pins pins;
    struct a733_gpu_resource_native gpu_native;
    struct a733_gpu_resource_manager gpu;
    struct a733_rail_leases rails;
    struct a733_pmic_native pmic_native;
    struct a733_pmic_config pmic_config;
    struct a733_pmic pmic;
    struct a733_mmc_platform_native native;
    struct a733_mmc_platform_config config;
    struct a733_mmc_platform platform;
    struct sunxi_mmc_card card;
    struct sunxi_mmc_result result;
    struct sbw_workspace ws;
    struct sbw_report work_report;
    atomic_uint failed, pmic_stop, pmic_parked;
    uint64_t start, identified_us, stop_word;
    unsigned card_valid, clock_off, closed, bounds_bound;
    uint32_t baseline[16];
} s;

size_t sunstone_probe_payload_used(void) { return sizeof(struct sbw_report); }

/* Words that the lifetime must leave as it found them (matching apps/sd-backup-probe). */
static const uintptr_t baseline_address[16] = {
    0x02002d00, 0x02002d0c, 0x02000300, 0x02000320, 0x02000330, 0x02000040, 0x02000048, 0x02000070,
    0x0701019c, 0x07025000, 0x07025014, 0x07025024, 0x0701000c, 0x07010010, 0x07083014, 0x0701019c};
static const uint32_t baseline_mask[16] = {
    0x87001f1f, 0x10001, 0x0fffffff, 0x0fffffff, 0x3fff, 3u << 10, 3u << 10, 1, 0x10001, 0xff, 0xff, 0xf,
    0x0700001f, 0x0700001f, 0x1ff, 0x10001};
static void sample(uint32_t out[16])
{
    for (unsigned i = 0; i < 16; ++i) out[i] = *(volatile uint32_t *)baseline_address[i] & baseline_mask[i];
}

static uint64_t now_us(void)
{
    uint64_t v;
    return a733_counter_clock_now(&s.counter, &v) == 1 ? v : UINT64_MAX;
}
static int live(void *unused) { (void)unused; return !atomic_load_explicit(&s.failed, memory_order_acquire); }
static void fail(void *unused) { (void)unused; atomic_store_explicit(&s.failed, 1, memory_order_release); }
static int enter(void *unused, uint64_t deadline)
{ (void)unused; return live(NULL) && a733_platform_lock_enter(&s.locks, A733_PLATFORM_REGISTER_LOCK, deadline); }
static void leave(void *unused) { (void)unused; a733_platform_lock_leave(&s.locks, A733_PLATFORM_REGISTER_LOCK); }
static int clock_now(void *unused, uint64_t *v) { (void)unused; return a733_counter_clock_now(&s.counter, v); }

static int memory(uintptr_t a, size_t bytes, uint8_t attributes, uint8_t shareability)
{
    if (!bytes || bytes > UINTPTR_MAX - a || shareability > 3) return 0;
    const struct a733_mapping_rule rule = {A733_MAPPING_WRITE, 1, {{attributes, (uint8_t)(1u << shareability)}}, 0, 1};
    return a733_mapping_check_pages(aarch64_device_translate, a, a, bytes, &rule);
}
static int mappings(void)
{
    static const uintptr_t words[] = {0x02002d00, 0x02002d0c, 0x02002500, 0x02002580, 0x02002588,
        0x020000f0, 0x02000344, 0x03400118, 0x03400218, 0x03400318};
    if (!memory(0x04020000, 0x304, 0, 2)) return 0;
    for (unsigned i = 0; i < sizeof(words) / sizeof(words[0]); ++i) if (!memory(words[i], 1, 0, 2)) return 0;
    return memory((uintptr_t)dma_buf, sizeof(dma_buf), 0xff, 3) &&
        memory((uintptr_t)DESCRIPTORS, DMA_SLOTS * sizeof(*DESCRIPTORS), 0x44, 2);
}
static int admit(void *cookie, const struct a733_mmc_platform_config *c, const struct a733_clock_token *t)
{
    return cookie == &s && live(NULL) && mappings() && !memcmp(c, &s.config, sizeof(*c)) &&
        t->owner == s.config.owner && a733_clock_token_status(&s.clocks, t) == A733_CLOCK_OK;
}
static int dma_sync(void *cookie, uint8_t *b, size_t n, unsigned phase)
{
    (void)cookie;
    uintptr_t start = (uintptr_t)b, base = (uintptr_t)dma_buf;
    if ((phase != SUNXI_MMC_DMA_BEFORE && phase != SUNXI_MMC_DMA_AFTER) ||
        start < base || start > base + sizeof(dma_buf) || n > base + sizeof(dma_buf) - start) return 0;
    return aarch64_device_cache(phase == SUNXI_MMC_DMA_BEFORE ? AARCH64_CACHE_CLEAN : AARCH64_CACHE_INVALIDATE,
                                (uintptr_t)b, n) == 1;
}

static int fabric(struct a733_mmc_platform_config *c)
{
    static const uintptr_t address[3] = {0x02002500, 0x02002580, 0x02002588};
    static const uint32_t mask[3] = {0x0300001f, 0x8700001f, 0x8700001f};
    static const uint32_t parent_mhz[3][8] = {{24, 0, 0, 600, 0, 0, 0, 0}, {24, 0, 800, 600, 480, 0, 0, 0},
                                              {24, 600, 0, 480, 400, 0, 0, 0}};
    for (unsigned i = 0; i < 3; ++i) {
        uint32_t w = *(volatile uint32_t *)address[i];
        if (i == 2 && (w & A733_MBUS_FIELDS) == A733_MBUS_ROM) w = (w & ~A733_MBUS_FIELDS) | A733_MBUS_BOOT0;
        uint32_t v = w & mask[i], mhz = parent_mhz[i][(v >> 24) & 7], div = (v & 31) + 1;
        if (!mhz || (mhz * 1000000u) % div || (i && !(v >> 31))) return 0;
        c->fabric[i] = v; c->fabric_hz[i] = mhz * 1000000u / div;
    }
    return 1;
}

static int setup(void)
{
    volatile const struct sunstone_probe_session *session = (const void *)(uintptr_t)SUNSTONE_PROBE_SESSION_ADDRESS;
    uint64_t generation = session->generation | 1, owner = session->epoch | 1, handoff = session->lease | 1;
    if (owner == PMIC_OWNER || !generation) return 0;
    atomic_init(&s.failed, 0); atomic_init(&s.pmic_stop, 0); atomic_init(&s.pmic_parked, 0);
    static struct a733_clock_holder clock_holders[2];
    if (!a733_counter_clock_init(&s.counter, 24000000) ||
        !a733_platform_locks_init(&s.locks, a733_counter_clock_now, &s.counter) ||
        !a733_clock_leases_init(&s.clocks, a733_counter_clock_now, &s.counter, A733_CLOCK_HOLDERS(clock_holders))) return 0;
    s.start = now_us();
    if (s.start == UINT64_MAX) return 0;
    s.handoff.authorized[A733_PIN_L] = 3;      /* PL0/PL1: S_TWI0 for the PMIC. */
    s.handoff.authorized[A733_PIN_F] = 0x7f;   /* PF0..PF6: SD0 and card detect. */
    const struct a733_pins_locks pl = {enter, leave, clock_now, NULL};
    if (!a733_pins_native_init(&s.pin_native, &pl) ||
        !a733_pins_init_banks(&s.pins, &s.pin_native.operations, &s.pin_native, &s.handoff) ||
        !a733_gpu_resources_native_init(&s.gpu_native, &s.locks.callbacks)) return 0;
    s.gpu_native.operations.now = clock_now;
    if (!a733_gpu_resources_init(&s.gpu, &s.gpu_native.operations, &s.gpu_native)) return 0;
    const struct a733_rail_binding rb = {&s.clocks, &s.gpu, generation, a733_counter_clock_now, &s.counter};
    static struct a733_rail_holder rail_holders[1];
    if (!a733_rail_leases_init(&s.rails, &rb, A733_RAIL_HOLDERS(rail_holders))) return 0;
    s.pmic_config = (struct a733_pmic_config){.owner = PMIC_OWNER, .identity = generation,
        .pins = {{2, 1, 1}, {2, 1, 1}}};
    s.config = (struct a733_mmc_platform_config){
        .owner = owner, .handoff = handoff, .topology = generation ^ owner,
        .deadline_us = s.start + IDENTIFY_US,
        .kind = SUNXI_MMC_SD, .voltage_mask = 0x00300000,
        .dma_slots = DMA_SLOTS, .dma = DESCRIPTORS,
#ifdef SBW_REENTER_SDR25
        /* The previous close restored PF, not the card. Use this image only
         * after a mode 2 read on the same uninterrupted power supply. */
        .sd_profile = SUNXI_MMC_SD_UHS_SDR104, .sdr25_only = 1, .start_1v8 = 1, .pf_switchable = 1,
#else
        .sd_profile = SUNXI_MMC_SD_HIGH_SPEED4, .observe_s18 = 1,
#endif
        .write_dma_segment = SUNXI_MMC_BLOCK_BYTES,
    };
    if (!s.config.topology) return 0;
    for (unsigned i = 0; i < 7; ++i) {
        struct a733_pin_fields f;
        if (!a733_pin_fields_banked(A733_PIN_F, i, &f)) return 0;
        s.config.expected[i] = (struct a733_pin_config){
            (uint8_t)((*(volatile uint32_t *)f.mux_address >> f.mux_shift) & 15u),
            (uint8_t)((*(volatile uint32_t *)f.pull_address >> f.pull_shift) & 3u),
            (uint8_t)((*(volatile uint32_t *)f.drive_address >> f.drive_shift) & 15u)};
    }
    for (unsigned i = 0; i < 6; ++i) s.config.desired[i] = (struct a733_pin_config){2, 1, 1};
    s.config.desired[6] = (struct a733_pin_config){0, 1, 1};
    if (!fabric(&s.config)) return 0;
    a733_clock_mask_t scopes;
    return a733_mmc_platform_scopes(&s.config, &scopes);
}
static int bind(TaskHandle_t pmic)
{
    return pmic && a733_pmic_native_init(&s.pmic_native, &s.locks, pmic) &&
        a733_pmic_native_bind(&s.pmic, &s.pmic_config, &s.pmic_native, &s.clocks, &s.rails, &s.pins) &&
        a733_gpu_resources_native_use_pmic(&s.gpu_native, &s.gpu, &s.pmic);
}

static int poll_complete(void)
{
    uint64_t wake = counter();
    for (;;) {
        enum a733_mmc_platform_result r = a733_mmc_platform_poll(&s.platform);
        if (r == A733_MMC_COMPLETE) return 1;
        if (r != A733_MMC_PENDING && r != A733_MMC_BUSY) return 0;
        if (!live(NULL)) return 0;
        if ((counter() - wake) / 24u >= 50000u) { sunstone_probe_progress(); wake = counter(); }
    }
}

static int sd_read_sectors(void *unused, uint64_t first, uint32_t count, uint8_t *out)
{
    (void)unused;
    if (!count || count > DMA_BLOCKS || !live(NULL)) return 0;
    sunstone_probe_progress();
    enum a733_mmc_platform_result r;
    do {
        r = a733_mmc_platform_read(&s.platform, first, count, dma_buf, (size_t)count * 512u, now_us() + READ_US);
        if (r == A733_MMC_BUSY) vTaskDelay(1);
    } while (r == A733_MMC_BUSY && live(NULL));
    if (r != A733_MMC_PENDING || !poll_complete()) return 0;
    do {
        r = a733_mmc_platform_take(&s.platform, &s.result, now_us() + READ_US);
        if (r == A733_MMC_BUSY) vTaskDelay(1);
    } while (r == A733_MMC_BUSY);
    if (r != A733_MMC_READY || s.result.error != SUNXI_MMC_OK || s.result.received != (size_t)count * 512u) return 0;
    if (out != dma_buf) memcpy(out, dma_buf, (size_t)count * 512u);
    return 1;
}

static int sd_bind_bounds(void *unused, const struct a733_storage_bounds *bounds)
{
    (void)unused;
    if (s.bounds_bound || !bounds || !live(NULL)) return 0;
    if (!a733_mmc_platform_native_bind_bounds(&s.native, &s.platform, bounds)) return 0;
    s.bounds_bound = 1;
    return 1;
}

static int sd_write_sectors(void *unused, uint64_t first, uint32_t count, const uint8_t *src)
{
    (void)unused;
    if (!s.bounds_bound || !count || count > DMA_BLOCKS || !live(NULL)) return 0;
    size_t bytes = (size_t)count * 512u;
    if (src != dma_buf) memcpy(dma_buf, src, bytes);
    struct sunxi_mmc_write_authority authority;
    a733_storage_bounds_authority(&s.ws.bounds, &authority);
    uint64_t wire_us = sunxi_mmc_wire_us(s.card.card_hz, s.card.bus_width, count, SUNXI_MMC_BLOCK_BYTES);
    uint64_t deadline = now_us() + (uint64_t)count * SUNXI_SD_WRITE_BUSY_US + WRITE_STOP_US + wire_us;
    sunstone_probe_progress();
    enum a733_mmc_platform_result r;
    do {
        r = a733_mmc_platform_write_dma(&s.platform, &authority, A733_BOUNDED_WRITE_TOKEN, first, count, dma_buf, deadline);
        if (r == A733_MMC_BUSY) vTaskDelay(1);
    } while (r == A733_MMC_BUSY && live(NULL));
    if (r != A733_MMC_PENDING || !poll_complete()) return 0;
    do {
        r = a733_mmc_platform_take(&s.platform, &s.result, now_us() + READ_US);
        if (r == A733_MMC_BUSY) vTaskDelay(1);
    } while (r == A733_MMC_BUSY);
    return r == A733_MMC_READY && s.result.error == SUNXI_MMC_OK && s.result.confirmed_blocks == count;
}

static void sd_progress(void *unused) { (void)unused; sunstone_probe_progress(); }
static uint64_t sd_ticks(void *unused) { (void)unused; return counter(); }

static int quiet(void)
{
    const struct a733_pmic *p = &s.pmic;
    if (!atomic_load_explicit(&s.pmic_parked, memory_order_acquire) || p->held || p->retained || p->failed ||
        p->active != A733_PMIC_REQUESTS || atomic_load_explicit(&s.locks.retained, memory_order_acquire)) return 0;
    for (unsigned i = 0; i < A733_PMIC_REQUESTS; ++i) if (p->slots[i].state || p->slots[i].borrow.id) return 0;
    return !xSemaphoreGetMutexHolder(s.locks.mutex[0]) && !xSemaphoreGetMutexHolder(s.locks.mutex[1]);
}

static int close_card(void)
{
    if (!quiet() || atomic_load_explicit(&s.failed, memory_order_acquire)) return 0;
    if (s.platform.fault || s.platform.core.state != SUNXI_MMC_READY) return 0;
    enum a733_mmc_platform_result r;
    const uint64_t until = now_us() + CLOSE_US;
    do {
        r = a733_mmc_platform_close(&s.platform, until);
        if (r == A733_MMC_BUSY || r == A733_MMC_PENDING) vTaskDelay(1);
    } while (r == A733_MMC_BUSY || r == A733_MMC_PENDING);
    if (r != A733_MMC_CLOSED) return 0;
    s.clock_off = 1;
    return 1;
}

static void publish_report(void)
{
    volatile struct sbw_report *o = REPORT;
    struct sbw_report *w = &s.work_report;
    w->magic = SBW_REPORT_MAGIC;
    w->version = SBW_REPORT_VERSION;
    w->identified_us = s.identified_us;
    w->elapsed_us = now_us() - s.start;
    if (s.card_valid) {
        const struct sunxi_mmc_card *c = &s.card;
        for (unsigned i = 0; i < 4; ++i) { w->cid[i] = c->cid[i]; w->csd[i] = c->csd[i]; }
        w->ocr = c->ocr; w->rca = c->rca; w->card_sectors = c->sectors;
        uint32_t divisor = (c->module_divisor & 0x7fu) | ((c->module_divisor & SUNXI_MMC_MODULE_300M) ? 0x80u : 0u);
        w->mode = (uint64_t)s.config.sd_profile | ((uint64_t)c->bus_width << 8) | ((uint64_t)c->timing << 16) |
            ((uint64_t)divisor << 24);
        w->card_hz = c->card_hz;
    }
    for (unsigned i = 0; i < 16; ++i) w->baseline_start[i] = s.baseline[i];
    uint32_t end[16]; sample(end);
    for (unsigned i = 0; i < 16; ++i) w->baseline_end[i] = end[i];
    w->clock_off = s.clock_off;
    w->pmic_parked = atomic_load_explicit(&s.pmic_parked, memory_order_acquire);
    w->platform_fault = (uint64_t)s.platform.fault_line | ((uint64_t)s.platform.fault_why << 16) |
        ((uint64_t)s.platform.stage << 24) | ((uint64_t)s.platform.fault << 32);
    w->stop_word = s.stop_word;
    memcpy((void *)o, w, sizeof(*w));
    __asm__ volatile("dsb sy" ::: "memory");
}

uint64_t sunstone_probe_quiesce(void)
{
    if (!s.closed && s.platform.initialized) return 0;
    uint32_t now[16]; sample(now);
    for (unsigned i = 0; i < 16; ++i) if (now[i] != s.baseline[i]) return 0;
    return SUNSTONE_PROBE_READY;
}

static void pmic_task(void *unused)
{
    (void)unused;
    for (;;) {
        if (atomic_load_explicit(&s.pmic_stop, memory_order_acquire)) {
            atomic_store_explicit(&s.pmic_parked, 1, memory_order_release);
            for (;;) vTaskDelay(1);
        }
        enum a733_pmic_status r = a733_pmic_poll(&s.pmic);
        if (r != A733_PMIC_READY && r != A733_PMIC_COMPLETE && r != A733_PMIC_PENDING && r != A733_PMIC_BUSY) fail(NULL);
        vTaskDelay(1);
    }
}

static enum sbw_status run_probe(void)
{
    enum a733_mmc_platform_result r;
    struct sbw_report *rep = &s.work_report;

    /* Construct SD0 native adapter and platform. */
    rep->last_step = SBW_STEP_CONSTRUCT;
    if (!a733_mmc_platform_native_init_selected(&s.native, &s.locks, xTaskGetCurrentTaskHandle(),
            SUNXI_MMC_SD, A733_MMC_EMMC_SDC2, admit, &s)) {
        rep->failing_step = SBW_STEP_CONSTRUCT; rep->status = SBW_ERR_PLATFORM; return SBW_ERR_PLATFORM;
    }
    s.native.operations.dma_sync = dma_sync;
    if (!a733_mmc_platform_init(&s.platform, &s.config, &s.native.operations, &s.native,
            &s.clocks, &s.pins, &s.rails, &s.pmic)) {
        rep->failing_step = SBW_STEP_CONSTRUCT; rep->status = SBW_ERR_PLATFORM; return SBW_ERR_PLATFORM;
    }

    /* Identify the card before admitting any write. */
    rep->last_step = SBW_STEP_IDENTIFY;
    for (;;) {
        uint64_t wake = counter();
        for (;;) {
            r = a733_mmc_platform_poll(&s.platform);
            if (r == A733_MMC_READY) goto identified;
            if (r != A733_MMC_PENDING && r != A733_MMC_BUSY) {
                rep->failing_step = SBW_STEP_IDENTIFY; rep->status = SBW_ERR_IDENTIFY; return SBW_ERR_IDENTIFY;
            }
            if ((counter() - wake) / 24u >= 1000u || !live(NULL)) { sunstone_probe_progress(); break; }
        }
        if (!live(NULL)) { rep->failing_step = SBW_STEP_IDENTIFY; rep->status = SBW_ERR_IDENTIFY; return SBW_ERR_IDENTIFY; }
        vTaskDelay(1);
    }

identified:
    rep->last_step = SBW_STEP_CARD;
    do {
        r = a733_mmc_platform_card(&s.platform, &s.card, s.config.deadline_us);
        if (r == A733_MMC_BUSY) vTaskDelay(1);
    } while (r == A733_MMC_BUSY);
    if (r != A733_MMC_READY) { rep->failing_step = SBW_STEP_CARD; rep->status = SBW_ERR_CARD; return SBW_ERR_CARD; }
    s.card_valid = 1;
    s.identified_us = now_us() - s.start;

    /* Read ACMD13 (64-byte SD Status): read-only, ensures one collected read
     * has completed so a733_mmc_platform_close() can close cleanly even when
     * sbw_execute() refuses before reading sector 0. */
    rep->last_step = SBW_STEP_SD_STATUS;
    static uint8_t sd_st[SUNXI_MMC_SD_STATUS_BYTES] __attribute__((aligned(64)));
    do {
        r = a733_mmc_platform_sd_status(&s.platform, sd_st, now_us() + READ_US);
        if (r == A733_MMC_BUSY) vTaskDelay(1);
    } while (r == A733_MMC_BUSY && live(NULL));
    if (r != A733_MMC_PENDING || !poll_complete()) {
        rep->failing_step = SBW_STEP_SD_STATUS; rep->status = SBW_ERR_SD_STATUS; return SBW_ERR_SD_STATUS;
    }
    do {
        r = a733_mmc_platform_take(&s.platform, &s.result, now_us() + READ_US);
        if (r == A733_MMC_BUSY) vTaskDelay(1);
    } while (r == A733_MMC_BUSY);
    if (r != A733_MMC_READY || s.result.error != SUNXI_MMC_OK || s.result.received != SUNXI_MMC_SD_STATUS_BYTES) {
        rep->failing_step = SBW_STEP_SD_STATUS; rep->status = SBW_ERR_SD_STATUS; return SBW_ERR_SD_STATUS;
    }

    if (!sbw_signalling_matches(&s.card, s.config.start_1v8)) {
        rep->failing_step = SBW_STEP_CARD;
        rep->status = SBW_ERR_CARD;
        rep->detail = 1;
        return SBW_ERR_CARD;
    }

    /* Run pre-write checks, backup verification, bounds binding, header-last write and verification. */
    struct sbw_card card_info = {
        .cid = {s.card.cid[0], s.card.cid[1], s.card.cid[2], s.card.cid[3]},
        .sectors = s.card.sectors,
        .sector_addressed = s.card.sector_addressed,
        .reentered = s.card.reentered,
    };
    struct sbw_ops ops = {
        .context = NULL,
        .read = sd_read_sectors,
        .write = sd_write_sectors,
        .bind_bounds = sd_bind_bounds,
        .progress = sd_progress,
        .ticks = sd_ticks,
        .piece_sectors = DMA_BLOCKS,
    };
    s.ws.scratch = dma_buf;
    return sbw_execute(&sunstone_probe_input, &card_info, &ops, &s.ws, rep);
}

static void sd_task(void *unused)
{
    (void)unused;
    enum sbw_status st = run_probe();

    /* If the hardware platform faulted or never became ready, retain it and
     * panic so WDT0 resets the board. Otherwise (including every controlled
     * pre-write refusal and read-back mismatch with clean re-zero), close the
     * card cleanly and return the report through the probe ABI. */
    int hw_healthy = live(NULL) && s.platform.initialized && !s.platform.fault &&
                     s.platform.core.state == SUNXI_MMC_READY;
    if (!hw_healthy && s.platform.initialized) (void)a733_mmc_platform_retain(&s.platform);

    atomic_store_explicit(&s.pmic_stop, 1, memory_order_release);
    while (!atomic_load_explicit(&s.pmic_parked, memory_order_acquire)) vTaskDelay(1);

    if (hw_healthy) {
        if (!quiet()) {
            if (st == SBW_OK) { s.work_report.failing_step = SBW_STEP_CLOSE; s.work_report.status = SBW_ERR_QUIET; }
            st = SBW_ERR_QUIET;
            hw_healthy = 0;
        } else if (!close_card()) {
            if (st == SBW_OK) { s.work_report.failing_step = SBW_STEP_CLOSE; s.work_report.status = SBW_ERR_CLOSE; }
            st = SBW_ERR_CLOSE;
            hw_healthy = 0;
        }
    }
    s.closed = hw_healthy;

    uint32_t line = s.platform.fault_line > 1023u ? 1023u : s.platform.fault_line;
    s.stop_word = ((uint64_t)line << 22) | ((uint64_t)(s.platform.fault_why & 3u) << 20) |
                  ((uint64_t)(s.platform.stage & 31u) << 15) |
                  ((uint64_t)(s.platform.core.result.error & 15u) << 11) |
                  ((uint64_t)(s.platform.core.protocol & 63u) << 5) |
                  raw_flags(s.platform.core.result.interrupts);
    publish_report();

    if (!s.closed && s.platform.initialized)
        platform_panic((const char *)(uintptr_t)s.stop_word, (unsigned)s.work_report.status);
    platform_exit(st == SBW_OK ? 0 : 1);
}

void vApplicationStackOverflowHook(TaskHandle_t task, char *name) { (void)task; platform_panic(name, 0); }

void kernel_main(void)
{
    platform_init();
    sample(s.baseline);
    s.work_report.last_step = SBW_STEP_SETUP;
    if (!setup()) {
        s.work_report.failing_step = SBW_STEP_SETUP;
        s.work_report.status = SBW_ERR_SETUP;
        s.work_report.detail = 1;
        publish_report();
        platform_exit(1);
    }
    TaskHandle_t pmic = xTaskCreateStatic(pmic_task, "sd-pmic", 4096, NULL, 2, stacks[0], &tasks[0]);
    TaskHandle_t sd = xTaskCreateStatic(sd_task, "sd-write", 4096, NULL, 3, stacks[1], &tasks[1]);
    if (!pmic || !sd || !bind(pmic)) {
        s.work_report.failing_step = SBW_STEP_SETUP;
        s.work_report.status = SBW_ERR_SETUP;
        s.work_report.detail = 2;
        publish_report();
        platform_exit(1);
    }
    vTaskStartScheduler();
    platform_panic("scheduler returned", 0);
}
