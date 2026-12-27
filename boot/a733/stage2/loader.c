/* Stage-2 slot loader for the cold-entry monitor; docs/boot-slots.md.
 * It reads two slot headers through the polled SD core, copies and
 * hashes the newest confirmed slot or a one-shot trial in place. It never
 * writes storage or enables the data cache; the instruction cache and the
 * SHA-256 instructions are on only while a slot loads (a733_stage2_hashing,
 * cpu.c). Entering the loaded image needs the
 * entry prerequisites in admission.c: remote-writer and CPU/cache ownership
 * before card access, the normal-card reset policy and local entry state; with
 * them, the loader restarts the gate's watchdog, writes the OS image's
 * contract and branches to the image entry.
 * Proven idle completion stops the card clock before handoff or ROM return.
 * Uncertain transfers and failed stop checks retain all memory and park. */
#include "sunxi_mmc.h"
#include "a733_mmc_read.h"
#include "a733_card_layout.h"
#include "a733_card_trial.h"
#include "a733_range.h"
#include "a733_storage_digest.h"
#include "a733_cpu_reset.h"
#include "a733_board_application.h"
#include "../../../platform/a733-smp-cached/boot.h"
#include "marks.h"
#include "a733_card_fel_gate.h"
#include <stddef.h>
#include <string.h>

#define REPORT_MAGIC UINT64_C(0x4153373353544732)
#define EXTENT_IMAGE 1u
#define EXTENT_ASSET 2u
/* The application image area (app_area in tools/memory_layout.py): one or
 * more extents, each a run of the image's load segments from 0x80000000. */
#define EXTENT_AREA 3u
#define BOOT_AREA_SECTORS UINT64_C(40960) /* boot0 and the TOC1 container. */
#define LOAD_BASE UINT64_C(0x41000000)
#define LOAD_LIMIT UINT64_C(0x47000000)   /* The monitor reservation begins here. */
#define AREA_BASE UINT64_C(0x80000000)
#define AREA_LIMIT UINT64_C(0x100000000)
#define SDC0 UINT64_C(0x04020000)
#define CHUNK_BYTES (128u * 1024u)
#define OPEN_US 2000000u
#define READ_US 500000u
#define LIFETIME_US UINT64_C(30000000)

#define COUNTER_SAMPLES 4096u /* Far longer than one 24 MHz tick with caches off. */

enum { LOADED = 1, CARD = 2, NO_SLOT = 3, LOAD_FAILED = 4, COUNTER = 5, ENTERED = 6,
       ENTRY_REFUSED = 7, WATCHDOG = 8, REMOTE_WRITERS = 9, CPU_CACHE = 10 };
enum { HEADER_UNREAD, HEADER_VALID, HEADER_READ, HEADER_ABSENT, HEADER_DIGEST,
       HEADER_FIELDS, HEADER_PENDING };
enum { LOAD_NONE, LOAD_DONE, LOAD_READ, LOAD_DIGEST };

/* reserved1 words: 0..15 the retained OS result, 16 card timing, 17 card
 * clock, 18 card reads, 19 bytes read, 20 card stopped, 21 DMA ownership
 * transfers, 22 the card gate's record (RTC GP2 as read at entry, zero when
 * the entry state was not the gate's cold state), 23 the TAG word as read at
 * entry, 24 counter after slot headers were read, 25 ticks spent in SHA-256 over
 * the loaded payloads (reads and hashing alternate per chunk, so the
 * read time is end_counter - [24] - [25]). Status 7 detail 5: the gate
 * record's clear did not read back; detail 6: the boot-loop times did not
 * read back in TAG before the OS entry. Detail 7: trial fallback did not arm. */
struct stage2_report {
    uint64_t magic, version, bytes, status, detail, selected, generation;
    uint64_t card_sectors, start_counter, end_counter;
    uint64_t mmc_error, mmc_interrupts, mmc_status, mmc_response, reserved0[2];
    struct { uint64_t header, generation, load, extent; } slot[2];
    uint64_t reserved1[26];
    struct a733_card_trial trial;
    uint64_t reserved2[2];
};
_Static_assert(sizeof(struct stage2_report) == 512, "stage-2 report ABI");
_Static_assert(offsetof(struct stage2_report, slot) == 128, "stage-2 report ABI");
_Static_assert(offsetof(struct stage2_report, trial) == A733_STAGE2_TRIAL_OFFSET, "stage-2 trial ABI");

__attribute__((section(".bss.stage2_report"))) volatile struct stage2_report a733_stage2_report;
static struct sunxi_mmc card;
static uint32_t card_unit;
static struct slot_header headers[2];
static _Alignas(64) uint8_t chunk[CHUNK_BYTES];
static _Alignas(64) struct sunxi_mmc_dma_descriptor descriptors[SUNXI_MMC_DMA_SLOTS(CHUNK_BYTES)];
static uint64_t last_counter, lifetime_end;
static unsigned stalled_samples, dma_owned, stopped;
static int admitted, gated;
/* The gate's boot-loop times (include/a733_card_fel_gate.h, A733_CARD_LOOP_*), read from TAG before stage 2's own tag
 * replaces it, and put back before the OS is entered; 0 when TAG held none. */
static uint32_t loop_times;
static uint64_t restarted;  /* counter() at the last restart of the gate's WDT0 */
#ifdef A733_STAGE2_STOP_ARMED
/* The stop build's wait for the gate's 0xb1 expiry: the nominal 16 s interval
 * plus the 10 s the runner allows beyond it (tools/board.py watch_expiry). The
 * interval counts the RTC's 32 kHz clock, which boot0 leaves on the internal
 * RC oscillator divided from RC16M (A733 manual 9.1.4.6, RC calibration); the
 * manual gives no tolerance for it. It measured 16.97 s on port 3-3 and 18.14
 * to 18.17 s on port 3-1, an RC rate 6 and 12 percent below 32.768 kHz. The
 * wait covers a rate down to 62 percent of nominal. The wait itself counts the
 * 24 MHz crystal counter. A longer wait only delays the return; a shorter one
 * could end a slow but working expiry and leave F5 unmeasured. */
