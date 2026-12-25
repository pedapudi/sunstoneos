/* The SD0 binding of the OS image: the platform and the hardware operations that the SD0 owner task
 * (apps/os/sd_owner.c) runs for the storage service. The
 * owner identifies the card, enables INTID 193 for DMA, then masks it and restores resources after its
 * last request. Controller completion wakes its task notification; register and card holds use precise
 * deadlines. A write leaves the controller only inside the card's fence, which the owner builds from the
 * card's partition table and binds here (hw_fence, include/a733_storage_fence.h). A failure retains every uncertain
 * resource. */
#include "FreeRTOS.h"
#include "task.h"
#include "app_region.h"
#include "owner-memory.h"
#include "board.h"
#include "os.h"
#include "os-boot.h"
#include "a733_mmc_platform_native.h"
#include "a733_mapping_check.h"
#include "a733_el3_mbus.h"
#include "aarch64_device_memory.h"
#include "device-memory.h"
#include "sunxi_smhc.h"
#include "sd_note.h"
#include "quiesce.h"
#include "cpu-return.h"
#include "sunstone_crumb.h"
#include "sunstone_storage.h"
#include "sunstone_deadline.h"
#include "gicv3_spi.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "sd_hw.h"
#include "a733_storage_bounds.h"
#include "a733_storage_fence.h"
#include "storage_wait.h"
/* The card's binding: sd_owner.c runs the one owner task and calls the two entry points here. */

#define SMHC0 UINT32_C(0x04020000)
/* The cap on the pauses of each wait for the distributor: the mask (sd_irq_mask_settled) and the re-arm (irq_resume,
 * os_sd_open_owner). */
#define GIC_TRIES 100u
/* The main task's bounds (sd_hw.h) are sums of these terms. */
_Static_assert(OS_SD_GIC_TRIES == GIC_TRIES, "the GIC bound in sd_hw.h counts these attempts");
/* PF0 to PF6 are SD0 and its card detect (apps/sd-backup-probe/main.c). Every image's SD0 owner can open the card for a
 * storage call, so the bank is authorized at boot. */
int os_large_sd_pins(struct a733_pin_handoff *pins)
{
    pins->authorized[A733_PIN_F] |= UINT32_C(0x7f);
    return 1;
}

/* One shared bounce buffer: a read lands here and is copied to its caller,
 * and a write from outside the registered flush region is copied here first. */
enum { SD_BOUNCE_BUFFER = 0 };
static uint8_t *buffers;
static size_t buffer_bytes, descriptor_slots; /* buffer_bytes is the write capacity. */
static struct a733_mmc_platform_native native;
static struct a733_mmc_platform_config config;
static struct a733_mmc_platform platform;
static struct sunxi_mmc_card card;
static struct sunxi_mmc_result result;
static volatile struct sunxi_mmc_dma_descriptor *descriptors;
static struct device_memory_pool descriptor_pool;
static struct device_memory_lease descriptor_lease;
static struct os_sd_device device;
static int opened;
static atomic_uint close_proven;
static struct a733_storage_bounds bounds;
static uint8_t *write_region; static size_t write_region_bytes;

enum { SD_WRITE_DENIED, SD_WRITE_BENCH, SD_WRITE_CARD, SD_MEDIA_RETIRED };
static atomic_uchar write_policy;

static int bench_card_matches(const struct os_boot *boot)
{
    return os_boot_bench_sd_matches(boot, card.cid, card.sectors, card.sector_addressed);
}

static int hw_write_admitted(void)
{
    unsigned char policy = atomic_load_explicit(&write_policy, memory_order_acquire);
    return policy == SD_WRITE_BENCH || policy == SD_WRITE_CARD;
}

static int media_retired(void)
{
    return atomic_load_explicit(&write_policy, memory_order_relaxed) == SD_MEDIA_RETIRED;
}

/* A CARD boot uses its own volume policy. A BENCH boot binds write access to the runner's proof. */
static void open_write_policy(void)
{
    const struct os_boot *boot = os_boot();
    unsigned char policy = SD_WRITE_DENIED;
    if (boot->boot_source == A733_BOOT_SOURCE_CARD) policy = SD_WRITE_CARD;
    else if (bench_card_matches(boot)) policy = SD_WRITE_BENCH;
    atomic_store_explicit(&write_policy, policy, memory_order_release);
}

static uint64_t now_us(void)
{
    uint64_t v;
    return a733_counter_clock_now(&providers.shared.counter, &v) == 1 ? v : UINT64_MAX;
}
/* Active work shares the absolute return bound in both profiles.
 * A return request closes admission even before that bound is published. */
static uint64_t sd_deadline(uint64_t deadline)
{
    uint64_t closing=os_stop_deadline_us();
    if(closing&&closing<deadline)deadline=closing;
    return deadline;
}
static uint64_t sd_attempt_deadline(uint64_t duration)
{
    uint64_t now = now_us(), limit = sd_deadline(OS_NO_DEADLINE_US);
    return now < limit && duration < limit - now ? now + duration : limit;
}

static uint64_t read_attempt_us(uint32_t blocks, uint32_t block_bytes)
{
    return SUNXI_SD_READ_ACCESS_US + OS_SD_PAUSE_US + sunxi_mmc_wire_us(card.card_hz, card.bus_width, blocks, block_bytes);
}
/* The card's own closing (apps/os/sd_owner.c os_sd_closing) where the SD0 owner serves writes; otherwise any stop. */
int os_sd_closing(void);
static int sd_closing(void)
{
    return os_sd_closing();
}
static int sd_time_left(uint64_t deadline)
{
    if(sd_closing()&&!os_stop_deadline_us())return 0;
    return now_us()<sd_deadline(deadline);
}
static int sd_admission(void)
{
    if(sd_closing())return 0;
    return 1;
}
static void sd_sleep(uint32_t us)
{
    uint64_t until=sd_deadline(now_us()+us);
    if(now_us()<until)(void)sunstone_deadline_wait_until(until);
}
static void sd_pause(void){sd_sleep(1000u);}

/* Keep the earliest observed deadline. The supervisor may advance to a
 * later class while a platform call or timer wait is still outstanding. */
static int cleanup_time_left(uint64_t *until)
{
    const uint64_t stop = os_stop_deadline_us();
    if ((stop && stop < *until) || (!stop && sd_closing())) *until = stop;
    return now_us() < *until;
}
static void cleanup_pause(uint64_t *until)
{
    if (!cleanup_time_left(until)) return;
    const uint64_t now = now_us();
    if (now < *until)
        (void)sunstone_deadline_wait_until(*until - now < 1000u ? *until : now + 1000u);
}

/* The platform refuses reset during identification. Allow the outstanding
 * identification to finish and one close allowance for fault bookkeeping.
 * Stop earlier at the owner's deadline, even on persistent BUSY. No exit
 * proves DMA idle: the failed open or close keeps the buffers and lease. */
static void retain_platform(uint64_t until)
{
    uint64_t base = now_us();
    if (base >= until) return;
    if (platform.core.state == SUNXI_MMC_IDENTIFY && platform.deadline > base)
        base = platform.deadline;
    if (base < until && until - base > OS_SD_CLOSE_WORST_US)
        until = base + OS_SD_CLOSE_WORST_US;
    while (cleanup_time_left(&until)) {
        if (a733_mmc_platform_retain(&platform) != A733_MMC_BUSY) return;
        if (!cleanup_time_left(&until)) return;
        (void)a733_mmc_platform_poll(&platform);
        cleanup_pause(&until);
    }
}

/* Reopening at 1.8 V and final shutdown use the same close. The platform
 * requires a fixed operation deadline. A shorter stop cuts off retries
 * and also limits retention if close fails. */
