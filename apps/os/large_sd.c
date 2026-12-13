/* The read-only SD0 binding for the OS large-region loader.
 * The loader owns the platform and its providers, identifies the card, enables
 * INTID 193 for DMA reads, then masks it and restores resources after its last
 * read. Controller completion wakes its task notification; register and card
 * holds use precise deadlines. SUNXI_MMC_READ_ONLY excludes write and erase
 * commands (checks/sd-read-only.py). A failure retains every uncertain resource.
 * The read-only interrupt composition awaits physical qualification. */
#include <sunstone_stack_callbacks.h>
#include "FreeRTOS.h"
#include "task.h"
#include "app_large.h"
#include "app_region.h"
#include "owner-memory.h"
#include "../board/application.h"
#include "../board/session.h"
#include "os.h"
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
#ifdef OS_SD_WRITE
#include "a733_storage_bounds.h"
#include "storage_wait.h"
/* A write-capable image: the read binding below is the shared setup of both images. sd_owner.c runs the one owner task,
 * so the two entry points get other names here and sd_owner.c supplies os_large_device() as a proxy for the loader. */
#endif

#define SMHC0 UINT32_C(0x04020000)
/* The write-capable open's wait for the PMIC service: 1 ms pauses. */
#define PMIC_PAUSES 10000u
#ifdef OS_SD_WRITE
/* The cap on the pauses of each wait for the distributor: the mask (sd_irq_mask_settled) and the re-arm (irq_resume,
 * os_sd_open_owner). */
#define GIC_TRIES 100u
/* The main task's bounds (sd_hw.h) are sums of these terms. */
_Static_assert(OS_SD_PMIC_PAUSES == PMIC_PAUSES && OS_SD_GIC_TRIES == GIC_TRIES, "the open's terms in sd_hw.h are this file's constants");
#endif
/* The initial busy retry cadence of sunxi_mmc.c:busy_wait, also used for
 * register conditions whose admitted interface supplies no notification. */
#define REGISTER_RECHECK_US 100u

extern void os_ssh_card_name_ready(const uint8_t *, size_t) __attribute__((weak));

/* True when the session lists a large region that the card loads (SS_EXTENT_LARGE): the PF bank must then be authorized at
 * boot. */
int os_large_sd_declared(void)
{
#ifdef OS_SD_WRITE
    return 1;                           /* a write-capable image always uses the card */
#else
    if (os_ssh_card_name_ready) return 1;
    size_t bytes = 0;
    const struct ss_large_region *r = os_session_extent(SS_EXTENT_LARGE, &bytes);
    for (size_t i = 0; r && i < bytes / sizeof(*r); ++i)
        if (!(r[i].flags & SS_LARGE_UNFILLED)) return 1;
    return 0;
#endif
}
/* PF0 to PF6 are SD0 and its card detect (apps/sd-read-probe/main.c). */
int os_large_sd_pins(struct a733_pin_handoff *pins)
{
    if (os_large_sd_declared()) pins->authorized[A733_PIN_F] |= UINT32_C(0x7f);
    return 1;
}

/* Two stream buffers and one shared read/write bounce buffer. */
enum { SD_BUFFER_COUNT = 3, SD_BOUNCE_BUFFER = 2 };
static uint8_t *buffers;
static size_t buffer_bytes, descriptor_slots;
static struct a733_mmc_platform_native native;
static struct a733_mmc_platform_config config;
static struct a733_mmc_platform platform;
static struct sunxi_mmc_card card;
static struct sunxi_mmc_result result;
static volatile struct sunxi_mmc_dma_descriptor *descriptors;
static struct device_memory_pool descriptor_pool;
static struct device_memory_lease descriptor_lease;
static struct os_large_device device;
static unsigned blocks_in_flight;
static int opened;
static atomic_uint close_proven;
#ifndef OS_SD_WRITE
/* A read-only image publishes the existing storage statistics after close. */
static _Atomic uint64_t read_started_us,read_closed_us,read_sleep_us,read_wakes,read_irq_recheck;
static _Atomic uint32_t read_owner_cores;
/* The interrupt-to-loader wake (struct ss_storage_owner_stats): os_sd_irq stamps its notification, and the loader times
 * a wait that the interrupt ended after the wait began. Only the loader writes the totals. */
static _Atomic uint64_t irq_notified_ticks;
static uint32_t read_wake_count,read_wake_max_ticks;
static uint64_t read_wake_sum_ticks;
static uint16_t read_wake_bins[SS_STORAGE_WAKE_BINS];
static inline uint64_t counter_ticks(void)
{
    uint64_t value;
    __asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(value) :: "memory");
    return value;
}
static int read_sleep_until(uint64_t until,enum sunxi_mmc_wait hint)
{
    const uint64_t from=sunstone_deadline_now_us(),from_ticks=counter_ticks();
    const int result=sunstone_deadline_wait_until(until);
    const uint64_t woke_ticks=counter_ticks(),notified=atomic_exchange_explicit(&irq_notified_ticks,0,memory_order_acquire);
    if(result==SUNSTONE_DEADLINE_NOTIFIED&&notified>from_ticks&&notified<=woke_ticks){
        const uint64_t ticks=woke_ticks-notified;
        const uint64_t bin=ticks/SS_STORAGE_WAKE_BIN_TICKS;
        ++read_wake_count;read_wake_sum_ticks+=ticks;
        if(ticks>read_wake_max_ticks)read_wake_max_ticks=ticks>UINT32_MAX?UINT32_MAX:(uint32_t)ticks;
        uint16_t *b=&read_wake_bins[bin<SS_STORAGE_WAKE_BINS?bin:SS_STORAGE_WAKE_BINS-1u];
        if(*b<UINT16_MAX)++*b;
    }
    atomic_fetch_add_explicit(&read_sleep_us,sunstone_deadline_now_us()-from,memory_order_relaxed);
    atomic_fetch_add_explicit(&read_wakes,1,memory_order_relaxed);
    if(hint==SUNXI_MMC_WAIT_IRQ&&result!=SUNSTONE_DEADLINE_NOTIFIED)
        atomic_fetch_add_explicit(&read_irq_recheck,1,memory_order_relaxed);
    return result;
}
#endif
#ifndef OS_SD_WRITE
enum { SD_UNOPENED, SD_OPENING, SD_OPEN, SD_CLOSED, SD_FAILED };
static atomic_uint storage_state;
static enum os_quiesce_result storage_quiesce_step(struct os_quiesce *q)
{
    unsigned state=SD_UNOPENED;
    if(atomic_compare_exchange_strong_explicit(&storage_state,&state,SD_CLOSED,memory_order_acq_rel,memory_order_acquire))
        return OS_QUIESCE_DONE;
    if(state==SD_CLOSED)return OS_QUIESCE_DONE;
    if(state==SD_FAILED){
        (void)os_quiesce_fault(q,SUNSTONE_CRUMB_FAIL_BOARD<<12|0x911,0,SUNSTONE_CRUMB_HERE());
        return OS_QUIESCE_FAULT;
    }
    return os_quiesce_result(q);             /* the loader finishes its current read and closes */
}
static struct os_quiesce storage_quiesce={.owner=OS_QUIESCE_STORAGE,
    .order=OS_QUIESCE_DEVICES,.step=storage_quiesce_step};