#define STOP_WAIT_S 26u
static void system_reset(void);
/* DMAC as card_stop() last read it, UINT32_MAX before any read; stored
 * inverted because stage-2 storage starts zeroed. The stop build reports it
 * in ESR, so a run measures DMAC's reserved bits 30:8. */
static uint32_t stop_dmac_inverted;
#define DMAC_SEEN(v) (stop_dmac_inverted = ~(v), 0)
#define STOP_DETAIL (~stop_dmac_inverted)
#else
#define DMAC_SEEN(v) 0
#define STOP_DETAIL a733_stage2_report.mmc_error
#endif

static uint64_t counter(void)
{
    uint64_t n;
    __asm__ volatile("isb\n mrs %0, cntpct_el0" : "=r"(n) :: "memory");
    return n;
}
void a733_mark_word(unsigned word, uint32_t value)
{
    if (word == A733_MARK_GP2 || word > A733_MARK_FAR) return;
    __asm__ volatile("dsb sy" ::: "memory");
    *(volatile uint32_t *)(uintptr_t)(UINT32_C(0x07090100) + 4u * word) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}
/* LAST names the step stage 2 has started, with its detail in 7:0 (marks.h);
 * a stop inside it leaves that step, and finish() adds the status in FAULT. */
static __attribute__((noinline)) void mark(unsigned step)
{
    a733_mark_word(A733_MARK_LAST, A733_MARK_STEP | (step & 0xffffu));
}

/* Separate unit: admission of boot0's SD controller state and card presence
 * from the PF6 card-detect pin (admission.c). */
int a733_stage2_card_admission(uint32_t module_hz);
int a733_stage2_card_present(void);
int a733_stage2_card_module(unsigned divisor);
int a733_stage2_card_gate(void);
int a733_stage2_time_valid(void);
/* Separate unit: each prerequisite for entering a verified image
 * (admission.c). Calls across units keep every one a separate decision that
 * the instruction model can grant or refuse. */
int a733_stage2_remote_writers_excluded(void);
uint32_t a733_stage2_remote_writers_mask(void);
int a733_stage2_cpu_cache_owned(void);
int a733_stage2_cpu_retained(void);
int a733_stage2_reset_policy(int consumed);
int a733_stage2_watchdog_state(int consumed);
int a733_stage2_gate_entry(uint32_t *record);
int a733_stage2_entry_state(void);
int a733_stage2_hashing(int on);

static int admit(void *context, uintptr_t token, enum sunxi_mmc_kind kind, uint32_t module_hz)
{
    (void)context;
    if (token != (uintptr_t)&card || kind != SUNXI_MMC_SD) return 0;
    admitted = a733_stage2_card_admission(module_hz) == 1;
    return admitted;
}
/* One owner and no scheduler; only a granted admission is retained, and
 * the card must still be present before every poll. */
static int retained(void *context, uintptr_t token)
{
    (void)context;
    return admitted && token == (uintptr_t)&card && a733_stage2_card_present() == 1;
}
/* FIFO data moves only through read_fifo. */
static int read32(void *context, uint32_t offset, uint32_t *value)
{
    (void)context;
    if (!value || offset > 0x300 || (offset & 3) || offset == 0x200) return 0;
    __asm__ volatile("dsb sy" ::: "memory");
    *value = *(volatile const uint32_t *)(uintptr_t)(SDC0 + offset);
    __asm__ volatile("dsb sy" ::: "memory");
    return 1;
}
/* Read-only identification and transfer commands; no write direction or FIFO
 * write. Clock-update commands (bit 21) carry no card command. */