static enum a733_mmc_platform_result close_platform(uint64_t until)
{
    if (!cleanup_time_left(&until)) return A733_MMC_ERROR;
    const uint64_t now = now_us();
    if (now >= until) return A733_MMC_ERROR;
    const uint64_t deadline = until - now < OS_SD_CLOSE_WORST_US ? until : now + OS_SD_CLOSE_WORST_US;
    enum a733_mmc_platform_result r;
    do {
        if(!cleanup_time_left(&until)||deadline>until||now_us()>=deadline){r=A733_MMC_ERROR;break;}
        r = a733_mmc_platform_close(&platform, deadline);
        if (r == A733_MMC_BUSY || r == A733_MMC_PENDING) cleanup_pause(&until);
    } while (r == A733_MMC_BUSY || r == A733_MMC_PENDING);
    if (r != A733_MMC_CLOSED) {
        retain_platform(until);
    }
    return r;
}
static int memory_ok(uintptr_t a, size_t bytes, uint8_t attributes, uint8_t shareability)
{
    if (!bytes || bytes > UINTPTR_MAX - a || shareability > 3) return 0;
    const struct a733_mapping_rule rule = {A733_MAPPING_WRITE, 1, {{attributes, (uint8_t)(1u << shareability)}}, 0, 1};
    return a733_mapping_check_pages(aarch64_device_translate, a, a, bytes, &rule);
}
static int mappings(void)
{
    static const uintptr_t words[] = {0x02002d00, 0x02002d0c, 0x02002500, 0x02002580, 0x02002588,
        0x020000f0, 0x02000344, 0x03400118, 0x03400218, 0x03400318};
    if (!memory_ok(0x04020000, 0x304, 0, 2)) return 0;
    for (unsigned i = 0; i < sizeof words / sizeof words[0]; ++i) if (!memory_ok(words[i], 1, 0, 2)) return 0;
    return memory_ok((uintptr_t)buffers, OS_SD_STAGING_BYTES, 0xff, 3) &&
        memory_ok((uintptr_t)descriptors, descriptor_slots * sizeof *descriptors, 0x44, 2);
}
static int admit(void *cookie, const struct a733_mmc_platform_config *c, const struct a733_clock_token *t)
{
    return cookie == &platform && board_live(NULL) && mappings() && !memcmp(c, &config, sizeof *c) &&
        t->owner == config.owner && a733_clock_token_status(&providers.shared.clocks, t) == A733_CLOCK_OK;
}
static int dma_sync(void *cookie, uint8_t *b, size_t n, unsigned phase)
{
    (void)cookie;
    uintptr_t start = (uintptr_t)b, base = (uintptr_t)buffers;
    /* A read always lands in the bounce buffer, which can begin at the
     * end of a registered write region. Only CMD25 can use that region. */
    const int writing = platform.core.dma_write;
    size_t size = writing ? buffer_bytes : OS_SD_READ_SECTORS * 512u;
    if (writing && write_region && start >= (uintptr_t)write_region && start < (uintptr_t)write_region + write_region_bytes) {
        base = (uintptr_t)write_region; size = write_region_bytes;
    }
    if ((phase != SUNXI_MMC_DMA_BEFORE && phase != SUNXI_MMC_DMA_AFTER) || start < base || start > base + size ||
        n > base + size - start) return 0;
    return aarch64_device_cache(phase == SUNXI_MMC_DMA_BEFORE ? AARCH64_CACHE_CLEAN : AARCH64_CACHE_INVALIDATE, (uintptr_t)b, n) == 1;
}

/* Where an open or an enable stopped, for the application's report (ss_storage_diagnostic): [0] the stage, [1] a detail, [2] the first
 * failed bounds read (sector + 1), [3] the bounds reads made. For an open that stopped, [2] is INTID 193's state before the owner masked it
 * (bit 0 enabled, 1 pending, 2 active; stray handler entries << 8) and [3] its state after the mask settled. Stages: 1 declared or already open, 2 PMIC service, 3 descriptor memory,
 * 4 configure, 5 native binding, 6 platform init (failed source line in 31:0, classified reason in 63:32), 7 identification (detail: result), 8 card query (result), 9 interrupt and timer
 * registration or irq arming (detail 1 platform, 2 or 3 GIC rearm), 10 and 11 not used, 12 GIC mask before the baseline, 37 to 42 the recovery of a failed read (37 restart refused, 38 identification again, 39 card query, 40 interrupt re-armed) or the re-opening of a card found at 1.8 V (41 its read, 42 its close), 30 to 36 a refused read, write or status request (detail: result | platform stage << 8 | platform fault << 16 | core error << 24), 20 enable preconditions, 21 blob copy, 22 blob parse, 23 bounds verify (detail: object state), 24 write binding. */
uint64_t os_sd_diag[4];
/* The PF bank's power-mode register, voltage status and selector, raw, as the first open found them at its baseline and as the reopen at
 * 1.8 V found them (zero when there was no reopen); sd_owner.c:diag_word carries their PF fields in a failed identification's record. */
uint32_t os_sd_bank_first[3], os_sd_bank_reopen[3];
/* The PF withstand field record (a733_mmc_platform.h pf_found) of the open that reached READY, and of the last close that completed with bit 3
 * set; ss_storage_pf_bank reports both. */
uint8_t os_sd_pf_open, os_sd_pf_closed;
static inline int diag_set(uint64_t stage, uint64_t detail)
{
    if (!os_sd_diag[0]) { os_sd_diag[0] = stage; os_sd_diag[1] = detail; }     /* the first stop is the one that matters */
    return 0;
}
#define DIAG(stage, detail) diag_set((stage), (uint64_t)(detail))
/* A platform result with where the platform stood: result | stage << 8 | fault << 16. */
#define PLAT(r) ((uint64_t)(r) | (uint64_t)platform.stage << 8 | (uint64_t)platform.fault << 16)
/* For a refused request (stages 30 to 36): result in bits 2:0, the reason timely() refused in 5:3, the source line of the platform's fault in
 * 16:6, the first refused register (SMHC offset / 4 + 1, 0xff elsewhere, 0 none) in 24:17, and the fault flag in 25. */
#define PLATX(r) ((uint64_t)(r) & 7u | (uint64_t)(platform.fault_why & 7u) << 3 | (uint64_t)(platform.fault_line & 0x7ffu) << 6 | \
                  (uint64_t)(platform.refused & 0xffu) << 17 | (uint64_t)(platform.fault ? 1u : 0u) << 25)
static const struct os_sd_device *open_refused(unsigned stage,uint64_t detail)
{
    (void)DIAG(stage,detail);
    return NULL;
}
#define DIAGP(stage, detail) open_refused((stage),(uint64_t)(detail))
/* The three CCU words that the provider checks, and the rates they imply (apps/sd-backup-probe/main.c). */
static int fabric(void)
{
    static const uintptr_t address[3] = {0x02002500, 0x02002580, 0x02002588};
    static const uint32_t mask[3] = {0x0300001f, 0x8700001f, 0x8700001f};
    static const uint32_t parent_mhz[3][8] = {{24, 0, 0, 600, 0, 0, 0, 0}, {24, 0, 800, 600, 480, 0, 0, 0}, {24, 600, 0, 480, 400, 0, 0, 0}};
    for (unsigned i = 0; i < 3; ++i) {
        uint32_t w = *(volatile uint32_t *)address[i];
        if (i == 2 && (w & A733_MBUS_FIELDS) == A733_MBUS_ROM) w = (w & ~A733_MBUS_FIELDS) | A733_MBUS_BOOT0;
        uint32_t v = w & mask[i], mhz = parent_mhz[i][(v >> 24) & 7], div = (v & 31) + 1;
        if (!mhz || (mhz * 1000000u) % div || (i && !(v >> 31))) return 0;
        config.fabric[i] = v; config.fabric_hz[i] = mhz * 1000000u / div;
    }
    return 1;
}