int os_sd_quiesce_register(void)
{
    SS_STACK_TARGET(os_quiesce.step, storage_quiesce_step);
    SS_STACK_TARGET(os_quiesce.expired, 0);
    return !os_large_sd_declared()||os_quiesce_register(&storage_quiesce);
}
#endif
#ifdef OS_SD_WRITE
static struct a733_storage_bounds bounds;
static uint8_t *write_region; static size_t write_region_bytes;
#endif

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
    uint64_t now = now_us(), limit = sd_deadline(config.lifetime_deadline_us);
    return now < limit && duration < limit - now ? now + duration : limit;
}

static uint64_t read_attempt_us(uint32_t blocks, uint32_t block_bytes)
{
    return SUNXI_SD_READ_ACCESS_US + OS_SD_PAUSE_US + sunxi_mmc_wire_us(card.card_hz, card.bus_width, blocks, block_bytes);
}
/* The card's own closing (apps/os/sd_owner.c os_sd_closing) where the SD0 owner serves writes; otherwise any stop. */
#ifdef OS_SD_WRITE
int os_sd_closing(void);
#endif
static int sd_closing(void)
{
#ifdef OS_SD_WRITE
    return os_sd_closing();
#else
    return os_stop_requested();
#endif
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
static void sd_pause(void)
{
#ifdef OS_SD_WRITE
    uint64_t until=sd_deadline(now_us()+1000u);
    if(now_us()<until)(void)sunstone_deadline_wait_until(until);
#else
    uint64_t now=now_us(),until=sd_deadline(now+REGISTER_RECHECK_US);
    if(now<until)(void)read_sleep_until(until,SUNXI_MMC_WAIT_NONE);
#endif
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
    return memory_ok((uintptr_t)buffers, SD_BUFFER_COUNT * buffer_bytes, 0xff, 3) &&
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
    uintptr_t start = (uintptr_t)b, base = (uintptr_t)buffers, size = SD_BUFFER_COUNT * buffer_bytes;
#ifdef OS_SD_WRITE
    if (write_region && start >= (uintptr_t)write_region && start <= (uintptr_t)write_region + write_region_bytes) {
        base = (uintptr_t)write_region; size = write_region_bytes;
    }
#endif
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
static const struct os_large_device *open_refused(unsigned stage,uint64_t detail)
{
    (void)DIAG(stage,detail);
#ifndef OS_SD_WRITE
    atomic_store_explicit(&storage_state,SD_FAILED,memory_order_release);
    (void)os_quiesce_fault(&storage_quiesce,SUNSTONE_CRUMB_FAIL_BOARD<<12|0x912,
        stage|((uint32_t)detail<<8),SUNSTONE_CRUMB_HERE());
#endif
    return NULL;
}
#define DIAGP(stage, detail) open_refused((stage),(uint64_t)(detail))
/* The three CCU words that the provider checks, and the rates they imply (apps/sd-read-probe/main.c). */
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
    const struct a733_board_session *s = &board.session;
    uint64_t owner = (s->lease ^ UINT64_C(0x5344303052454144)) | 1, generation = s->generation | 1;
    /* A distinct owner identity: not the PMIC's, the USB owners' or the platform's. */
    while (owner == s->pmic_owner || owner == s->usb0_owner || owner == s->typec_owner || owner == s->usb2_owner) owner += 2;
    uint64_t start = now_us();
    if (start >= s->deadline_us) return 0;
    uint64_t opened_by = start + OS_SD_IDENTIFY_US;
    if (opened_by < start || opened_by > s->deadline_us) opened_by = s->deadline_us;
    config = (struct a733_mmc_platform_config){.owner = owner, .handoff = s->lease | 1, .topology = generation ^ owner,
        .deadline_us = opened_by, .lifetime_deadline_us = s->deadline_us, .kind = SUNXI_MMC_SD,
        .voltage_mask = 0x00300000, .sd_profile = SUNXI_MMC_SD_UHS_SDR104, .start_1v8 = (uint8_t)start18, .dma = descriptors, .dma_slots = descriptor_slots,
#ifdef OS_SD_WRITE
        .write_dma_segment = SUNXI_MMC_BLOCK_BYTES,
#endif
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
static uint64_t last_sector; static uint32_t last_count; static uint8_t *last_dma;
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
#ifndef OS_SD_WRITE
    atomic_store_explicit(&irq_notified_ticks, counter_ticks(), memory_order_release);
#endif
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
static int sd_irq_mask_settled(void)
{
    if(!sd_time_left(UINT64_MAX))return 0;
    if (!os_sd_diag[0]) os_sd_diag[2] = sd_irq_state() | (uint64_t)atomic_load_explicit(&irq_stray_count, memory_order_relaxed) << 8;     /* before the mask */
    if (!gicv3_spi_mask(&sd_gic)) return 0;
#ifdef OS_SD_WRITE
    for (unsigned tries = 0; tries < GIC_TRIES; ++tries) {
#else
    const uint64_t until=now_us()+100000u;
    for (;;) {
        if(now_us()>=until)return 0;
#endif
        if(!sd_time_left(UINT64_MAX))return 0;
        int r = gicv3_spi_masked(&sd_gic);
        /* The owner may run on another core than the handler (A733_SMP_SERVICE_MASK): a handler taken before the mask
         * keeps INTID 193 active until it returns, and the owner reconfigures the controller only after that. */
        if (r > 0 && (sd_irq_state() & 4u)) { sd_pause(); continue; }
        if (r) {
            /* A level interrupt that fired while the source was unserved leaves its pending bit set; the platform wants none it cannot
             * explain. With the source masked the owner may clear a stale one (GICD_ICPENDR, word 6); a line still asserted stays pending
             * and the platform's baseline then refuses, which the note shows. */
            if (r > 0 && (sd_irq_state() & 2u)) *(volatile uint32_t *)(0x03400000u + 0x298) = 2u;
            if (!os_sd_diag[0]) os_sd_diag[3] = sd_irq_state();                                 /* after the mask has settled */
            return r > 0;
        }
        sd_pause();
    }
    return 0;
}
static uint32_t irq_taken(void *unused) { (void)unused; return atomic_exchange_explicit(&irq_bits, 0, memory_order_acquire); }
static int irq_owner_on;       /* the owner has switched on completion by interrupt (os_sd_open_owner) */
/* A restart needs the interrupt masked and the platform out of irq mode; both are put back after it. */
static void irq_suspend(void)
{
    if (!irq_owner_on) return;
    irq_live = 0; (void)sd_irq_mask_settled(); (void)a733_mmc_platform_irq(&platform, 0);
}
static int irq_resume(void)
{
    if (!irq_owner_on) return 1;
    if (!a733_mmc_platform_irq(&platform, 1)) return 0;
    irq_live = 1;
#ifdef OS_SD_WRITE
    for (unsigned tries = 0; tries < GIC_TRIES; ++tries) {
#else
    const uint64_t until=now_us()+100000u;
    for (;;) {
        if(now_us()>=until){irq_live=0;return 0;}
#endif
        if(!sd_admission()||!sd_time_left(config.lifetime_deadline_us)){irq_live=0;return 0;}
        int r = gicv3_spi_rearm(&sd_gic);
        if (r < 0) { irq_live = 0; return 0; }
        if (r) return 1;
        sd_pause();
    }
    irq_live = 0; return 0;
}


#ifndef OS_SD_WRITE
static int read_wait_until(uint64_t deadline);
#endif
#ifndef OS_SD_WRITE
static _Atomic(TaskHandle_t) pmic_waiter;
void os_sd_pmic_ready(void)
{
    TaskHandle_t waiter=atomic_load_explicit(&pmic_waiter,memory_order_acquire);
    if(waiter)xTaskNotifyGive(waiter);
}
static int read_pmic_ready(void)
{
    const uint64_t until=now_us()+10000000u;
    atomic_store_explicit(&pmic_waiter,owner_task,memory_order_release);
    while(!atomic_load_explicit(&providers.shared.pmic_ready,memory_order_acquire)){
        if(!board_live(NULL)||now_us()>=until||
           read_sleep_until(until,SUNXI_MMC_WAIT_NONE)==SUNSTONE_DEADLINE_ERROR){
            atomic_store_explicit(&pmic_waiter,NULL,memory_order_release);return 0;
        }
    }
    atomic_store_explicit(&pmic_waiter,NULL,memory_order_release);return 1;
}
#endif
/* A recovery that did not complete (stages 37 to 40) leaves the fault that began it: os_sd_diag[1] is the core's error, protocol step and interrupt status at the first failed
 * request, and os_sd_diag[2] the platform's result in 2:0, its fault flag and the rest as sd_note.h os_sd_recover_aux lays them out, for the record's aux field. */
static int recover_fail(unsigned stage, enum a733_mmc_platform_result r)
{
    int rc = DIAG(stage, first_fault_detail);
    os_sd_diag[2] = os_sd_recover_aux((unsigned)r, platform.fault ? 1u : 0u, (board_live_refusal() >> 28) & 7u, now_us() >= config.lifetime_deadline_us ? 1u : 0u,
                                      first_fault_piece, first_fault_idst, r != A733_MMC_PENDING && r != A733_MMC_BUSY);
    return rc;
}
/* A failed read the platform can recover (A733_MMC_ERROR): identify again, which tunes again, or step the mode down (a733_mmc_platform_recover). Blocking, in the owner. */
static int recover_blocking(void)
{
    if(!sd_admission())return 0;
    enum a733_mmc_platform_result r;
    if (!first_fault_detail) { first_fault_detail = os_sd_first_fault(&platform.core); first_fault_piece = sunxi_mmc_piece_class(platform.core.write_request.blocks); first_fault_idst = sunxi_mmc_idst4(platform.core.result.dma_status); }
    saved_where = os_sd_where_detail(&platform.core, platform.core.card.timing); saved_aux = (unsigned)os_sd_where_aux(&platform.core);
    irq_suspend();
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
#ifndef OS_SD_WRITE
        (void)wake;
#endif
        for (;;) {
            if(!sd_admission()||!sd_time_left(deadline))return recover_fail(38,A733_MMC_ERROR);
            r = a733_mmc_platform_poll(&platform);
            if (r != A733_MMC_PENDING && r != A733_MMC_BUSY) break;
#ifndef OS_SD_WRITE
            if(!read_wait_until(deadline))return recover_fail(38,A733_MMC_ERROR);
            break;
#else
            if (now_us() - wake >= 1000 || !board_live(NULL)) break;
#endif
        }
        if (r == A733_MMC_READY) break;
        if ((r != A733_MMC_PENDING && r != A733_MMC_BUSY) || !board_live(NULL) || now_us() >= config.lifetime_deadline_us) return recover_fail(38, r);
#ifdef OS_SD_WRITE
        sd_pause();
#endif
    }
    do {
        if(!sd_admission()||!sd_time_left(deadline))return recover_fail(39,A733_MMC_ERROR);
        r=a733_mmc_platform_card(&platform,&card,sd_deadline(deadline));
        if(r==A733_MMC_BUSY)sd_pause();
    } while(r==A733_MMC_BUSY&&board_live(NULL));
    if (r != A733_MMC_READY) return recover_fail(39, r);
    record_mode();
    if (!irq_resume()) return recover_fail(40, r);
    return 1;
}
#ifndef OS_SD_WRITE
/* The core supplies timer holds for busy/retry states. Reset, FIFO and
 * identification status have no notification in its admitted interface. */
static int read_wait_until(uint64_t deadline)
{
    deadline=sd_deadline(deadline);
    uint64_t now=now_us(),until=deadline;
    if(now>=deadline)return 0;
    uint32_t delay=0;
    enum sunxi_mmc_wait hint=sunxi_mmc_wait_hint(&platform.core,&delay);
    if(hint==SUNXI_MMC_WAIT_IRQ){
        if(deadline-now>OS_SD_PAUSE_US)until=deadline-OS_SD_PAUSE_US;
    }else{
        uint64_t pause=hint==SUNXI_MMC_WAIT_TIMER&&delay?delay:REGISTER_RECHECK_US;
        if(pause<deadline-now)until=now+pause;
    }
    return read_sleep_until(until,hint)!=SUNSTONE_DEADLINE_ERROR;
}
static enum a733_mmc_platform_result read_drive(uint64_t deadline)
{
    for(;;){
        if(!board_live(NULL)||!sd_time_left(config.lifetime_deadline_us))return a733_mmc_platform_retain(&platform);
        enum a733_mmc_platform_result r=a733_mmc_platform_poll(&platform);
        if(r!=A733_MMC_PENDING&&r!=A733_MMC_BUSY)return r;
        if(!read_wait_until(deadline)){
            if(!sd_time_left(config.lifetime_deadline_us))return a733_mmc_platform_retain(&platform);
            if(now_us()>=deadline){
                r=a733_mmc_platform_poll(&platform);
                if(r!=A733_MMC_PENDING&&r!=A733_MMC_BUSY)return r;
            }
            return a733_mmc_platform_retain(&platform);
        }
    }
}
static uint64_t read_deadline;
#endif
/* One request at a time into dma, to completion or failure; the loader's metadata reads. */
#ifdef OS_SD_WRITE
static enum a733_mmc_platform_result drive_platform(uint64_t deadline, uint32_t recheck_us, uint32_t write_blocks);
static int sd_irq_mask_settled(void);
static uint32_t recheck_for(uint32_t blocks, int write);
#endif
static int read_blocking(uint64_t sector, uint32_t count, uint8_t *dma)
{
    enum a733_mmc_platform_result r;
    for (unsigned attempt = 0;; ++attempt) {
        uint64_t deadline=sd_attempt_deadline(read_attempt_us(count, SUNXI_MMC_BLOCK_BYTES));
        do {
            if(!sd_admission()||!sd_time_left(deadline))return DIAG(30,PLATX(A733_MMC_ERROR));
            r=a733_mmc_platform_read(&platform,sector,count,dma,count*512u,sd_deadline(deadline));
#ifndef OS_SD_WRITE
        if(r==A733_MMC_BUSY)sd_pause();
#endif
        } while(r==A733_MMC_BUSY&&board_live(NULL));
        if (r != A733_MMC_PENDING) return DIAG(30, PLATX(r));
#ifdef OS_SD_WRITE
        r = drive_platform(deadline, recheck_for(count, 0), 0);
#else
        r=read_drive(deadline);
#endif
        if (r == A733_MMC_ERROR && attempt < A733_MMC_RECOVERIES && recover_blocking()) continue;      /* identify again or step down, then the same request again */
        break;
    }
    if (r != A733_MMC_COMPLETE) return DIAG(31, PLATX(r));
    do {
        if(!sd_time_left(config.lifetime_deadline_us))return DIAG(32,PLATX(A733_MMC_ERROR));
        r=a733_mmc_platform_take(&platform,&result,sd_deadline(config.lifetime_deadline_us));
#ifndef OS_SD_WRITE
        if(r==A733_MMC_BUSY)sd_pause();
#endif
    } while(r==A733_MMC_BUSY);
    if (r == A733_MMC_READY && result.error == SUNXI_MMC_OK && result.received == count * 512u) return 1;
    return DIAG(32, PLATX(r));
}
static int sd_read(void *unused, uint64_t sector, uint32_t count, uint8_t *out)
{
    (void)unused;
#ifndef OS_SD_WRITE
    if(os_stop_requested())return 0;
#endif
    if (!count || count > buffer_bytes / 512u || sector + count > card.sectors) return 0;
    uint8_t *dma = buffers + SD_BOUNCE_BUFFER * buffer_bytes;
    if (!read_blocking(sector, count, dma)) return 0;
    memcpy(out, dma, (size_t)count * 512u);
    return 1;
}
static int sd_submit(void *unused, uint64_t sector, uint32_t count, uint8_t *dma)
{
    (void)unused;
#ifndef OS_SD_WRITE
    if(os_stop_requested())return 0;
#endif
    if (!count || count > buffer_bytes / 512u || sector + count > card.sectors) return 0;
    enum a733_mmc_platform_result r;
    uint64_t deadline=sd_attempt_deadline(read_attempt_us(count, SUNXI_MMC_BLOCK_BYTES));
    do {
        if(!sd_admission()||!sd_time_left(deadline))return 0;
        r=a733_mmc_platform_read(&platform,sector,count,dma,count*512u,sd_deadline(deadline));
#ifndef OS_SD_WRITE
        if(r==A733_MMC_BUSY)sd_pause();
#endif
    } while(r==A733_MMC_BUSY&&board_live(NULL));
    blocks_in_flight = count; last_sector = sector; last_count = count; last_dma = dma;
#ifndef OS_SD_WRITE
    read_deadline=deadline;
#endif
    if (r != A733_MMC_PENDING) return 0;
#ifndef OS_SD_WRITE
    /* The request is accepted but the command is issued by the polls that follow, and the loader hashes the previous piece
     * before it polls: without these steps the card would sit idle for that whole time. Step the controller until the
     * command is issued (command_step 2 is the wait for it to finish), so that the data moves while the caller works. A
     * step that fails or completes is seen again by sd_poll. */
    for (unsigned steps = 0; steps < 64 && platform.core.command_step < 2; ++steps) {
        r = a733_mmc_platform_poll(&platform);
        if (r != A733_MMC_PENDING && r != A733_MMC_BUSY) break;
        if(platform.core.command_step<2&&!read_wait_until(deadline))break;
    }
#endif
    return 1;
}
static int sd_poll(void *unused)
{
    (void)unused;
    if(!sd_time_left(config.lifetime_deadline_us))return -1;
    enum a733_mmc_platform_result r;
#ifdef OS_SD_WRITE
    r=a733_mmc_platform_poll(&platform);
#else
    r=read_drive(read_deadline);
#endif
    if (r == A733_MMC_PENDING || r == A733_MMC_BUSY) return board_live(NULL) ? 0 : -1;
    if (r == A733_MMC_ERROR) {
        /* A failed read: identify again (or step down) and submit the same request again; the caller keeps waiting. */
        if (!recover_blocking()) return -1;
        uint64_t deadline=sd_attempt_deadline(read_attempt_us(last_count, SUNXI_MMC_BLOCK_BYTES));
        do {
            if(!sd_admission()||!sd_time_left(deadline))return -1;
            r=a733_mmc_platform_read(&platform,last_sector,last_count,last_dma,last_count*512u,sd_deadline(deadline));
#ifndef OS_SD_WRITE
        if(r==A733_MMC_BUSY)sd_pause();
#endif
        } while(r==A733_MMC_BUSY&&board_live(NULL));
#ifndef OS_SD_WRITE
        read_deadline=deadline;
#endif
        return r == A733_MMC_PENDING ? 0 : -1;
    }
    if (r != A733_MMC_COMPLETE) return -1;
    do {
        if(!sd_time_left(config.lifetime_deadline_us))return -1;
        r=a733_mmc_platform_take(&platform,&result,sd_deadline(config.lifetime_deadline_us));
#ifndef OS_SD_WRITE
        if(r==A733_MMC_BUSY)sd_pause();
#endif
    } while(r==A733_MMC_BUSY);
    return r == A733_MMC_READY && result.error == SUNXI_MMC_OK && result.received == blocks_in_flight * 512u ? 1 : -1;
}

/* Runs in the loader task, which becomes the platform's owner task. */
#ifdef OS_SD_WRITE
const struct os_large_device *os_sd_open_owner_device(void)
#else
const struct os_large_device *os_large_device(void)
#endif
{
#ifndef OS_SD_WRITE
    unsigned state=SD_UNOPENED;
    if(sd_closing()||!atomic_compare_exchange_strong_explicit(&storage_state,&state,SD_OPENING,memory_order_acq_rel,memory_order_acquire))return NULL;
#endif
    if (!os_large_sd_declared() || opened) return DIAGP(1, opened);
#ifndef OS_SD_WRITE
    owner_task=xTaskGetCurrentTaskHandle();
    if(!sunstone_deadline_register())return DIAGP(9,0);
    atomic_store_explicit(&read_started_us,sunstone_deadline_now_us(),memory_order_relaxed);
    atomic_fetch_or_explicit(&read_owner_cores,1u<<portGET_CORE_ID(),memory_order_relaxed);
#endif
    /* The PMIC service must be up before the SD rail can be leased. */
#ifndef OS_SD_WRITE
    if(!read_pmic_ready())return DIAGP(2,0);
#else
    for (unsigned waited = 0; !atomic_load_explicit(&providers.shared.pmic_ready, memory_order_acquire); ++waited) {
        if (!sd_admission() || waited > PMIC_PAUSES || !board_live(NULL)) return DIAGP(2, waited);
        sd_pause();
    }
#endif
    struct device_memory_extent extent;
    size_t descriptor_bytes = DEVICE_MEMORY_PAGE;
#ifdef OS_SD_WRITE
    /* Preserve the staging span with one IDMAC completion per write block. */
    descriptor_bytes = (OS_SD_SECTORS + 1u) * SUNXI_SMHC_DMA_DESCRIPTOR_BYTES;
#endif
    const size_t pool_bytes = (descriptor_bytes + DEVICE_MEMORY_PAGE - 1) & ~(size_t)(DEVICE_MEMORY_PAGE - 1);
    /* IDMAC encodes the descriptor table's address in 32 bits at four-byte granularity. */
    if ((!descriptor_pool.initialized &&
         !os_device_pool_init(&descriptor_pool, pool_bytes, 1, DEVICE_MEMORY_NON_CACHEABLE, UINT64_C(1) << 34)) ||
        !device_memory_acquire(&descriptor_pool, UINT64_C(0x53443044), descriptor_bytes,
                               &descriptor_lease, &extent)) return DIAGP(3, 0);
    descriptors = (volatile struct sunxi_mmc_dma_descriptor *)extent.cpu;
    descriptor_slots = descriptor_bytes / sizeof *descriptors;
#ifdef OS_SD_WRITE
    buffer_bytes = (size_t)sunxi_mmc_dma_write_blocks(descriptor_slots, SUNXI_MMC_BLOCK_BYTES) * SUNXI_MMC_BLOCK_BYTES;
#else
    buffer_bytes = os_large_reads_card() ?
        (size_t)sunxi_mmc_dma_blocks(descriptor_slots) * SUNXI_MMC_BLOCK_BYTES : SUNXI_MMC_BLOCK_BYTES;
#endif
    buffers = os_owner_memory_below(SD_BUFFER_COUNT * buffer_bytes, 64, OS_MEMORY_CACHED,
                                    UINT64_C(1) << 34);
    if (!buffers) {
        if (device_memory_release(&descriptor_pool, descriptor_lease) == 1) descriptor_lease = (struct device_memory_lease){0};
        return DIAGP(3, 1);
    }
    if (!sd_irq_mask_settled()) return DIAGP(12, 0);        /* the platform baseline requires INTID 193 masked */
    for (unsigned start18 = 0;; start18 = 1) {
        if(!sd_admission())return DIAGP(4,0);
        if (!configure(start18)) return DIAGP(4, 0);
        if (!a733_mmc_platform_native_init_selected(&native, &providers.shared.locks, xTaskGetCurrentTaskHandle(), SUNXI_MMC_SD,
                A733_MMC_EMMC_SDC2, SS_STACK_BIND(a733_mmc_native.admit, admit), &platform)) return DIAGP(5, 0);
        native.operations.dma_sync = SS_STACK_BIND(a733_mmc_platform_ops.dma_sync, dma_sync);
        uint64_t init_report = a733_mmc_platform_init_report(&platform, &config, &native.operations,
                &native, &providers.shared.clocks, &providers.shared.pins, &providers.shared.rails, &providers.shared.pmic);
        if (init_report) return DIAGP(6, init_report);
        opened = 1;
        /* Identification polls for up to a millisecond per wake and yields so that the PMIC task can answer. */
        for (;;) {
            uint64_t wake = now_us();
#ifndef OS_SD_WRITE
            (void)wake;
#endif
            enum a733_mmc_platform_result r;
            for (;;) {
                if(!sd_admission()||!sd_time_left(config.deadline_us)){r=A733_MMC_ERROR;break;}
                r = a733_mmc_platform_poll(&platform);
                if (r != A733_MMC_PENDING && r != A733_MMC_BUSY) break;
#ifndef OS_SD_WRITE
                if(!read_wait_until(config.deadline_us)){r=A733_MMC_ERROR;break;}
                break;
#else
                if (now_us() - wake >= 1000 || !board_live(NULL)) break;
#endif
            }
            if (r == A733_MMC_READY) break;
            if ((r != A733_MMC_PENDING && r != A733_MMC_BUSY) || !board_live(NULL) || now_us() >= config.deadline_us) {
                (void)a733_mmc_platform_retain(&platform);
                if (!reopened) memcpy(os_sd_bank_first, platform.bank_raw, sizeof os_sd_bank_first);
                memcpy(os_sd_bank_reopen, reopened ? platform.bank_raw : (const uint32_t[3]){0}, sizeof os_sd_bank_reopen);
                return DIAGP(7, PLAT(r) | (uint64_t)platform.enter_obs << 40);   /* bits 47:40: what stage ENTER_1V8 found (a733_mmc_platform.h) */
            }
#ifdef OS_SD_WRITE
            sd_pause();
#endif
        }
        enum a733_mmc_platform_result r;
        do {
            if(!sd_admission()||!sd_time_left(config.deadline_us)){r=A733_MMC_ERROR;break;}
            r=a733_mmc_platform_card(&platform,&card,sd_deadline(config.deadline_us));
            if(r==A733_MMC_BUSY)sd_pause();
        } while(r==A733_MMC_BUSY&&board_live(NULL));
        if (r != A733_MMC_READY || !card.sectors) { (void)a733_mmc_platform_retain(&platform); return DIAGP(8, PLAT(r)); }
        if (start18 || !found_at_1v8()) break;
        /* The card was identified at 3.3 V but already signals 1.8 V (the rule above): one read so that the platform may close, close it with the bank at 3.3 V,
         * and open it again with the bank moved to 1.8 V first and the card re-entered with no CMD11, the lifetime proven on 3-3. */
        static uint8_t scratch[512];
        if (!sd_read(NULL, 0, 1, scratch)) { (void)a733_mmc_platform_retain(&platform); return DIAGP(41, 0); }
        enum a733_mmc_platform_result c;
        uint64_t close_deadline=sd_attempt_deadline(OS_SD_CLOSE_WORST_US);
        do {
            if(!sd_time_left(close_deadline)){c=A733_MMC_ERROR;break;}
            c=a733_mmc_platform_close(&platform,close_deadline);
            if(c==A733_MMC_BUSY||c==A733_MMC_PENDING)sd_pause();
        } while(c==A733_MMC_BUSY||c==A733_MMC_PENDING);
        if (c != A733_MMC_CLOSED) { (void)a733_mmc_platform_retain(&platform); return DIAGP(42, PLAT(c)); }
        memcpy(os_sd_bank_first, platform.bank_raw, sizeof os_sd_bank_first);   /* the bank as the first open found it, kept across the reopen */
        memset(&platform, 0, sizeof platform); memset(&native, 0, sizeof native); memset(&card, 0, sizeof card);
        opened = 0; blocks_in_flight = 0; reopened = 1;
    }
    /* The bank as the open that reached READY found it, kept on a pass as on a failure. */
    memcpy(reopened ? os_sd_bank_reopen : os_sd_bank_first, platform.bank_raw, sizeof os_sd_bank_first);
    os_sd_pf_open = platform.pf_found; os_sd_pf_closed = 0;
    record_mode();
#ifndef OS_SD_WRITE
    if(!sunxi_mmc_set_irq(&platform.core,SS_STACK_BIND(sunxi_mmc.irq_taken, irq_taken),NULL)||!a733_mmc_platform_irq(&platform,1))return DIAGP(9,1);
    irq_owner_on=1;
    if(!irq_resume())return DIAGP(9,2);
    atomic_store_explicit(&storage_state,SD_OPEN,memory_order_release);
#endif
    device = (struct os_large_device){
#ifdef OS_SD_WRITE
        .sync = {NULL, SS_STACK_BIND(os_sd_hw.sync_read, sd_read), card.sectors},
        .async = {NULL, SS_STACK_BIND(os_sd_hw.async_submit, sd_submit), SS_STACK_BIND(os_sd_hw.async_poll, sd_poll)},
#else
        .sync = {NULL, SS_STACK_BIND(fat32_device.read, sd_read), card.sectors},
        .async = {NULL, SS_STACK_BIND(fat32_async.submit, sd_submit), SS_STACK_BIND(fat32_async.poll, sd_poll)},
#endif
        .buffers = buffers, .buffer_sectors = (uint32_t)(buffer_bytes / 512u),
    };
    return &device;
}

/* Restore the clock, the pins and the rail when the last region has loaded. */
#ifdef OS_SD_WRITE
void os_sd_close_owner_device(void)
#else
void os_large_device_close(void)
#endif
{
    if (!opened) return;
#ifndef OS_SD_WRITE
    if(platform.irq_mode){
        irq_live=0;
        if(!sd_irq_mask_settled()||!a733_mmc_platform_irq(&platform,0)){
            (void)a733_mmc_platform_retain(&platform);
            atomic_store_explicit(&storage_state,SD_FAILED,memory_order_release);
            (void)os_quiesce_fault(&storage_quiesce,SUNSTONE_CRUMB_FAIL_BOARD<<12|0x915,0,SUNSTONE_CRUMB_HERE());
            return;
        }
        irq_owner_on=0;
    }
#endif
    enum a733_mmc_platform_result r=A733_MMC_ERROR;
    uint64_t deadline=sd_attempt_deadline(OS_SD_CLOSE_WORST_US);
    do {
        if(!sd_time_left(deadline)){r=A733_MMC_ERROR;break;}
        r=a733_mmc_platform_close(&platform,deadline);
        if(r==A733_MMC_BUSY||r==A733_MMC_PENDING)sd_pause();
    } while(r==A733_MMC_BUSY||r==A733_MMC_PENDING);
    if (r != A733_MMC_CLOSED) {
        (void)a733_mmc_platform_retain(&platform);
#ifndef OS_SD_WRITE
        atomic_store_explicit(&storage_state,SD_FAILED,memory_order_release);
        (void)os_quiesce_fault(&storage_quiesce,SUNSTONE_CRUMB_FAIL_BOARD<<12|0x913,
            (uint32_t)PLATX(r),SUNSTONE_CRUMB_HERE());
#endif
        return;                             /* uncertain DMA retains its descriptors */
    }
    if (descriptor_lease.pool && device_memory_release(&descriptor_pool, descriptor_lease)!=1) {
#ifndef OS_SD_WRITE
        atomic_store_explicit(&storage_state,SD_FAILED,memory_order_release);
        (void)os_quiesce_fault(&storage_quiesce,SUNSTONE_CRUMB_FAIL_BOARD<<12|0x914,
            0,SUNSTONE_CRUMB_HERE());
#endif
        return;
    }
    descriptor_lease=(struct device_memory_lease){0};opened=0;
    buffers = NULL;
    os_sd_pf_closed = (uint8_t)(8u | platform.pf_found);
#ifndef OS_SD_WRITE
    atomic_store_explicit(&read_closed_us,sunstone_deadline_now_us(),memory_order_relaxed);
#endif
    atomic_store_explicit(&close_proven,1,memory_order_release);
#ifndef OS_SD_WRITE
    atomic_store_explicit(&storage_state,SD_CLOSED,memory_order_release);
    os_quiesce_complete(&storage_quiesce);
    extern void os_application_wake_main(void);
    os_application_wake_main();
#endif
}

#ifndef OS_SD_WRITE
int ss_storage_mode(uint64_t out[5])
{
    if (!out || !atomic_load_explicit(&close_proven, memory_order_acquire)) return 0;
    memcpy(out, os_sd_mode, sizeof os_sd_mode);
    return 1;
}

int ss_storage_owner_stats(struct ss_storage_owner_stats *out)
{
    if(!out||!atomic_load_explicit(&close_proven,memory_order_acquire))return 0;
    const uint64_t now=sunstone_deadline_now_us();
    const uint64_t closed=atomic_load_explicit(&read_closed_us,memory_order_relaxed);
    *out=(struct ss_storage_owner_stats){
        .elapsed_us=now-atomic_load_explicit(&read_started_us,memory_order_relaxed),
        .asleep_us=atomic_load_explicit(&read_sleep_us,memory_order_relaxed)+(now-closed),
        .wakes=atomic_load_explicit(&read_wakes,memory_order_relaxed),
        .owner_cores=atomic_load_explicit(&read_owner_cores,memory_order_relaxed),
        .caller_cores=atomic_load_explicit(&read_owner_cores,memory_order_relaxed),
        .irq_stray=atomic_load_explicit(&irq_stray_count,memory_order_relaxed),
        .irq_recheck=(uint32_t)atomic_load_explicit(&read_irq_recheck,memory_order_relaxed),
        .wake_count=read_wake_count,.wake_max_ticks=read_wake_max_ticks,.wake_sum_ticks=read_wake_sum_ticks};
    memcpy(out->wake_bins,read_wake_bins,sizeof out->wake_bins);
    for(unsigned c=0;c<8;++c){
        out->irq_entries[c]=atomic_load_explicit(&irq_entry_count[c],memory_order_relaxed);
        if(out->irq_entries[c])out->irq_cores|=1u<<c;
    }
    return 1;
}
#endif

#ifdef OS_SD_WRITE
_Static_assert(OS_SD_RECOVERIES == A733_MMC_RECOVERIES,
               "the request terms in sd_hw.h are this file's constants");
static uint8_t *blob_copy;                       /* sized from the input at enable time, kept for the image's lifetime */

/* The wait loop: poll, then sleep on the interrupt or a one-shot timer, as the core's hint says. */
struct drive {
    enum a733_mmc_platform_result r;
    int (*poll)(void);
    uint32_t write_bytes, observed_bytes;
    int stopped;
};
static int dr_poll(void *c)
{
    struct drive *d = c;
    if(!sd_time_left(config.lifetime_deadline_us)){d->r=A733_MMC_ERROR;return 1;}
    if (d->poll) return SS_STACK_CALL(sd_drive.poll, d->poll)();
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
static int dr_live(void *c) { (void)c; return sd_time_left(config.lifetime_deadline_us)&&board_live(NULL); }
static struct storage_wait_ops drive_operations(struct drive *d, uint32_t recheck_us)
{
    return (struct storage_wait_ops){
        .context = d,
        .poll = SS_STACK_BIND(storage_wait_ops.poll, dr_poll),
        .hint = SS_STACK_BIND(storage_wait_ops.hint, dr_hint),
        .now_us = SS_STACK_BIND(storage_wait_ops.now_us, dr_now),
        .sleep_until = SS_STACK_BIND(storage_wait_ops.sleep_until, dr_sleep),
        .live = SS_STACK_BIND(storage_wait_ops.live, dr_live),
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
static int async_value;
static int async_poll(void) { async_value = sd_poll(NULL); return async_value != 0; }
static int hw_wait_async(void)
{
    struct drive d = {.r = A733_MMC_PENDING, .poll = SS_STACK_BIND(sd_drive.poll, async_poll)};
    const struct storage_wait_ops ops = drive_operations(&d, recheck_for(blocks_in_flight, 0));
    async_value = 0;
    /* sd_poll can consume more than one attempt. The outer wait covers
     * the full request and keeps its DMA buffer under platform ownership
     * if the caller's deadline closes before take. */
    (void)storage_wait_run(&ops, sd_deadline(config.lifetime_deadline_us));
    if (async_value == 1) return 1;
    (void)a733_mmc_platform_retain(&platform);
    return 0;
}

static int hw_live(void) { return board_live(NULL); }
/* ACMD13 in the owner task, as a read: complete with poll and take like any other request. The unit is read from AU_SIZE
 * when the card is on the 3.3 V bus modes (this image runs profile 2: high speed, 3.3 V, so no UHS-I mode), and from
 * UHS_AU_SIZE when it signals at 1.8 V, which is the condition for a UHS-I bus speed mode (SD Physical Layer 9.10,
 * section 4.10.2.9). */
static int hw_allocation_unit(uint32_t *sectors)
{
    static uint8_t status[SUNXI_MMC_SD_STATUS_BYTES] __attribute__((aligned(64)));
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
    *sectors = sunxi_mmc_au_sectors(status, platform.core.card.signal_1v8 != 0);
    return 1;
}
static int bounds_read(void *unused, uint64_t sector, uint8_t *out)
{
    (void)unused;
    ++os_sd_diag[3];
    int ok = sd_read(NULL, sector, 1, out);
    if (!ok && !os_sd_diag[2]) os_sd_diag[2] = sector + 1;                /* the first read that failed (sector + 1) */
    return ok;
}
static int hw_enable_writes(const uint8_t *blob, size_t bytes)
{
    /* All kernel data is writable at EL0 in this OS, so no mapping protects the blob. The runner's input is copied once into
     * private memory and parsed there; the bounds object re-hashes the copy on every use (a733_storage_bounds_allows). */
    if (!blob || !bytes || blob_copy || !card.sector_addressed) return DIAG(20, card.sector_addressed);
    blob_copy = malloc(bytes);                       /* the OS heap; the only refusal is that it has no room */
    if (!blob_copy) return DIAG(21, bytes);
    memcpy(blob_copy, blob, bytes);
    if (!a733_storage_bounds_parse(&bounds, blob_copy, bytes)) return DIAG(22, bytes);
    os_sd_diag[3] = 0;                               /* count the verify reads */
    if (!a733_storage_bounds_verify(&bounds, SS_STACK_BIND(a733_storage_bounds.read, bounds_read), NULL)) return DIAG(23, bounds.state);
    if (!a733_storage_bounds_card_is(&bounds, card.cid)) return DIAG(25, card.cid[3]);          /* the bounds were made for another card: nothing is writable */
    if (!a733_mmc_platform_native_bind_bounds(&native, &platform, &bounds)) return DIAG(24, 0);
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
    uintptr_t own[2][2] = {{(uintptr_t)buffers, SD_BUFFER_COUNT * buffer_bytes},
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
        if(!sd_time_left(config.lifetime_deadline_us))return write_fail(34,A733_MMC_ERROR,sector,count);
        r=a733_mmc_platform_take(&platform,&result,sd_deadline(config.lifetime_deadline_us));
#ifndef OS_SD_WRITE
        if(r==A733_MMC_BUSY)sd_pause();
#endif
    } while(r==A733_MMC_BUSY);
    int ok = r == A733_MMC_READY && result.error == SUNXI_MMC_OK && result.confirmed_blocks == count;
    if (ok) { ++os_sd_write_pieces; os_sd_write_sectors += count; }
    if (result.busy_timeouts) { busy_total += result.busy_timeouts; os_sd_mode[2] = (os_sd_mode[2] & ~(UINT64_C(255) << 40)) | os_sd_busy_field(busy_total); }
    return ok;
}
void os_sd_close_owner(void);
static int hw_closed(void){return atomic_load_explicit(&close_proven,memory_order_acquire)!=0;}
static struct os_sd_hw hw;
const struct os_sd_hw *os_sd_open_owner(void)
{
    /* Initial identification and mask waits use the same interruptible timer. */
    owner_task=xTaskGetCurrentTaskHandle();
    if(sunstone_deadline_register()!=1){(void)DIAG(9,0);return 0;}
    const struct os_large_device *d = os_sd_open_owner_device();
    if (!d) return 0;
    /* The owner task sleeps on the controller interrupt and on one-shot timers (sunstone_deadline), never on the tick. */
    owner_task = xTaskGetCurrentTaskHandle();
    if (!sd_admission() || !sunxi_mmc_set_irq(&platform.core, SS_STACK_BIND(sunxi_mmc.irq_taken, irq_taken), NULL)) { (void)DIAG(9, 0); return 0; }
    if (!a733_mmc_platform_irq(&platform, 1)) { (void)DIAG(9, 1); return 0; }
    irq_live = 1; irq_owner_on = 1;
    int armed = 0;
    for (unsigned tries = 0; tries < GIC_TRIES && !armed; ++tries) {
        if(!sd_admission()||!sd_time_left(config.lifetime_deadline_us)){irq_live=0;return 0;}
        int r = gicv3_spi_rearm(&sd_gic);
        if (r < 0) { irq_live = 0; (void)DIAG(9, 2); return 0; }
        if (r) armed = 1; else sd_pause();
    }
    if (!armed) { irq_live = 0; (void)DIAG(9, 3); return 0; }
    hw = (struct os_sd_hw){
        .device = d, .sectors = card.sectors, .sector_addressed = card.sector_addressed,
        .allocation_unit = SS_STACK_BIND(os_sd_hw.allocation_unit, hw_allocation_unit),
        .enable_writes = SS_STACK_BIND(os_sd_hw.enable_writes, hw_enable_writes),
        .write_piece = SS_STACK_BIND(os_sd_hw.write_piece, hw_write_piece),
        .live = SS_STACK_BIND(os_sd_hw.live, hw_live),
        .set_write_region = SS_STACK_BIND(os_sd_hw.set_write_region, hw_set_write_region),
        .wait_async = SS_STACK_BIND(os_sd_hw.wait_async, hw_wait_async),
        .owner_sleep_us = SS_STACK_BIND(os_sd_hw.owner_sleep_us, hw_owner_sleep_us),
        .owner_wakes = SS_STACK_BIND(os_sd_hw.owner_wakes, hw_owner_wakes),
        .irq_counts = SS_STACK_BIND(os_sd_hw.irq_counts, hw_irq_counts),
        .close = SS_STACK_BIND(os_sd_hw.close, os_sd_close_owner),
        .closed = SS_STACK_BIND(os_sd_hw.closed, hw_closed),
        .release_write_region = SS_STACK_BIND(os_sd_hw.release_write_region, release_write_region),
    };
    return &hw;
}
void os_sd_close_owner(void)
{
    irq_live = 0; irq_owner_on = 0;
    if(!sd_time_left(config.lifetime_deadline_us))return;
    if(!sd_irq_mask_settled()||!a733_mmc_platform_irq(&platform,0))return;
    os_sd_close_owner_device();
}
#endif