static int write32(void *context, uint32_t offset, uint32_t value)
{
    (void)context;
    if (offset > 0x300 || (offset & 3) || offset == 0x200 ||
        !a733_mmc_dma_value((uintptr_t)descriptors,offset,value)) return 0;
    if (offset == 0x18 && !(value & (1u << 21))) {
        if (value & (1u << 10)) return 0;
        switch (value & 63u) {
        case 0: case 2: case 3: case 6: case 7: case 8: case 9: case 13: case 16:
        case 17: case 18: case 41: case 51: case 55: break;
        default: return 0;
        }
    }
    if (offset == SUNXI_SMHC_CMD && (value & SUNXI_SMHC_CMD_DATA)) {
        uint32_t g,base;
        if (!read32(0,SUNXI_SMHC_GCTRL,&g)) return 0;
        if ((g & SUNXI_SMHC_GCTRL_DMA_ENABLE) &&
            (!dma_owned || !read32(0,SUNXI_SMHC_DLBA,&base) || base != (uint32_t)((uintptr_t)descriptors >> 2))) return 0;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    *(volatile uint32_t *)(uintptr_t)(SDC0 + offset) = value;
    __asm__ volatile("dsb sy" ::: "memory");
    return 1;
}
static int read_fifo(void *context, uint32_t *words, unsigned count)
{
    (void)context;
    if (!words || !count || count > SUNXI_MMC_FIFO_WORDS) return 0;
    __asm__ volatile("dsb sy" ::: "memory");
    for (unsigned i = 0; i < count; ++i)
        words[i] = *(volatile const uint32_t *)(uintptr_t)(SDC0 + 0x200);
    __asm__ volatile("dsb sy" ::: "memory");
    return 1;
}
static int write_fifo(void *context, const uint32_t *words, unsigned count)
{
    (void)context; (void)words; (void)count;
    return 0;
}
static int barrier(void *context)
{
    (void)context;
    __asm__ volatile("dsb sy" ::: "memory");
    return 1;
}
/* CNTFRQ_EL0 reads zero after boot0; the board counter runs at 24 MHz.
 * counter_runs() has seen it advance before any deadline is taken. */
static int now_us(void *context, uint64_t *value)
{
    (void)context;
    uint64_t n=counter();
    if (!value || n<last_counter || (n==last_counter && ++stalled_samples>=COUNTER_SAMPLES)) return 0;
    if (n!=last_counter) stalled_samples=0;
    last_counter=n;
    *value=n/24u;
    return lifetime_end && *value<lifetime_end;
}
/* Shared with bounded admission and module-clock transitions. */
int a733_stage2_time_valid(void)
{ uint64_t now; return now_us(0,&now); }
static int sd_module(void *context,uintptr_t token,unsigned divisor)
{
    (void)context;
    return token==(uintptr_t)&card && admitted && a733_stage2_time_valid() &&
        a733_stage2_card_module(divisor)==1 && a733_stage2_time_valid();
}
/* Checking the offset rejects addresses on both sides of the window.
 * These windows end below UINT64_MAX and callers pass nonempty extents. */
static inline int payload_within(uint64_t base,uint64_t span,uint64_t first,uint64_t bytes)
{
    uint64_t offset=first-base;
    return offset<span && bytes<=span-offset;
}
static int dma_range(const void *buffer,size_t bytes)
{
    uintptr_t first=(uintptr_t)buffer;
    return !(first&63u) && bytes && !(bytes&511u) && bytes<=CHUNK_BYTES &&
        (payload_within((uintptr_t)chunk,sizeof(chunk),first,bytes) ||
         payload_within(LOAD_BASE,LOAD_LIMIT-LOAD_BASE,first,bytes) ||
         payload_within(AREA_BASE,AREA_LIMIT-AREA_BASE,first,bytes));
}
/* Entry owns the uncached physical ranges. These barriers transfer ownership;
 * the core calls AFTER only after OWN, IDMAC idle and both reset completions. */
static int dma_sync(void *context,uint8_t *buffer,size_t bytes,unsigned phase)
{
    (void)context;
    uint64_t sctlr;
    __asm__ volatile("mrs %0,sctlr_el3" : "=r"(sctlr));
    if ((sctlr&UINT64_C(0x02000005)) || buffer!=card.borrowed || bytes!=card.borrowed_bytes ||
        !dma_range(buffer,bytes) || phase>SUNXI_MMC_DMA_AFTER || dma_owned!=phase ||
        !a733_stage2_time_valid()) return 0;
    __asm__ volatile("dsb sy" ::: "memory");
    dma_owned=phase==SUNXI_MMC_DMA_BEFORE;
    ++a733_stage2_report.reserved1[21];
    return 1;
}

/* Every SD deadline is a counter value. A counter that boot0 left stopped
 * or disabled would never reach one, and a silent controller would then
 * hold the polling loops forever. */
static int counter_runs(void)
{
    uint64_t first = counter();
    for (unsigned i = 0; i < COUNTER_SAMPLES; ++i)
        if (counter() > first) {
            last_counter=counter();
            lifetime_end=last_counter/24u+LIFETIME_US;
            return 1;
        }
    return 0;
}
static void record(void)
{
    struct sunxi_mmc_result r;
    if (!sunxi_mmc_take(&card, &r)) return;
    a733_stage2_report.mmc_error = r.error;
    a733_stage2_report.mmc_interrupts = r.interrupts;
    a733_stage2_report.mmc_status = r.status;
    a733_stage2_report.mmc_response = r.response;
}
static int card_open(void)
{
    struct sunxi_mmc_config config = {
        .ops = {.read32=read32,.write32=write32,.barrier=barrier,.now_us=now_us,
            .admit=admit,.retained=retained,.sd_module=sd_module,.read_fifo=read_fifo,
            .write_fifo=write_fifo,.dma_sync=dma_sync},
        .token = (uintptr_t)&card, .kind = SUNXI_MMC_SD,
        .module_hz = 400000, .voltage_mask = 0x00300000,
        .sd_profile=SUNXI_MMC_SD_HIGH_SPEED4,.dma=descriptors,.dma_slots=sizeof descriptors / sizeof *descriptors,
    };
    uint64_t now;
    if (!sunxi_mmc_init(&card, &config) || !now_us(0, &now) ||
        !sunxi_mmc_open(&card, now + OPEN_US)) return 0;
    while (card.state == SUNXI_MMC_IDENTIFY) sunxi_mmc_poll(&card);
    if (card.state != SUNXI_MMC_READY) { record(); return 0; }
    a733_stage2_report.card_sectors = card.card.sectors;
    a733_stage2_report.reserved1[16]=card.card.timing;
    a733_stage2_report.reserved1[17]=card.card.card_hz;

    /* The OS may switch to UHS. Both bus modes must select the same layout. */
    if (!now_us(0, &now) || !sunxi_mmc_sd_status(&card, chunk, now + READ_US)) return 0;
    while (card.state == SUNXI_MMC_READING) sunxi_mmc_poll(&card);
    const size_t received = card.result.received;
    record();
    if (card.state != SUNXI_MMC_READY || a733_stage2_report.mmc_error != SUNXI_MMC_OK ||
        received != SUNXI_MMC_SD_STATUS_BYTES) return 0;
    uint32_t au = sunxi_mmc_au_sectors(chunk, 0), uhs = sunxi_mmc_au_sectors(chunk, 1);
    card_unit = au > uhs ? au : uhs;
    return 1;
}
static int card_read(uint64_t sector, uint32_t blocks, void *buffer)
{
    uint64_t now;
    if (!dma_range(buffer,(size_t)blocks*SUNXI_MMC_BLOCK_BYTES) ||
        card.state != SUNXI_MMC_READY || !now_us(0, &now) ||
        !sunxi_mmc_read(&card, sector, blocks, buffer, blocks * SUNXI_MMC_BLOCK_BYTES,
                        now + READ_US)) return 0;
    while (card.state == SUNXI_MMC_READING) sunxi_mmc_poll(&card);
    if (gated) { /* Keep the gate's 16 s WDT0 from expiring. */
        *(volatile uint32_t *)(uintptr_t)0x0205000c = 0x14af;
        restarted = counter();
    }
    int done = card.state == SUNXI_MMC_DONE;
    record();
    if (done) { ++a733_stage2_report.reserved1[18]; a733_stage2_report.reserved1[19]+=(uint64_t)blocks*512u; }
    return done && !dma_owned && card.state == SUNXI_MMC_READY;
}

static int header_read(uint64_t sector,struct slot_header *header)
{
    if (!card_read(sector,1,chunk)) return 0;
    memcpy(header,chunk,sizeof(*header));
    return 1;
}
/* Completion of the final read already returned IDMAC ownership. Stop only
 * an idle controller; do not reset a transfer whose completion is uncertain.
 * IDMAC is off when DMAC's enable (7) and reset (0) bits read clear, as the
 * core and the OS close test it. The A733 manual (11.3.8.25) defines only
 * bits 31 (write-only), 7, 1 and 0 of DMAC; bits 30:8 are reserved and need
 * not read 0. */
static int card_stop(void)
{
    uint32_t v;
    uint64_t now,deadline;
    if (stopped || !card.initialized) return 1;
    if (card.state!=SUNXI_MMC_READY || dma_owned || card.borrowed ||
        !a733_stage2_card_present() || !now_us(0,&now)) return 0;
    deadline=now+1000u;
    if (!read32(0,SUNXI_SMHC_GCTRL,&v) || (v&0x27u) ||
        !read32(0,SUNXI_SMHC_DMAC,&v) || DMAC_SEEN(v) || (v&(SUNXI_SMHC_DMAC_RESET|SUNXI_SMHC_DMAC_ON)) ||
        !read32(0,SUNXI_SMHC_IDST,&v) || (v&SUNXI_SMHC_IDST_ERRORS) || SUNXI_SMHC_IDST_STATE(v) ||
        !read32(0,SUNXI_SMHC_STATUS,&v) || (v&SUNXI_SMHC_STATUS_BUSY) ||
        !read32(0,SUNXI_SMHC_CMD,&v) || (v&SUNXI_SMHC_CMD_START) ||
        !write32(0,SUNXI_SMHC_CLKCR,0) || !write32(0,SUNXI_SMHC_CMD,SUNXI_SMHC_UPDATE)) return 0;
    do {
        if (!now_us(0,&now) || now>=deadline || !a733_stage2_card_present() ||
            !read32(0,SUNXI_SMHC_CMD,&v)) return 0;
    } while (v&SUNXI_SMHC_CMD_START);
    if (!read32(0,SUNXI_SMHC_CLKCR,&v) || v || !a733_stage2_card_gate()) return 0;
    stopped=1;
    a733_stage2_report.reserved1[20]=1;
    return 1;
}

static int zero(const void *p, size_t n)
{
    const uint8_t *b = p;
    for (size_t i = 0; i < n; ++i) if (b[i]) return 0;
    return 1;
}
static int disjoint(uint64_t a, uint64_t an, uint64_t b, uint64_t bn)
{ return a + an <= b || b + bn <= a; }
/* Extent 0 is the image, below the monitor. Any later extent is an asset in
 * the same range or an extent of the application image area. */
static int extent_valid(const struct slot_header *h, unsigned i)
{
    const struct slot_extent *e = &h->extent[i];
    uint64_t sectors = (e->bytes + SUNXI_MMC_BLOCK_BYTES - 1) / SUNXI_MMC_BLOCK_BYTES;
    uint64_t total = card.card.sectors;
    if (i ? e->kind < EXTENT_ASSET || e->kind > EXTENT_AREA : e->kind != EXTENT_IMAGE)
        return 0;
    int area = e->kind == EXTENT_AREA;
    uint64_t base = area ? AREA_BASE : LOAD_BASE;
    uint64_t span = area ? AREA_LIMIT-AREA_BASE : LOAD_LIMIT-LOAD_BASE;
    if (e->reserved || !e->bytes ||
        e->first_sector < BOOT_AREA_SECTORS ||
        (card_unit == A733_CARD_WIDE_UNIT && !a733_card_payload_valid(card_unit, h->slot, e->first_sector, sectors)) ||
        e->first_sector > total || sectors > total - e->first_sector ||
        !payload_within(base, span, e->load, e->bytes))
        return 0;
    for (unsigned j = 0; j < i; ++j) {
        const struct slot_extent *o = &h->extent[j];
        uint64_t other = (o->bytes + SUNXI_MMC_BLOCK_BYTES - 1) / SUNXI_MMC_BLOCK_BYTES;
        if (!disjoint(e->load, e->bytes, o->load, o->bytes) ||
            !disjoint(e->first_sector, sectors, o->first_sector, other)) return 0;
    }
    return 1;
}
static unsigned header_check(const struct slot_header *h, unsigned slot)
{
    uint8_t digest[32];
    if (h->magic != SLOT_MAGIC) return HEADER_ABSENT;
    storage_digest_bytes(h, offsetof(struct slot_header, sha256), digest);
    if (memcmp(digest, h->sha256, sizeof(digest))) return HEADER_DIGEST;
    if (h->version != SLOT_VERSION || h->slot != slot || !h->generation ||
        h->inverse_generation != ~h->generation || !h->count || h->count > SLOT_EXTENTS ||
        (h->flags > SLOT_FLAG_AUTONOMOUS && h->flags != (SLOT_FLAG_AUTONOMOUS | SLOT_FLAG_PENDING)) ||
        h->reserved0[0] || h->reserved0[1] ||
        /* The image refuses a contract that does not name its build ID, and after entry only the watchdog's expiry
         * returns the board. A header without one (a slot written before the header carried it) is refused here,
         * where the other slot can still be tried. */
        zero(h->build_id, sizeof(h->build_id)))
        return HEADER_FIELDS;
    for (unsigned i = 0; i < SLOT_EXTENTS; ++i)
        if (i < h->count ? !extent_valid(h, i) : !zero(&h->extent[i], sizeof(h->extent[i])))
            return HEADER_FIELDS;
    const struct slot_extent *image = &h->extent[0];
    if ((h->entry & 3) || !payload_within(image->load,image->bytes,h->entry,1))
        return HEADER_FIELDS;
    return h->flags & SLOT_FLAG_PENDING ? HEADER_PENDING : HEADER_VALID;
}

/* Older cards have variable slot allocations. A trial can become permanent,
 * so require both payloads below FAT32 and in separate allocation units. */
static int trial_layout(void)
{
    for (unsigned s = 0; s < 2; ++s) {
        for (unsigned i = 0; i < headers[s].count; ++i) {
            const struct slot_extent *e = &headers[s].extent[i];
            uint64_t end = e->first_sector + (e->bytes + 511) / 512;
            if (!a733_card_payload_valid(card_unit, s, e->first_sector, end - e->first_sector)) return 0;
            if (!s) continue;
            for (unsigned j = 0; j < headers[0].count; ++j) {
                const struct slot_extent *o = &headers[0].extent[j];
                const uint64_t mask = ~(uint64_t)(card_unit - 1);
                if ((o->first_sector & mask) < end &&
                    (e->first_sector & mask) < o->first_sector + (o->bytes + 511) / 512) return 0;
            }
        }
    }
    return 1;
}
/* Copy each extent to its load address, then hash those destination bytes;
 * with the data cache disabled the digest covers memory, not a cached copy.
 * Accumulates SHA-256 ticks into *hash_ticks_out so the timeline separates
 * card read time from hash time without reordering the chunked loop. */
static unsigned load(const struct slot_header *h, uint64_t *failed, uint64_t *hash_ticks_out)
{
    uint64_t hash_ticks = 0;
    for (unsigned i = 0; i < h->count; ++i) {
        const struct slot_extent *e = &h->extent[i];
        uint8_t *target = (uint8_t *)(uintptr_t)e->load, digest[32];
        struct storage_digest d;
        storage_digest_init(&d);
        for (uint64_t done = 0; done < e->bytes; ) {
            uint64_t n=e->bytes-done<CHUNK_BYTES?e->bytes-done:CHUNK_BYTES;
            /* Only full blocks wholly inside this extent go directly to RAM.
             * Header sectors, unaligned targets and a partial tail use bounce. */
            int direct=!((uintptr_t)(target+done)&63u) && n>=512u;
            if (direct) n&=~UINT64_C(511);
            uint32_t blocks=(uint32_t)((n+511u)/512u);
            if (!card_read(e->first_sector+done/512u,blocks,direct?target+done:chunk)) {
                *failed=i;
                return LOAD_READ;
            }
            if (!direct) memcpy(target+done,chunk,(size_t)n);
            __asm__ volatile("dsb sy" ::: "memory");
            uint64_t h0 = counter();
            int hashed = a733_stage2_time_valid() && storage_digest_add_extensions(&d,target+done,(size_t)n);
            hash_ticks += counter() - h0;
            if (!hashed) {
                *failed=i;
                return LOAD_READ;
            }
            done+=n;
        }
        uint64_t h0 = counter();
        storage_digest_end(&d, digest);
        hash_ticks += counter() - h0;
        if (memcmp(digest, e->sha256, sizeof(digest))) {
            *hash_ticks_out += hash_ticks;
            *failed = i;
            return LOAD_DIGEST;
        }
    }
    *hash_ticks_out += hash_ticks;
    return LOAD_DONE;
}

/* Same sequence as monitor_reset, without the cache clean: the data cache
 * has stayed disabled since cold entry. ROM entry 0x20 requests FEL. */
static _Noreturn void rom_return(void)
{
    __asm__ volatile("ic iallu\n dsb sy\n isb" ::: "memory");
    *(volatile uint32_t *)UINT64_C(0x08001004) = 0x20;
    *(volatile uint32_t *)UINT64_C(0x08001008) = 0;
    a733_cpu_reset_aarch32();
}
static void publish(uint64_t status, uint64_t detail)
{
    a733_stage2_report.status = status;
    a733_stage2_report.detail = detail;
    a733_stage2_report.end_counter = counter();
    __asm__ volatile("dsb sy" ::: "memory");
    a733_stage2_report.magic = REPORT_MAGIC;
    __asm__ volatile("dsb sy" ::: "memory");
}
static _Noreturn void finish(uint64_t status, uint64_t detail)
{
    a733_mark_word(A733_MARK_ESR, (uint32_t)detail);
    a733_mark_word(A733_MARK_ELR, (uint32_t)a733_stage2_report.mmc_error);
    a733_mark_word(A733_MARK_FAR, (uint32_t)a733_stage2_report.mmc_interrupts);
    uint32_t fault = A733_MARK_FINISH | (uint32_t)(status & 0xffu);
    a733_mark_word(A733_MARK_FAULT, fault);
    /* A park replaces the ROM return; bits 15:8 name why (11 or 12). */
    uint64_t park = !card_stop() ? 11 : a733_stage2_cpu_retained() ? 12 : 0;
    if (park) {
        a733_mark_word(A733_MARK_FAULT, fault | (uint32_t)park << 8);
        publish(park, status);
#ifdef A733_STAGE2_STOP_ARMED
        /* A park waits for WDT0, which a system reset does not need: the reset
         * also stops the controller and the retained cores that kept the ROM
         * return from running. */
        system_reset();
#endif
        for (;;) __asm__ volatile("wfe");
    }
    publish(status, detail);
    rom_return();
}

static uint32_t rd(uintptr_t address)
{
    __asm__ volatile("dsb sy" ::: "memory");
    uint32_t value = *(volatile const uint32_t *)address;
    __asm__ volatile("dsb sy" ::: "memory");
    return value;
}
static void wr(uintptr_t address, uint32_t value)
{
    __asm__ volatile("dsb sy" ::: "memory");
    *(volatile uint32_t *)address = value;
    __asm__ volatile("dsb sy" ::: "memory");
}
#ifdef A733_STAGE2_STOP_ARMED
/* The stop's return to FEL without WDT0: WDT_SRST_REG (A733 manual 8.3.6.3)
 * takes the key 0x16aa with bit 0 and resets the system. From FEL on port 3-3
 * it reset the board in 0.57 s through the gate's warm path, with WDT0 in
 * mode 0 and GP2 and the marker kept (docs/designs/card-boot.md, stage 0).
 * The manual asks for the watchdog to be off, so WDT0 is disarmed first. If
 * the board still runs SRST_WAIT_MS later, the reset did not happen: the
 * gate's arming is written again from mode 0 in the gate's order (output,
 * configuration, mode, restart), the arming the board has shown to expire
 * after boot0, and the caller goes on. */
#define SRST_WAIT_MS 100u
static void system_reset(void)
{
    /* The gate's warm path refuses a nonzero ROM redirect word and parks
     * without WDT0, so any return would strand the board (failure mode F2).
     * Every contact has read them zero; a nonzero one is cleared here and
     * named by step 0x0e02. */
    static const uintptr_t redirect[] = {0x070501c0, 0x070501c4, 0x070501d4};
    for (unsigned i = 0; i < 3; ++i)
        if (rd(redirect[i])) { wr(redirect[i], 0); mark(0x0e02); }
    wr(0x02050014, 0x16aa0000);
    wr(0x02050008, 0x16aa0001);
    const uint64_t from = counter();
    while (counter() - from < (uint64_t)SRST_WAIT_MS * A733_SMP_COUNTER_HZ / 1000u) {}
    wr(0x02050018, 0x16aa0002);
    wr(0x02050010, 0x16aa0001);
    wr(0x02050014, 0x16aa00b1);
    wr(0x0205000c, 0x14af);
    restarted = counter();
}
/* The expiry diagnostic uses the same wait before and after its reset
 * fallback. Share the loop within the fixed cold-report boundary. */
static __attribute__((noinline)) void wait_expiry(void)
{
    while (counter() - restarted < (uint64_t)STOP_WAIT_S * A733_SMP_COUNTER_HZ) {}
}
#else
/* Rule 2 of docs/designs/card-boot.md: the gate's 0xb1 arming is the only
 * WDT0 arming in a card boot. The OS keeps it: stage 2 restarts it once more
 * and the OS renews it with the restart key alone, so a hang in the OS, or
 * its stop, ends in the gate's expiry and the warm path to FEL. The state is
 * read again first (mode 0xb1, configuration 1, output 2, no redirect, GP2
 * clear); the return value is the restart's counter value, 0 if refused. */
static uint64_t keep(void)
{
    if (!gated || !a733_stage2_watchdog_state(1)) return 0;
    wr(0x0205000c, 0x14af);
    restarted = counter();
    mark(0x0e00);
    return restarted;
}
#endif
#ifndef A733_STAGE2_STOP_ARMED
/* Close the console UART0 that boot0 opened, so the OS starts with UART0 as
 * the FEL path leaves it: gate and reset off. Stage 2 never writes UART0, so
 * boot0's output is its last. The Bluetooth controller's UART1 needs the shared
 * APB_UART parent above 24 MHz, and apps/os/bluetooth.c refuses to move that
 * parent under an open UART0 (parent_setup, detail 0x10; card boot
 * 1797207788747197845-abb568fa failed the controller with detail 16). UART0's bus clock gate is bit 0 and its reset
 * bit 16 of CCU+0xe00 (drivers/uart/a733_uart_bus.c). With both set, the
 * transmitter is left to empty first (LSR bit 6, TEMT): boot0's last line
 * finished long before, and a full 64-byte FIFO at 115200 baud takes 5.6 ms,
 * so CONSOLE_DRAIN_MS bounds the wait; a line still sending then loses its
 * tail. Then reset is asserted and, 10 us later, the gate closed, in the
 * OS's own UART close order (apps/os/bluetooth.c). */
#define CONSOLE_BGR 0x02002e00u
#define CONSOLE_LSR 0x02500014u
#define CONSOLE_DRAIN_MS 10u
static void console_close(void)
{
    const uint32_t bgr = rd(CONSOLE_BGR);
    if (!(bgr & 0x10001u)) return;
    if ((bgr & 0x10001u) == 0x10001u) {
        const uint64_t from = counter();
        while (!(rd(CONSOLE_LSR) & 0x40u) &&
               counter() - from < (uint64_t)CONSOLE_DRAIN_MS * A733_SMP_COUNTER_HZ / 1000u) {}
    }
    wr(CONSOLE_BGR, bgr & ~0x10000u);
    const uint64_t held = counter();
    while (counter() - held < A733_SMP_COUNTER_HZ / 100000u) {}
    wr(CONSOLE_BGR, bgr & ~0x10001u);
}
#endif
/* The OS image's contract (platform/a733-smp-cached/boot.h, version 3; docs/boot-slots.md). The slot header,
 * authenticated by its own digest, supplies the generation and the image's build ID. The epoch is the counter value
 * of the watchdog restart, and the deadlines count from it. Boot source 1 names a card boot: the image reads its
 * configuration and firmware as files from the card's FAT32 partition, so the contract names no RAM volume. The
 * magic is written last. */
static _Noreturn void enter(const struct slot_header *h)
{
    volatile struct a733_smp_contract *c =
        (volatile struct a733_smp_contract *)(uintptr_t)A733_SMP_CONTRACT_ADDRESS;
    volatile uint64_t *result = (volatile uint64_t *)(uintptr_t)A733_SMP_RESULT_ADDRESS;
    /* Each boot of a slot repeats its generation, so a result left in RAM by
     * the previous boot would read as this boot's. It moves into this report
     * before it is cleared. */
    if (result[0] == A733_OS_RESULT_MAGIC) {
        for (unsigned i = 0; i < 16; ++i) a733_stage2_report.reserved1[i] = result[i];
        result[0] = 0;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    uint64_t armed = 0;
    mark(0x0d00);
#ifdef A733_STAGE2_STOP_ARMED
    /* The stopping build never enters the OS. Any cold boot other than a
     * boot-once boot of the gate (ONCE in its record), such as a power-up,
     * returns to FEL through ROM 0x20 at once; detail 0xb1 in ESR names this
     * stop. A boot-once boot marks step 0x0e and resets the system through
     * WDT_SRST_REG, which needs no WDT0 counting. If that reset does not
     * happen, the gate's 0xb1 arming is written again (step 0x0e01) and its
     * expiry resets the board. If no reset has come STOP_WAIT_S after the last
     * restart, the build marks step 0x0f and returns to FEL through ROM 0x20,
     * so a miss of both resets still returns the board (detail 0x1b1)
     * (docs/designs/card-boot.md, stage 2). */
    if (!gated || !(a733_stage2_report.reserved1[22] & 0x1000u)) finish(WATCHDOG, 0xb1);
    a733_mark_word(A733_MARK_ESR, STOP_DETAIL);
    mark(0x0e00);
    publish(ENTERED, 0);
#ifdef A733_STAGE2_STOP_EXPIRY
    /* The expiry build measures failure mode F5 of docs/designs/card-boot.md:
     * it stops restarting WDT0 and waits for the gate's 0xb1 expiry, which
     * resets the board with LAST still at step 0x0e00 and the warm record's
     * mode 0xb1. If no reset has come STOP_WAIT_S after the last restart, it
     * marks step 0x0e03 and takes the software reset below, whose warm record
     * reads mode 0; the stop path after it is the stopping build's. */
    wait_expiry();
    mark(0x0e03);
#endif
    system_reset();
    mark(0x0e01);   /* the system reset did not happen; WDT0 0xb1 again */
    wait_expiry();
    mark(0x0f00);
    finish(WATCHDOG, 0x1b1);
#else
    /* Rule 3: a boot-once boot of the gate (ONCE in its record) enters the
     * OS, and so does any other cold boot of the gate, such as a power-up,
     * when the slot sets the autonomous-boot flag. Otherwise the boot returns
     * to FEL through ROM 0x20 (detail 0xb1), as in the stopping build. */
    if (!gated || !((a733_stage2_report.reserved1[22] & 0x1000u) || (h->flags & SLOT_FLAG_AUTONOMOUS)))
        finish(WATCHDOG, 0xb1);
    console_close();
    if (!(armed = keep())) finish(WATCHDOG, 0);
    /* The boot-loop times go back to TAG, where the OS keeps them and the gate reads them at the next hang reset. A
     * boot that cannot keep them would let a loop run unbounded: FEL instead. */
    if (loop_times) {
        a733_mark_word(A733_MARK_TAG, loop_times);
        if (rd(0x07090100) != loop_times) finish(ENTRY_REFUSED, 6);
    }
    mark(0x0f00);
#endif
    c->magic = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    c->version = 3;
    c->bytes = sizeof(struct a733_smp_contract);
    c->epoch = armed;
    c->generation = h->generation;
    c->inverse_generation = ~h->generation;
    for (unsigned i = 0; i < 32; ++i) c->build_id[i] = h->build_id[i];
    c->armed_at = armed;
    c->startup_deadline = armed + A733_BOARD_STARTUP_SECONDS * A733_SMP_COUNTER_HZ;
    c->diagnostic_deadline = A733_SMP_NO_DEADLINE;
    /* The gate's mode 0xb1 counts 16 s nominal; on the board's RC clock it
     * measured 16.97 to 18.17 s (docs/designs/card-boot.md, rule 2). */
    c->expires_at = armed + 16 * A733_SMP_COUNTER_HZ;
    /* The lease identifies this arming: the restart's counter value is this boot's own nonzero identity. No
     * admission term reads it (apps/os/admission.c). */
    c->lease = armed;
    c->watchdog_mode = 0xb1;
    c->watchdog_configuration = 1;
    c->watchdog_output = 2;
    c->fel_flag = c->redirect_flag = c->redirect_entry = c->alternate_flag = 0;
    c->boot_source = A733_BOOT_SOURCE_CARD;
    c->volume_base = c->volume_bytes = 0;
    /* A pending image gets one ordinary card boot on an early watchdog
     * reset. It cannot request itself again. Publish before contract magic. */
    c->reserved[3] = c->reserved[4] = c->reserved[5] = 0;
    if (h->flags & SLOT_FLAG_PENDING) {
        c->reserved[3] = a733_stage2_report.trial.attempt;
        c->reserved[4] = h->slot;
        c->reserved[5] = ~c->reserved[3];
        c->fel_flag = A733_CARD_FEL_BOOT_ONCE;
        wr(0x07090108, A733_CARD_FEL_BOOT_ONCE);
        if (rd(0x07090108) != A733_CARD_FEL_BOOT_ONCE) finish(ENTRY_REFUSED, 7);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    c->magic = A733_OS_CONTRACT_MAGIC;
    a733_stage2_report.reserved0[0] = armed;
    a733_stage2_report.reserved0[1] = A733_SMP_CONTRACT_ADDRESS;
    publish(ENTERED, h->entry);
    /* Caches and translation stay off; the image's entry checks EL3, the
     * primary core and SCTLR_EL3 itself. */
    __asm__ volatile("msr daifset, #15\n ic iallu\n dsb sy\n isb\n br %0" :: "r"(h->entry) : "memory");
    __builtin_unreachable();
}

static int load_slot(unsigned s, uint64_t *hash_ticks)
{
    uint64_t extent = 0;
    mark(0x0800 | s);
    a733_stage2_hashing(1);
    unsigned r = load(&headers[s], &extent, hash_ticks);
    a733_stage2_hashing(0);
    a733_stage2_report.slot[s].load = r;
    a733_stage2_report.slot[s].extent = extent;
    if (r == LOAD_READ) finish(LOAD_FAILED, a733_stage2_report.mmc_error);
    return r == LOAD_DONE;
}

/* Entered from cold-entry.S after an admitted capture, on a fresh stack with
 * zeroed stage-2 storage. Faults use the cold exception record and park. */
_Noreturn void a733_stage2_main(void)
{
    a733_stage2_report.version = 1;
    a733_stage2_report.bytes = sizeof(a733_stage2_report);
    a733_stage2_report.selected = UINT64_MAX;
    a733_stage2_report.start_counter = counter();
    const uint32_t tag = rd(0x07090100);
    a733_stage2_report.reserved1[23] = tag;
    loop_times = tag >> 25 == A733_CARD_LOOP_MAGIC >> 1 ? tag : 0;
    a733_mark_word(A733_MARK_TAG, A733_MARK_TAG_VALUE);
    /* The card first stage's cold state is consumed before anything else, so
     * its 16 s watchdog, started before boot0's DRAM training, restarts now. */
    uint32_t record = 0;
    int gate = a733_stage2_gate_entry(&record);
    mark(0x0100 | (unsigned)gate);  /* Detail 2: the gate refused its record. */
    if (gate == 2) finish(ENTRY_REFUSED, 5);
    gated = gate == 1;
    a733_stage2_report.reserved1[22] = record;
    /* The gate already consumed the request. Capture GP3 before the card
     * admission snapshot replaces it. Neither TAG nor FAULT belongs to it. */
    const unsigned request = record & 0x0700u;
    uint64_t attempt = 0, key = 0;
    if (request) {
        attempt = rd(0x0709010c) | (uint64_t)rd(0x0709011c) << 32;
        key = rd(0x07090114) | (uint64_t)rd(0x07090118) << 32;
    }
    mark(0x0200);
    if (!counter_runs()) finish(COUNTER, 0);
    mark(0x0300);
    if (a733_stage2_remote_writers_excluded() != 1)
        finish(REMOTE_WRITERS, a733_stage2_remote_writers_mask());
    mark(0x0400);
    if (a733_stage2_cpu_cache_owned() != 1) finish(CPU_CACHE, 0);
    mark(0x0500);
    if (!card_open()) finish(CARD, a733_stage2_report.mmc_error);
    unsigned valid = 0;
    for (unsigned s = 0; s < 2; ++s) {
        mark(0x0600 + (s << 8));
        uint32_t sector = a733_card_header(card_unit, s);
        if (!sector) finish(CARD, 0);
        unsigned r = header_read(sector, &headers[s]) ?
            header_check(&headers[s], s) : HEADER_READ;
        a733_stage2_report.slot[s].header = r;
        if (r==HEADER_READ) finish(CARD,a733_stage2_report.mmc_error);
        if (r == HEADER_VALID || r == HEADER_PENDING)
            a733_stage2_report.slot[s].generation = headers[s].generation;
        if (r == HEADER_VALID) valid |= 1u << s;
    }
    a733_stage2_report.reserved1[24] = counter();
    if (!valid) finish(NO_SLOT, a733_stage2_report.mmc_error);
    /* Newest generation first; equal generations try slot A first. */
    unsigned first = valid == 2 || (valid == 3 && headers[1].generation > headers[0].generation);
    uint64_t hash_ticks = 0;
    const unsigned candidate = first ^ 1;
    if (attempt && request == (candidate ? A733_CARD_FEL_RECORD_TRIAL_B : A733_CARD_FEL_RECORD_TRIAL_A) &&
        a733_stage2_report.slot[candidate].header == HEADER_PENDING &&
        headers[first].flags == SLOT_FLAG_AUTONOMOUS &&
        headers[first].generation < headers[candidate].generation &&
        key == a733_card_trial_key(card.card.cid, candidate, headers[candidate].generation, attempt) &&
        trial_layout()) {
        /* Both images can load at the same addresses. Verify the fallback
         * first and reload it if the candidate overwrites it and fails. */
        if (!load_slot(first, &hash_ticks)) finish(LOAD_FAILED, a733_stage2_report.mmc_error);
        first = candidate;
        valid |= 1u << first;
    }
    for (unsigned n = 0, s = first; n < 2; ++n, s ^= 1) {
        if (!(valid & (1u << s)) || !load_slot(s, &hash_ticks)) continue;
        a733_stage2_report.reserved1[25] = hash_ticks;
        a733_stage2_report.selected = s;
        a733_stage2_report.generation = headers[s].generation;
        mark(0x0900 | s);
        if (a733_stage2_reset_policy(gated) != 1 ||
            a733_stage2_entry_state() != 1) finish(LOADED, headers[s].entry);
        mark(0x0a00 | s);
        if (!card_stop()) finish(LOAD_FAILED,STOP_DETAIL);
        volatile struct a733_card_trial *trial = &a733_stage2_report.trial;
        trial->unit = card_unit;
        for (unsigned i = 0; i < 4; ++i) trial->cid[i] = card.card.cid[i];
        if (headers[s].flags & SLOT_FLAG_PENDING) {
            trial->attempt = attempt;
            for (unsigned i = 0; i < 32; ++i) {
                trial->candidate[i] = headers[s].sha256[i];
                trial->fallback[i] = headers[s ^ 1].sha256[i];
            }
        }
        enter(&headers[s]);
    }
    finish(LOAD_FAILED, a733_stage2_report.mmc_error);
}