static int configure(unsigned start18)
{
    /* SD0's owner token in the clock, rail and pin providers ("SD00READ"): a constant, distinct from the board's other
     * owners (include/a733_board.h). The handoff identity is this boot's generation. */
    const uint64_t owner = UINT64_C(0x5344303052454145), generation = os_boot()->generation | 1;
    const uint64_t start = now_us();
    if (start == UINT64_MAX) return 0;
    /* The identification's own bound (sd_hw.h derives it from the SD specification's timeouts); every later request
     * has its own attempt deadline (sd_attempt_deadline), and the OS runs until it is stopped. */
    config = (struct a733_mmc_platform_config){.owner = owner, .handoff = generation, .topology = generation ^ owner,
        .deadline_us = start + OS_SD_IDENTIFY_US, .kind = SUNXI_MMC_SD,
        .voltage_mask = 0x00300000, .sd_profile = SUNXI_MMC_SD_UHS_SDR104, .start_1v8 = (uint8_t)start18, .dma = descriptors, .dma_slots = descriptor_slots,
        .write_dma_segment = SUNXI_MMC_BLOCK_BYTES,
        /* Board description: CLDO5 supplies VCC18-PF for 1.8 V signalling (docs/clock-audit.md), so the PF bank's supply is switchable. */
        .pf_switchable = 1};
    if (!config.topology || !fabric()) return 0;
    /* The pins carry whatever the ROM and the runner left; the provider replaces that state. */
    for (unsigned i = 0; i < 7; ++i) {
        struct a733_pin_fields f;
        if (!a733_pin_fields_banked(A733_PIN_F, i, &f)) return 0;
        config.expected[i] = (struct a733_pin_config){(uint8_t)((*(volatile uint32_t *)f.mux_address >> f.mux_shift) & 15u),
            (uint8_t)((*(volatile uint32_t *)f.pull_address >> f.pull_shift) & 3u),
            (uint8_t)((*(volatile uint32_t *)f.drive_address >> f.drive_shift) & 15u)};
    }
    /* 20 mA (code 1) on all six pins. The board kernel's strengths (sun60iw2p1.dtsi sdc0_pins_a/b and _f/_g: the clock at 30 mA, command and data at 10 mA) were tried on 3-3 and did
     * not change the write fault (docs/sd-card.md); the 3.3 V high-speed writes that pass on 3-1 were made with these. */
    for (unsigned i = 0; i < 6; ++i) config.desired[i] = (struct a733_pin_config){2, 1, 1};
    config.desired[6] = (struct a733_pin_config){0, 1, 1};
    a733_clock_mask_t scopes;
    return a733_mmc_platform_scopes(&config, &scopes);
}

/* The bus speed mode the card runs and every step the owner took, for the application's report (ss_storage_mode). [0] bit 0 valid, 7:4 the card timing
 * (3 SDR104, 2 SDR50, 1 SDR25 or high speed, 0 SDR12 or default speed), 8 the card signals 1.8 V, 15:12 the UHS-I outcome (sunxi_mmc_uhs_outcome), 23:20 the mode
 * steps taken (all, including the restarts of the recovery), 31:28 the ceiling, 32 the card was re-entered at 1.8 V without CMD11, 36 the owner opened the platform
 * a second time because the card was found at 1.8 V, 47:40 the recovery restarts; [1] the card clock in Hz; [2] bits 7:0 the sample delay, 15:8 the window start,
 * 23:16 its width, 31:24 the group 1 support bits, 32 S18A, 55:48 the 200 MHz sweep start, 62:56 its width and 63 sweep complete; [3] the first four mode log entries, one byte each (from | to << 2 | reason << 4); [4] the first two faults the recovery acted on (os_sd_fault_events: error, protocol step, interrupt status). */
uint64_t os_sd_mode[5];
static unsigned reopened, restarts, busy_total;
static void record_mode(void)
{
    const struct sunxi_mmc_card *c = &platform.core.card;
    uint64_t log = 0;
    for (unsigned i = 0; i < 4 && i < c->mode_steps && i < SUNXI_MMC_MODE_LOG; ++i)
        log |= (uint64_t)((c->mode_log[i].from & 3u) | (c->mode_log[i].to & 3u) << 2 | (c->mode_log[i].reason & 15u) << 4) << (8 * i);
    os_sd_mode[1] = c->card_hz;
    os_sd_mode[2] = (uint64_t)c->sample_delay | (uint64_t)c->tuning_start << 8 | (uint64_t)c->tuning_width << 16 | (uint64_t)c->group1_support << 24 |
                    (uint64_t)(c->ocr >> 24 & 1u) << 32 | os_sd_busy_field(busy_total) |
                    (uint64_t)c->tuning_200_start << 48 | (uint64_t)c->tuning_200_width << 56 |
                    (uint64_t)c->tuning_200_attempted << 63;
    os_sd_mode[3] = log | os_sd_fault_blocks(c);
    os_sd_mode[4] = os_sd_fault_events(c);
    os_sd_mode[0] = 1u | (uint64_t)(c->timing & 3u) << 4 | (uint64_t)(c->signal_1v8 ? 1u : 0u) << 8 | (uint64_t)(c->uhs_outcome & 15u) << 12 |
                    (uint64_t)(c->mode_steps & 15u) << 20 | (uint64_t)(c->ceiling & 15u) << 28 | (uint64_t)(c->reentered ? 1u : 0u) << 32 |
                    (uint64_t)(reopened & 1u) << 36 | (uint64_t)(restarts & 255u) << 40;
}
/* The rule of docs/sd-card.md for a card that was identified at 3.3 V: S18A clear with SDR50 or SDR104 in the group 1 support field (bits 2 and 3
 * of status byte 13) is a card that already signals 1.8 V, as the 3.3 V host in front of 3-3's card measured; a card without UHS-I reports functions 2 to 4 as 0. */
static int found_at_1v8(void)
{
    return sunxi_mmc_card_found_at_1v8(&platform.core.card);
}
static unsigned saved_aux; static uint64_t saved_where;   /* where the last write fault stopped, kept across the restart that discards the core's result */
static uint64_t first_fault_detail; static unsigned first_fault_piece, first_fault_idst;       /* the core's error, protocol step and interrupt status at the first failed request (apps/os/sd_note.h), kept for the failure record */

/* --- completion by interrupt ------------------------------------------------------------------------------------------ */
/* SMHC0 is GIC SPI 161, INTID 193, level high (board kernel sun60iw2p1.dtsi, sdc0). The route is emitted with the image's
 * routes (apps/os/image-tables.c). The handler follows the board kernel's sunxi_mmc_irq (sunxi-mmc.c:1271): read the
 * masked status, accumulate it, write the same bits back to the raw status to acknowledge, wake the waiter. The core arms
 * the mask per command, so nothing asserts while the card is idle; IDST stays with the core (the IDMAC interrupts are off). */
static TaskHandle_t owner_task;
static _Atomic uint32_t irq_bits;
static volatile int irq_live;
static _Atomic uint32_t irq_entry_count[8], irq_stray_count;
/* SMHC0 is GIC SPI 161 (INTID 193). The platform core wants it masked from the open on (a733_mmc_platform.c: masked()), so the owner masks
 * it before the platform's baseline check and unmasks it only once irq completion is on; the route table enables it at boot. */
static const struct gicv3_spi sd_gic = {0x03400000u, 193u};
void os_sd_irq(void)
{
    atomic_fetch_add_explicit(&irq_entry_count[portGET_CORE_ID() & 7u], 1, memory_order_relaxed);
    if (!irq_live) {                                       /* not ours to serve yet: mask the source, never leave a level line unserved */
        atomic_fetch_add_explicit(&irq_stray_count, 1, memory_order_relaxed);
        (void)gicv3_spi_mask(&sd_gic);
        return;
    }
    uint32_t mista = *(volatile uint32_t *)(uintptr_t)(SMHC0 + 0x34);
    if (!mista) return;
    atomic_fetch_or_explicit(&irq_bits, mista, memory_order_release);
    *(volatile uint32_t *)(uintptr_t)(SMHC0 + 0x38) = mista;
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(owner_task, &woken);
    portYIELD_FROM_ISR(woken);
}
/* Mask INTID 193 in the distributor and wait, bounded, until it reports masked. */
/* INTID 193 as the distributor holds it: bit 0 enabled, bit 1 pending, bit 2 active (words 6 of GICD_ISENABLER, ISPENDR, ISACTIVER). */
static uint32_t sd_irq_state(void)
{
    const uintptr_t gicd = 0x03400000u;
    uint32_t e = *(volatile uint32_t *)(gicd + 0x118), p = *(volatile uint32_t *)(gicd + 0x218), a = *(volatile uint32_t *)(gicd + 0x318);
    return (e >> 1 & 1u) | (p >> 1 & 1u) << 1 | (a >> 1 & 1u) << 2;
}
static int sd_irq_mask_settled(uint64_t *until)
{
    if(!cleanup_time_left(until))return 0;
    if (!os_sd_diag[0]) os_sd_diag[2] = sd_irq_state() | (uint64_t)atomic_load_explicit(&irq_stray_count, memory_order_relaxed) << 8;     /* before the mask */
    if (!gicv3_spi_mask(&sd_gic)) return 0;
    for (unsigned tries = 0; tries < GIC_TRIES; ++tries) {
        if(!cleanup_time_left(until))return 0;
        int r = gicv3_spi_masked(&sd_gic);
        /* gicv3_spi_masked answers 1 only when no handler is still active: the owner may run on another core than the
         * handler (A733_SMP_SERVICE_MASK) and reconfigures the controller only after the handler has returned. */
        if (r) {
            if (!cleanup_time_left(until)) return 0;
            /* A level interrupt that fired while the source was unserved leaves its pending bit set; the platform wants none it cannot
             * explain. With the source masked the owner may clear a stale one (GICD_ICPENDR, word 6); a line still asserted stays pending
             * and the platform's baseline then refuses, which the note shows. */
            if (r > 0 && (sd_irq_state() & 2u)) *(volatile uint32_t *)(0x03400000u + 0x298) = 2u;
            if (!os_sd_diag[0]) os_sd_diag[3] = sd_irq_state();                                 /* after the mask has settled */
            return r > 0;
        }
        cleanup_pause(until);
    }
    return 0;
}
static uint32_t irq_taken(void *unused) { (void)unused; return atomic_exchange_explicit(&irq_bits, 0, memory_order_acquire); }
static int irq_owner_on;       /* the owner has switched on completion by interrupt (os_sd_open_owner) */
/* A restart needs the interrupt masked and the platform out of irq mode; both are put back after it. */
static int irq_suspend(void)
{
    if (!irq_owner_on) return 1;
    irq_live = 0;
    uint64_t until = OS_NO_DEADLINE_US;
    return sd_irq_mask_settled(&until) && a733_mmc_platform_irq(&platform, 0);
}
static int irq_resume(void)
{
    if (!irq_owner_on) return 1;
    if (!a733_mmc_platform_irq(&platform, 1)) return 0;
    irq_live = 1;
    for (unsigned tries = 0; tries < GIC_TRIES; ++tries) {
        if(!sd_admission()||!sd_time_left(OS_NO_DEADLINE_US)){irq_live=0;return 0;}
        int r = gicv3_spi_rearm(&sd_gic);
        if (r < 0) { irq_live = 0; return 0; }
        if (r) return 1;
        sd_pause();
    }
    irq_live = 0; return 0;
}


/* A failed restart or an uncollected DMA read leaves the session unsafe
 * for further I/O. Only a proven close can release the DMA memory. */
static void retire_media(void)
{
    bounds.state = A733_BOUNDS_CLOSED;
    atomic_store_explicit(&write_policy, SD_MEDIA_RETIRED, memory_order_release);
}
/* A recovery that did not complete (stages 37 to 40) leaves the fault that began it: os_sd_diag[1] is the core's error, protocol step and interrupt status at the first failed
 * request, and os_sd_diag[2] the platform's result in 2:0, its fault flag and the rest as sd_note.h os_sd_recover_aux lays them out, for the record's aux field. */
static int recover_fail(unsigned stage, enum a733_mmc_platform_result r)
{
    retire_media();
    int rc = DIAG(stage, first_fault_detail);
    os_sd_diag[2] = os_sd_recover_aux((unsigned)r, platform.fault ? 1u : 0u, (board_live_refusal() >> 28) & 7u, now_us() >= OS_NO_DEADLINE_US ? 1u : 0u,
                                      first_fault_piece, first_fault_idst, r != A733_MMC_PENDING && r != A733_MMC_BUSY);
    return rc;
}
/* A failed read the platform can recover (A733_MMC_ERROR): identify again, which tunes again, or step the mode down (a733_mmc_platform_recover). Blocking, in the owner. */
static int recover_blocking(void)
{
    const unsigned char previous = atomic_load_explicit(&write_policy, memory_order_relaxed);
    if(!sd_admission()||previous==SD_MEDIA_RETIRED)return 0;
    /* The owner suspends writes until recovery confirms this session's card and rearms interrupts. */
    atomic_store_explicit(&write_policy, SD_WRITE_DENIED, memory_order_release);
    const struct a733_bench_sd_write expected = previous == SD_WRITE_BENCH ? os_boot()->bench_sd_write :
        (struct a733_bench_sd_write){.cid = {card.cid[0], card.cid[1], card.cid[2], card.cid[3]}, .sectors = card.sectors};
    const unsigned sector_addressed = card.sector_addressed;
    enum a733_mmc_platform_result r;
    if (!first_fault_detail) { first_fault_detail = os_sd_first_fault(&platform.core); first_fault_piece = sunxi_mmc_piece_class(platform.core.write_request.blocks); first_fault_idst = sunxi_mmc_idst4(platform.core.result.dma_status); }
    saved_where = os_sd_where_detail(&platform.core, platform.core.card.timing); saved_aux = (unsigned)os_sd_where_aux(&platform.core);
    if (!irq_suspend()) return recover_fail(37, A733_MMC_ERROR);
    uint64_t deadline = sd_attempt_deadline(OS_SD_RECOVER_US);
    do {
        if(!sd_admission()||!sd_time_left(deadline))return recover_fail(37,A733_MMC_ERROR);
        r=a733_mmc_platform_recover(&platform,deadline);
        if(r==A733_MMC_BUSY)sd_pause();
    } while(r==A733_MMC_BUSY&&board_live(NULL));
    if (r != A733_MMC_PENDING) return recover_fail(37, r);
    ++restarts;
    for (;;) {
        uint64_t wake = now_us();
        for (;;) {
            if(!sd_admission()||!sd_time_left(deadline))return recover_fail(38,A733_MMC_ERROR);
            r = a733_mmc_platform_poll(&platform);
            if (r != A733_MMC_PENDING && r != A733_MMC_BUSY) break;
            if (now_us() - wake >= 1000 || !board_live(NULL)) break;
        }
        if (r == A733_MMC_READY) break;
        if ((r != A733_MMC_PENDING && r != A733_MMC_BUSY) || !board_live(NULL) || now_us() >= OS_NO_DEADLINE_US) return recover_fail(38, r);
        sd_pause();
    }
    do {
        if(!sd_admission()||!sd_time_left(deadline))return recover_fail(39,A733_MMC_ERROR);
        r=a733_mmc_platform_card(&platform,&card,sd_deadline(deadline));
        if(r==A733_MMC_BUSY)sd_pause();
    } while(r==A733_MMC_BUSY&&board_live(NULL));
    if (r != A733_MMC_READY) return recover_fail(39, r);
    /* A stop can arrive while the platform checks presence and takes the
     * register lock. Recheck before publishing the mode or resuming IRQs. */
    if (!sd_admission() || !sd_time_left(deadline)) return recover_fail(39, A733_MMC_ERROR);
    if (!card.sectors || card.sectors != expected.sectors || card.sector_addressed != sector_addressed ||
        memcmp(expected.cid, card.cid, sizeof expected.cid)) return recover_fail(39, A733_MMC_INVALID);
    record_mode();
    if (!irq_resume()) return recover_fail(40, r);
    atomic_store_explicit(&write_policy, previous, memory_order_release);
    return 1;
}
/* One request at a time into dma, to completion or failure. */
static enum a733_mmc_platform_result drive_platform(uint64_t deadline, uint32_t recheck_us, uint32_t write_blocks);
static uint32_t recheck_for(uint32_t blocks, int write);
static int read_blocking(uint64_t sector, uint32_t count, uint8_t *dma)
{
    enum a733_mmc_platform_result r;
    uint64_t deadline;
    for (unsigned attempt = 0;; ++attempt) {
        deadline=sd_attempt_deadline(read_attempt_us(count, SUNXI_MMC_BLOCK_BYTES));
        do {
            if(!sd_admission()||!sd_time_left(deadline))return DIAG(30,PLATX(A733_MMC_ERROR));
            r=a733_mmc_platform_read(&platform,sector,count,dma,count*512u,sd_deadline(deadline));
        } while(r==A733_MMC_BUSY&&board_live(NULL));
        /* The core borrows the bounce buffer before its final time check. */
        if (r == A733_MMC_RETAINED) retire_media();
        if (r != A733_MMC_PENDING) return DIAG(30, PLATX(r));
        r = drive_platform(deadline, recheck_for(count, 0), 0);
        if (r == A733_MMC_ERROR && attempt < A733_MMC_RECOVERIES && recover_blocking()) continue;      /* identify again or step down, then the same request again */
        break;
    }
    if (r != A733_MMC_COMPLETE) {
        /* A stop can deny recovery before the first restart. */
        retire_media();
        return DIAG(31, PLATX(r));
    }
    do {
        if (!sd_time_left(deadline)) { r = A733_MMC_ERROR; break; }
        r=a733_mmc_platform_take(&platform,&result,sd_deadline(deadline));
    } while(r==A733_MMC_BUSY);
    if (r == A733_MMC_READY && result.error == SUNXI_MMC_OK && result.received == count * 512u) return 1;
    retire_media();
    return DIAG(32, PLATX(r));
}
static int sd_read(void *unused, uint64_t sector, uint32_t count, uint8_t *out)
{
    (void)unused;
    if (media_retired() || !out || !count || count > OS_SD_READ_SECTORS ||
        sector >= card.sectors || count > card.sectors - sector) return 0;
    uint8_t *dma = buffers + SD_BOUNCE_BUFFER * buffer_bytes;
    if (!read_blocking(sector, count, dma)) return 0;
    memcpy(out, dma, (size_t)count * 512u);
    return 1;
}
/* The open's milestones in the boot log (include/sunstone_log.h; docs/designs/card-boot.md, "The boot timeline records
 * each handover"), between the OS's readiness and "volume mounted": the PMIC wait passed, a card found still at 1.8 V,
 * the first CMD19 of the tuning sweep, and the card identified, tuned and ready for reads. Weak: the host checks of the
 * binding link no log. */
extern void os_log_milestone(const char *event) __attribute__((weak));
static void open_milestone(const char *event){if(os_log_milestone)os_log_milestone(event);}
/* There is one permanent SD owner. The two exchanges order registration
 * against publication. Either the opener acquires the published state or
 * the PMIC task sees its handle and signals the pending wait. */
static _Atomic(TaskHandle_t) pmic_waiter;
void os_sd_pmic_ready(void)
{
    TaskHandle_t waiter = atomic_exchange_explicit(&pmic_waiter, NULL, memory_order_acq_rel);
    if (waiter) xTaskNotifyGive(waiter);
}
static int sd_wait_pmic(uint64_t *elapsed_ms)
{
    if (atomic_load_explicit(&providers.shared.pmic_ready, memory_order_acquire)) return 1;
    const uint64_t start = now_us();
    const uint64_t deadline = sd_attempt_deadline(OS_SD_PMIC_WAIT_US);
    int ready = 0;
    atomic_exchange_explicit(&pmic_waiter, xTaskGetCurrentTaskHandle(), memory_order_acq_rel);
    while (sd_admission() && board_live(NULL)) {
        if (atomic_load_explicit(&providers.shared.pmic_ready, memory_order_acquire)) {
            ready = 1;
            break;
        }
        const uint64_t until = sd_deadline(deadline);
        if (now_us() >= until || sunstone_deadline_wait_until(until) == SUNSTONE_DEADLINE_ERROR) break;
    }
    atomic_store_explicit(&pmic_waiter, NULL, memory_order_release);
    if (!ready) *elapsed_ms = (now_us() - start) / 1000u;
    return ready;
}
/* Runs in the SD0 owner task, which becomes the platform's owner task. */
const struct os_sd_device *os_sd_open_owner_device(void)
{
    if (opened) return DIAGP(1, opened);
    /* The PMIC service must be up before the SD rail can be leased. */
    uint64_t pmic_ms = 0;
    if (!sd_wait_pmic(&pmic_ms)) return DIAGP(2, pmic_ms);
    struct device_memory_extent extent;
    open_milestone("card open started");
    /* Preserve the staging span with one IDMAC completion per write block. */
    const size_t descriptor_bytes = (OS_SD_SECTORS + 1u) * SUNXI_SMHC_DMA_DESCRIPTOR_BYTES;
    const size_t pool_bytes = (descriptor_bytes + DEVICE_MEMORY_PAGE - 1) & ~(size_t)(DEVICE_MEMORY_PAGE - 1);
    /* IDMAC encodes the descriptor table's address in 32 bits at four-byte granularity. */
    if ((!descriptor_pool.initialized &&
         !os_device_pool_init(&descriptor_pool, pool_bytes, 1, DEVICE_MEMORY_NON_CACHEABLE, UINT64_C(1) << 34)) ||
        !device_memory_acquire(&descriptor_pool, UINT64_C(0x53443044), descriptor_bytes,
                               &descriptor_lease, &extent)) return DIAGP(3, 0);
    descriptors = (volatile struct sunxi_mmc_dma_descriptor *)extent.cpu;
    descriptor_slots = descriptor_bytes / sizeof *descriptors;
    buffer_bytes = (size_t)sunxi_mmc_dma_write_blocks(descriptor_slots, SUNXI_MMC_BLOCK_BYTES) * SUNXI_MMC_BLOCK_BYTES;
    buffers = os_owner_memory_below(OS_SD_STAGING_BYTES, 64, OS_MEMORY_CACHED,
                                    UINT64_C(1) << 34);
    if (!buffers) {
        if (device_memory_release(&descriptor_pool, descriptor_lease) == 1) descriptor_lease = (struct device_memory_lease){0};
        return DIAGP(3, 1);
    }
    uint64_t until = OS_NO_DEADLINE_US;
    if (!sd_irq_mask_settled(&until)) return DIAGP(12, 0);        /* the platform baseline requires INTID 193 masked */
    for (unsigned start18 = 0;; start18 = 1) {
        if(!sd_admission())return DIAGP(4,0);
        if (!configure(start18)) return DIAGP(4, 0);
        if (!a733_mmc_platform_native_init_selected(&native, &providers.shared.locks, xTaskGetCurrentTaskHandle(), SUNXI_MMC_SD,
                A733_MMC_EMMC_SDC2, admit, &platform)) return DIAGP(5, 0);
        native.operations.dma_sync = dma_sync;
        uint64_t init_report = a733_mmc_platform_init_report(&platform, &config, &native.operations,
                &native, &providers.shared.clocks, &providers.shared.pins, &providers.shared.rails, &providers.shared.pmic);
        if (init_report) return DIAGP(6, init_report);
        opened = 1;
        /* Identification waits for what ends each step (docs/sd-card.md, "Waiting in the open"). Once the core runs, it names its wait:
         * none while a command is on the bus, which ends within the card's access time, so the next poll follows at once, after any ready
         * owner of this priority on this core; or a timer for a hold or a poll interval (CMD0's hold, ACMD41's interval, a busy card, a
         * tuning recovery), which the owner sleeps out. The interrupt is not armed until the card is ready. Before the core runs, and while
         * the platform waits for another owner, the owner polls for up to a millisecond per wake and pauses, so that the PMIC task can
         * answer. */
        for (uint64_t wake = now_us();;) {
            enum a733_mmc_platform_result r = A733_MMC_ERROR;
            if (sd_admission() && sd_time_left(config.deadline_us)) r = a733_mmc_platform_poll(&platform);
            if (r == A733_MMC_READY) break;
            if ((r != A733_MMC_PENDING && r != A733_MMC_BUSY) || !board_live(NULL)) {
                retain_platform(until);
                if (!reopened) memcpy(os_sd_bank_first, platform.bank_raw, sizeof os_sd_bank_first);
                memcpy(os_sd_bank_reopen, reopened ? platform.bank_raw : (const uint32_t[3]){0}, sizeof os_sd_bank_reopen);
                return DIAGP(7, PLAT(r) | (uint64_t)platform.enter_obs << 40);   /* bits 47:40: what stage ENTER_1V8 found (a733_mmc_platform.h) */
            }
            static unsigned tuning_logged;   /* the boot log dates the first CMD19 sweep, which ends at "card identified" */
            if (platform.core.tuning && !tuning_logged) { tuning_logged = 1; open_milestone("card tuning started"); }
            uint32_t us = 0;
            const int command = r == A733_MMC_PENDING && platform.core.state == SUNXI_MMC_IDENTIFY;
            if (command && sunxi_mmc_wait_hint(&platform.core, &us) == SUNXI_MMC_WAIT_TIMER) sd_sleep(us);
            else if (!command && now_us() - wake >= 1000) sd_pause();
            else { taskYIELD(); continue; }
            wake = now_us();
        }
        enum a733_mmc_platform_result r;
        do {
            if(!sd_admission()||!sd_time_left(config.deadline_us)){r=A733_MMC_ERROR;break;}
            r=a733_mmc_platform_card(&platform,&card,sd_deadline(config.deadline_us));
            if(r==A733_MMC_BUSY)sd_pause();
        } while(r==A733_MMC_BUSY&&board_live(NULL));
        if (r != A733_MMC_READY || !card.sectors) { retain_platform(until); return DIAGP(8, PLAT(r)); }
        if (start18 || !found_at_1v8()) break;
        open_milestone("card reopening at 1.8 V");
        /* The card was identified at 3.3 V but already signals 1.8 V (the rule above): one read so that the platform may close, close it with the bank at 3.3 V,
         * and open it again with the bank moved to 1.8 V first and the card re-entered with no CMD11, the lifetime proven on 3-3. */
        static uint8_t scratch[512];
        if (!sd_read(NULL, 0, 1, scratch)) { retain_platform(until); return DIAGP(41, 0); }
        enum a733_mmc_platform_result c = close_platform(until);
        if (c != A733_MMC_CLOSED) return DIAGP(42, PLAT(c));
        memcpy(os_sd_bank_first, platform.bank_raw, sizeof os_sd_bank_first);   /* the bank as the first open found it, kept across the reopen */
        memset(&platform, 0, sizeof platform); memset(&native, 0, sizeof native); memset(&card, 0, sizeof card);
        opened = 0; reopened = 1;
    }
    /* The bank as the open that reached READY found it, kept on a pass as on a failure. */
    memcpy(reopened ? os_sd_bank_reopen : os_sd_bank_first, platform.bank_raw, sizeof os_sd_bank_first);
    os_sd_pf_open = platform.pf_found; os_sd_pf_closed = 0;
    record_mode();
    open_milestone("card identified");
    device = (struct os_sd_device){
        .sync = {NULL, sd_read, card.sectors},
        .buffer_sectors = (uint32_t)(buffer_bytes / 512u),
    };
    return &device;
}

_Static_assert(OS_SD_RECOVERIES == A733_MMC_RECOVERIES,
               "the request terms in sd_hw.h are this file's constants");
/* The bound fence and the one being bound: the bounds object keeps a pointer to its blob and re-hashes it on every use. */
static uint8_t fence_blob[2][A733_STORAGE_FENCE_BYTES]; static unsigned fence_current;

/* The wait loop: poll, then sleep on the interrupt or a one-shot timer, as the core's hint says. */
struct drive {
    enum a733_mmc_platform_result r;
    uint32_t write_bytes, observed_bytes;
    int stopped;
};
static int dr_poll(void *c)
{
    struct drive *d = c;
    if(!sd_time_left(OS_NO_DEADLINE_US)){d->r=A733_MMC_ERROR;return 1;}
    d->r = a733_mmc_platform_poll(&platform);
    if (d->write_bytes && !d->stopped && (d->r == A733_MMC_PENDING || d->r == A733_MMC_COMPLETE)) {
        const struct sunxi_mmc_result *result = &platform.core.result;
        if (result->submitted) {
            d->stopped = 1;
            os_sd_write_progress(OS_SD_WRITE_STOP_US + OS_SD_PAUSE_US);
        } else if (result->transferred_bytes > d->observed_bytes) {
            d->observed_bytes = result->transferred_bytes;
            uint64_t allowance = OS_SD_WRITE_PROGRESS_US;
            if (d->observed_bytes == d->write_bytes)
                allowance += OS_SD_WRITE_STOP_US;
            os_sd_write_progress(allowance);
        }
    }
    return d->r != A733_MMC_PENDING && d->r != A733_MMC_BUSY;
}
/* Observe returned write descriptors before the per-block busy allowance
 * expires, even if no command-completion interrupt has arrived. */
static uint32_t recheck_for(uint32_t blocks, int write)
{
    return write ? OS_SD_WRITE_RECHECK_US : (uint32_t)(read_attempt_us(blocks, SUNXI_MMC_BLOCK_BYTES) / 2u);
}
static volatile enum sunxi_mmc_wait last_hint;
static _Atomic uint64_t recheck_count;
static enum sunxi_mmc_wait dr_hint(void *c, uint32_t *us) { (void)c; return last_hint = sunxi_mmc_wait_hint(&platform.core, us); }
static uint64_t dr_now(void *c) { (void)c; return now_us(); }
static _Atomic uint64_t sleep_us, sleep_count;
static void dr_sleep(void *c, uint64_t until)
{
    (void)c;
    uint64_t from = now_us();
    if(!sd_time_left(until))return;
    uint64_t attempt = platform.core.deadline_us;
    if (last_hint == SUNXI_MMC_WAIT_IRQ && attempt > from && attempt - from > OS_SD_PAUSE_US &&
        until >= attempt - OS_SD_PAUSE_US) until = attempt - OS_SD_PAUSE_US;
    int woke = sunstone_deadline_wait_until(sd_deadline(until));
    if (last_hint == SUNXI_MMC_WAIT_IRQ && woke != SUNSTONE_DEADLINE_NOTIFIED) atomic_fetch_add(&recheck_count, 1);   /* the timer ended an interrupt wait */
    atomic_fetch_add(&sleep_us, now_us() - from);
    atomic_fetch_add(&sleep_count, 1);
}
static uint64_t hw_owner_sleep_us(void) { return atomic_load(&sleep_us); }
static uint64_t hw_owner_wakes(void) { return atomic_load(&sleep_count); }
static void hw_irq_counts(uint32_t entries[8], uint32_t *stray, uint32_t *recheck)
{
    *recheck = (uint32_t)atomic_load(&recheck_count);
    for (unsigned c = 0; c < 8; ++c) entries[c] = atomic_load(&irq_entry_count[c]);
    *stray = atomic_load(&irq_stray_count);
}
static int dr_live(void *c) { (void)c; return sd_time_left(OS_NO_DEADLINE_US)&&board_live(NULL); }
static struct storage_wait_ops drive_operations(struct drive *d, uint32_t recheck_us)
{
    return (struct storage_wait_ops){
        .context = d,
        .poll = dr_poll,
        .hint = dr_hint,
        .now_us = dr_now,
        .sleep_until = dr_sleep,
        .live = dr_live,
        .recheck_us = recheck_us,
    };
}
static enum a733_mmc_platform_result drive_platform(uint64_t deadline, uint32_t recheck_us, uint32_t write_blocks)
{
    struct drive d = {.r = A733_MMC_PENDING, .write_bytes = write_blocks * SUNXI_MMC_BLOCK_BYTES};
    const struct storage_wait_ops ops = drive_operations(&d, recheck_us);
    if(storage_wait_run(&ops,sd_deadline(deadline))<0)d.r=A733_MMC_ERROR;
    return d.r;
}
static int hw_live(void) { return !media_retired() && board_live(NULL); }
/* SD Status (SD Physical Layer 9.10, section 4.10.2.9). FAT32 splits writes at the active
 * mode's allocation unit. Boot slots must stay separate across changes of bus mode. */
static int hw_allocation_unit(uint32_t *sectors, uint32_t *boot_unit)
{
    static uint8_t status[SUNXI_MMC_SD_STATUS_BYTES] __attribute__((aligned(64)));
    if (media_retired()) return 0;
    enum a733_mmc_platform_result r;
    uint64_t deadline=sd_attempt_deadline(read_attempt_us(1, SUNXI_MMC_SD_STATUS_BYTES));
    do {
        if(!sd_admission()||!sd_time_left(deadline))return 0;
        r=a733_mmc_platform_sd_status(&platform,status,sd_deadline(deadline));
    } while(r==A733_MMC_BUSY&&board_live(NULL));
    if (r != A733_MMC_PENDING) return 0;
    r = drive_platform(deadline, recheck_for(1, 0), 0);
    if (r != A733_MMC_COMPLETE) return DIAG(35, PLATX(r));
    do {
        if(!sd_time_left(deadline))return DIAG(36,PLATX(A733_MMC_ERROR));
        r=a733_mmc_platform_take(&platform,&result,sd_deadline(deadline));
    } while(r==A733_MMC_BUSY);
    if (r != A733_MMC_READY || result.error != SUNXI_MMC_OK || result.received != SUNXI_MMC_SD_STATUS_BYTES) return DIAG(36, PLATX(r));
    const uint32_t au = sunxi_mmc_au_sectors(status, 0), uhs = sunxi_mmc_au_sectors(status, 1);
    *sectors = platform.core.card.signal_1v8 ? uhs : au;
    *boot_unit = au > uhs ? au : uhs;
    return 1;
}
/* Bind the write path to the card's fence. The blob is copied into this unit's memory first. The checks are the bounds
 * object's: a well-formed fence blob, for the card in the slot (its CID), bound once to this platform. Stages 20 to 25
 * name the refusal for the owner's note. */
static int hw_fence(const uint8_t *blob, size_t bytes)
{
    /* Reading the MBR can reidentify the card and revoke the boot's proof. */
    if (!hw_write_admitted()) return DIAG(25, 0);
    if (!blob || !bytes || bytes > sizeof fence_blob[0] || bounds.state != A733_BOUNDS_EMPTY || !card.sector_addressed)
        return DIAG(20, card.sector_addressed);
    memcpy(fence_blob[0], blob, bytes);
    if (!a733_storage_bounds_parse(&bounds, fence_blob[0], bytes)) return DIAG(22, bytes);
    /* a733_storage_bounds_verify re-reads backup sectors only for bounds that are not a fence, and refuses those without
     * a reader: the OS installs no read callback. */
    if (!a733_storage_bounds_verify(&bounds, NULL, NULL)) return DIAG(23, bounds.state);
    if (!a733_storage_bounds_card_is(&bounds, card.cid)) return DIAG(25, card.cid[3]);          /* a fence for another card: nothing is writable */
    if (!a733_mmc_platform_native_bind_bounds(&native, &platform, &bounds)) return DIAG(24, 0);
    return 1;
}
static int hw_fence_renew(const uint8_t *blob, size_t bytes)
{
    if (!hw_write_admitted()) return DIAG(25, 0);
    if (!blob || !bytes || bytes > sizeof fence_blob[0]) return DIAG(20, 0);
    const unsigned next = fence_current ^ 1u;
    memcpy(fence_blob[next], blob, bytes);
    if (!a733_storage_bounds_renew(&bounds, fence_blob[next], bytes)) return DIAG(22, bytes);
    fence_current = next;
    return 1;
}
/* The application's flush buffer: the FAT32 service flushes from here straight into the controller (one crossing of
 * memory per byte). It must be cacheable DRAM that the controller can reach, 64-byte aligned, and apart from the image's
 * own buffers. */
static int hw_set_write_region(uint8_t *base, size_t bytes)
{
    uintptr_t a = (uintptr_t)base, e = a + bytes;
    /* The region is application memory from the ledger (ss_memory_acquire), which lies from APP_REGION_FLOOR to the end of the installed memory, or a
     * manifest region in the window below it; memory_ok below requires the owner's own table to map every page of it writable and cacheable. The
     * controller's DMA address is 34 bits, which covers all installed memory. */
    if (write_region || !base || (a & 63u) || bytes < 4096 || (bytes & 511u) || e < a || a < UINT64_C(0x42200000) || e > APP_REGION_LIMIT) return 0;
    uintptr_t own[2][2] = {{(uintptr_t)buffers, OS_SD_STAGING_BYTES},
                           {(uintptr_t)descriptors, descriptor_slots * sizeof *descriptors}};
    for (unsigned i = 0; i < 2; ++i) if (a < own[i][0] + own[i][1] && own[i][0] < e) return 0;
    if (!memory_ok(a, bytes, 0xff, 3)) return 0;
    write_region = base; write_region_bytes = bytes;
    return 1;
}
static int release_write_region(uint8_t *base, size_t bytes)
{
    if (!base || write_region != base || write_region_bytes != bytes) return 0;
    write_region = NULL;
    write_region_bytes = 0;
    return 1;
}
static int in_region(const uint8_t *p, size_t bytes)
{
    uintptr_t a = (uintptr_t)p;
    return write_region && a >= (uintptr_t)write_region && a - (uintptr_t)write_region <= write_region_bytes && bytes <= write_region_bytes - (a - (uintptr_t)write_region);
}
/* Where a write stopped, for the failure record that survives the watchdog reset (the report does not): stage 33 or 34, the platform fields as for a refused request,
 * and what the report would have said. os_sd_diag[1] carries the core's error (3:0), its protocol step (9:4) and the low 16 bits of the controller's raw interrupt
 * status at the fault (25:10); os_sd_diag[2] the pieces written so far (12:0) and the bus timing in force (14:13; 3 SDR104, 2 SDR50, 1 SDR25 or high speed, 0 SDR12 or
 * default) for the record's 15-bit aux field (sd_owner.c); os_sd_diag[3] the failing piece's first sector. os_sd_write_pieces and os_sd_write_sectors count the pieces and
 * sectors that completed. The mode log (os_sd_mode) holds every step the recovery took. */
uint64_t os_sd_write_pieces, os_sd_write_sectors;
static int write_fail(unsigned stage, enum a733_mmc_platform_result r, uint64_t sector, uint32_t count)
{
    (void)count;
    const struct sunxi_mmc *c = &platform.core;
    int live = c->state == SUNXI_MMC_FAULT;       /* else the restart has replaced the core: the snapshot taken before it */
    int rc = DIAG(stage, live ? os_sd_where_detail(c, c->card.timing) : saved_where);
    if (os_sd_diag[0] == stage) os_sd_diag[2] = live ? os_sd_where_aux(c) : (uint64_t)saved_aux;     /* the first stop's record keeps its own aux: a recovery that failed wrote it, and this call runs after it */
    if (!os_sd_diag[3]) os_sd_diag[3] = sector;
    (void)r;
    return rc;
}
static int hw_write_piece(uint64_t sector, uint32_t count, const uint8_t *src)
{
    if (!sd_admission() || !count || count > buffer_bytes / 512u) return 0;
    size_t bytes = (size_t)count * 512u;
    const uint8_t *dma = src;
    if (!in_region(src, bytes) || ((uintptr_t)src & 63u)) {
        uint8_t *bounce = buffers + SD_BOUNCE_BUFFER * buffer_bytes;
        memcpy(bounce, src, bytes);
        dma = bounce;
    }
    struct sunxi_mmc_write_authority authority;
    a733_storage_bounds_authority(&bounds, &authority);
    enum a733_mmc_platform_result r;
    /* A recoverable error (a controller, card or timeout error, a CRC status error or a busy timeout among them) identifies the card again, which tunes again, and on
     * the second one in a row steps the mode down (a733_mmc_platform_recover); the same piece, the same sectors and data, is then written again, inside the same bounds. */
    for (unsigned attempt = 0;; ++attempt) {
        os_sd_write_progress(OS_SD_BOUND_WRITE_US);
        uint64_t transfer_us = sunxi_mmc_wire_us(card.card_hz, card.bus_width, count, SUNXI_MMC_BLOCK_BYTES);
        uint64_t deadline = sd_attempt_deadline((uint64_t)count * SUNXI_SD_WRITE_BUSY_US + OS_SD_WRITE_STOP_US + transfer_us);
        do {
            if(!sd_admission()||!sd_time_left(deadline))return write_fail(33,A733_MMC_ERROR,sector,count);
            r=a733_mmc_platform_write_dma(&platform,&authority,A733_BOUNDED_WRITE_TOKEN,sector,count,dma,sd_deadline(deadline));
        } while(r==A733_MMC_BUSY&&board_live(NULL));
        if (r != A733_MMC_PENDING) return write_fail(33, r, sector, count);
        r = drive_platform(deadline, recheck_for(count, 1), count);
        if (r == A733_MMC_ERROR && attempt < A733_MMC_RECOVERIES) {
            os_sd_write_progress(OS_SD_RECOVERY_US);
            if (recover_blocking()) continue;
        }
        break;
    }
    if (r != A733_MMC_COMPLETE) return write_fail(34, r, sector, count);
    do {
        if(!sd_time_left(OS_NO_DEADLINE_US))return write_fail(34,A733_MMC_ERROR,sector,count);
        r=a733_mmc_platform_take(&platform,&result,sd_deadline(OS_NO_DEADLINE_US));
    } while(r==A733_MMC_BUSY);
    int ok = r == A733_MMC_READY && result.error == SUNXI_MMC_OK && result.confirmed_blocks == count;
    if (ok) { ++os_sd_write_pieces; os_sd_write_sectors += count; }
    if (result.busy_timeouts) { busy_total += result.busy_timeouts; os_sd_mode[2] = (os_sd_mode[2] & ~(UINT64_C(255) << 40)) | os_sd_busy_field(busy_total); }
    return ok;
}
void os_sd_close_owner(void);
static int hw_closed(void){return atomic_load_explicit(&close_proven,memory_order_acquire)!=0;}
static struct os_sd_hw hw;
uint32_t os_sd_fault_order(void){return platform.fault_order;}
const struct os_sd_hw *os_sd_open_owner(void)
{
    /* Initial identification and mask waits use the same interruptible timer. */
    owner_task=xTaskGetCurrentTaskHandle();
    if(sunstone_deadline_register()!=1){(void)DIAG(9,0);return 0;}
    const struct os_sd_device *d = os_sd_open_owner_device();
    if (!d) return 0;
    /* The owner task sleeps on the controller interrupt and on one-shot timers (sunstone_deadline), never on the tick. */
    owner_task = xTaskGetCurrentTaskHandle();
    if (!sd_admission() || !sunxi_mmc_set_irq(&platform.core, irq_taken, NULL)) { (void)DIAG(9, 0); return 0; }
    if (!a733_mmc_platform_irq(&platform, 1)) { (void)DIAG(9, 1); return 0; }
    irq_live = 1; irq_owner_on = 1;
    int armed = 0;
    for (unsigned tries = 0; tries < GIC_TRIES && !armed; ++tries) {
        if(!sd_admission()||!sd_time_left(OS_NO_DEADLINE_US)){irq_live=0;return 0;}
        int r = gicv3_spi_rearm(&sd_gic);
        if (r < 0) { irq_live = 0; (void)DIAG(9, 2); return 0; }
        if (r) armed = 1; else sd_pause();
    }
    if (!armed) { irq_live = 0; (void)DIAG(9, 3); return 0; }
    open_write_policy();
    hw = (struct os_sd_hw){
        .device = d, .sectors = card.sectors, .sector_addressed = card.sector_addressed, .cid = card.cid,
        .allocation_unit = hw_allocation_unit,
        .write_admitted = hw_write_admitted,
        .fence = hw_fence,
        .fence_renew = hw_fence_renew,
        .write_piece = hw_write_piece,
        .live = hw_live,
        .set_write_region = hw_set_write_region,
        .owner_sleep_us = hw_owner_sleep_us,
        .owner_wakes = hw_owner_wakes,
        .irq_counts = hw_irq_counts,
        .close = os_sd_close_owner,
        .closed = hw_closed,
        .release_write_region = release_write_region,
    };
    return &hw;
}
void os_sd_close_owner(void)
{
    irq_live = 0; irq_owner_on = 0;
    uint64_t until = OS_NO_DEADLINE_US;
    if (!sd_irq_mask_settled(&until) || !a733_mmc_platform_irq(&platform, 0)) return;
    if (!opened || close_platform(until) != A733_MMC_CLOSED) return;
    if (descriptor_lease.pool && device_memory_release(&descriptor_pool, descriptor_lease)!=1) {
        return;
    }
    descriptor_lease=(struct device_memory_lease){0};opened=0;
    buffers = NULL;
    os_sd_pf_closed = (uint8_t)(8u | platform.pf_found);
    atomic_store_explicit(&close_proven,1,memory_order_release);
}
