/* Native storage controller; the mechanisms are described in docs/sd-card.md. */
#include <sunstone_stack_callbacks.h>
#include "sunxi_mmc.h"
#include "sunxi_smhc.h"
#include "a733_range.h"

#define START SUNXI_SMHC_CMD_START
#define UPDATE SUNXI_SMHC_UPDATE
#define RESP SUNXI_SMHC_CMD_RESP
#define LONG SUNXI_SMHC_CMD_LONG
#define CRC SUNXI_SMHC_CMD_CRC
#define DATA SUNXI_SMHC_CMD_DATA
#define WRITE SUNXI_SMHC_CMD_WRITE
#define AUTO SUNXI_SMHC_CMD_AUTO_STOP
#define WAIT SUNXI_SMHC_CMD_WAIT
#define CC SUNXI_SMHC_INT_CMD_DONE
#define DTC SUNXI_SMHC_INT_DATA_DONE
#define ACD SUNXI_SMHC_INT_AUTO_STOP_DONE
#define ERRORS SUNXI_SMHC_MMC_ERRORS
/* Includes locked, switch and SD authentication failures. ECC-disabled is
 * informational; erase-reset is also refused in this bounded profile. */
#define CARD_ERRORS 0xffffa088u
#define OUT_OF_RANGE (1u << 31)
#define TRAN_READY 0x900u
#define BUSY SUNXI_SMHC_STATUS_BUSY
#define FIFO_EMPTY SUNXI_SMHC_STATUS_FIFO_EMPTY
#define FIFO_FULL SUNXI_SMHC_STATUS_FIFO_FULL
#define VSW SUNXI_SMHC_CMD_VOLTAGE_SWITCH
#define VSD SUNXI_SMHC_INT_VOLTAGE_DONE
#define DAT3 SUNXI_SMHC_STATUS_DAT3
/* CLKCR MASK_DAT0 (manual 11.3.8.2): clock updates ignore the DAT0 the card
 * holds low during the switch, as the board kernel's every update does. */
#define MASK_DAT0 (1u << 31)
#define S18R (1u << 24) /* ACMD41 S18R argument and S18A response bit. */
/* Board kernel sunxi-mmc.c: each sample delay passes only after 20 matching
 * CMD19 blocks (MMC_TUNING_RETRY_TIMES), and a window narrower than 12 delays
 * is unusable (sample_win_th). */
#define TUNE_WINDOW 12u
/* A CMD19 that does not complete within this time fails its delay (the vendor's wait for the request has its own timeout), counted against the cap below. */
#define TUNE_HUNG_CAP 12u
#define TUNE_TIMEOUT 0x040000ffu /* About 1.7 ms of data timeout at 150 MHz. */
#define UHS SUNXI_MMC_SD_UHS_SDR104
/* SUNXI_MMC_NO_UHS builds without the UHS-I profile: every UHS-I path is
 * behind this constant, so the compiler drops its code. */
#ifdef SUNXI_MMC_NO_UHS
#define UHS_ON 0
#else
#define UHS_ON 1
#endif
/* A read-only core has no CMD25 path, so the compiler drops every write-only
 * check behind WRITE_ON. SUNXI_MMC_NO_IRQ drops the interrupt-taken hook the
 * same way, for a caller that polls (the cold stage-2 loader). */
#ifdef SUNXI_MMC_READ_ONLY
#define WRITE_ON 0
#else
#define WRITE_ON 1
#endif
#ifdef SUNXI_MMC_NO_IRQ
#define IRQ_ON 0
#else
#define IRQ_ON 1
#endif

enum { P_IDLE, P_SD_IF, P_SD_APP, P_SD_OCR, P_MMC_QUERY, P_MMC_OCR,
       P_CID, P_RCA, P_CSD, P_SELECT, P_STATUS, P_BLOCKLEN, P_EXT,
       P_EXT_STATUS, P_READ, P_READ_STATUS, P_WRITE_PRE, P_WRITE, P_WRITE_STATUS,
       P_SD_SCR_APP, P_SD_SCR, P_SD_WIDTH_APP, P_SD_WIDTH,
       P_SD_SWITCH_CHECK, P_SD_SWITCH_SET, P_SD_CLOCK, P_SD_MODE_STATUS,
       P_SD_VOLTAGE, P_SD_SIGNAL, P_SD_UHS_CHECK, P_SD_UHS_SET, P_SD_TUNE,
       P_SD_TUNE_RECOVER, P_SD_STATUS_APP, P_SD_STATUS, P_WRITE_DMA, P_WRITE_DMA_STATUS };
/* SD physical layer 9.10 section 4.2.4.5 and the pinned Linux
 * tuning_blk_pattern_4bit: the 64-byte four-bit CMD19 tuning block. */
static const uint8_t tuning_pattern[64] = {
    0xff, 0x0f, 0xff, 0x00, 0xff, 0xcc, 0xc3, 0xcc, 0xc3, 0x3c, 0xcc, 0xff, 0xfe, 0xff, 0xfe, 0xef,
    0xff, 0xdf, 0xff, 0xdd, 0xff, 0xfb, 0xff, 0xfb, 0xbf, 0xff, 0x7f, 0xff, 0x77, 0xf7, 0xbd, 0xef,
    0xff, 0xf0, 0xff, 0xf0, 0x0f, 0xfc, 0xcc, 0x3c, 0xcc, 0x33, 0xcc, 0xcf, 0xff, 0xef, 0xff, 0xee,
    0xff, 0xfd, 0xff, 0xfd, 0xdf, 0xff, 0xbf, 0xff, 0xbb, 0xff, 0xf7, 0xff, 0xf7, 0x7f, 0x7b, 0xde };

/* Every fault records the source line of the check that raised it (result.fault_line, the first one of a request), so an error code shared by many checks names its site. */
static void fatal_at(struct sunxi_mmc *h, enum sunxi_mmc_error e, unsigned line)
{ if (h->state != SUNXI_MMC_FAULT) { h->result.error = e; h->state = SUNXI_MMC_FAULT; h->result.fault_line = (uint16_t)line; } }
#define fatal(h, e) fatal_at((h), (e), __LINE__)
/* The one rule for the CMD19 sweep: while an attempt is in flight (queued by tune_next, not yet judged by the P_SD_TUNE step), a failure that the
 * attempt itself can produce, a controller error or a card error, fails this delay and never ends the sweep; the recovery that follows resets
 * the controller. The board kernel's loop judges the delay the same way (sunxi_mmc_execute_tuning, sunxi-mmc.c:2432-2640: any error or mismatch
 * breaks the repeat loop and the delay counts as failed). Everything else stays terminal and goes through fatal(): a failed register or
 * callback (IO), a clock that went backwards (TIME), the operation deadline (TIMEOUT), lost ownership (ADMISSION), a variant mismatch, and card
 * removal, which interrupts() raises with fatal() itself. */
static void fault_at(struct sunxi_mmc *h, enum sunxi_mmc_error e, unsigned line)
{
    if (UHS_ON && h->tune_attempt && h->state != SUNXI_MMC_FAULT && (e == SUNXI_MMC_CONTROLLER || e == SUNXI_MMC_CARD)) {
        h->tune_attempt = 0; h->tune_failed = 1; h->tune_hung = 0; return;
    }
    fatal_at(h, e, line);
}
#define fault(h, e) fault_at((h), (e), __LINE__)
static int rd(struct sunxi_mmc *h, uint32_t o, uint32_t *v)
{
    if (SS_STACK_CALL(sunxi_mmc_ops.read32, h->config.ops.read32)(h->config.context, o, v) == 1) return 1;
    fault(h, SUNXI_MMC_IO); return 0;
}
static int wr(struct sunxi_mmc *h, uint32_t o, uint32_t v)
{
    if (SS_STACK_CALL(sunxi_mmc_ops.write32, h->config.ops.write32)(h->config.context, o, v) == 1) return 1;
    fault(h, SUNXI_MMC_IO); return 0;
}
static int fence(struct sunxi_mmc *h)
{
    if (SS_STACK_CALL(sunxi_mmc_ops.barrier, h->config.ops.barrier)(h->config.context) == 1) return 1;
    fault(h, SUNXI_MMC_IO); return 0;
}
static int time_ok(struct sunxi_mmc *h)
{
    uint64_t n;
    if (SS_STACK_CALL(sunxi_mmc_ops.now_us, h->config.ops.now_us)(h->config.context, &n) != 1) { fault(h, SUNXI_MMC_IO); return 0; }
    if (!a733_monotonic_advance(n, &h->last_us)) { fault(h, SUNXI_MMC_TIME); return 0; }
    if (n >= h->deadline_us) { fault(h, SUNXI_MMC_TIMEOUT); return 0; }
    return 1;
}
static void defer_command(struct sunxi_mmc *h, uint64_t delay_us)
{
    /* Sample after the observed clock/command completion, not before MMIO. */
    if (!time_ok(h)) return;
    if (!a733_deadline_after(h->last_us, delay_us, &h->retry_us)) fault(h, SUNXI_MMC_TIME);
}
/* Only source-required minimum holds need the floor-us quantization guard.
 * Poll intervals continue to use defer_command without this extra unit. */
static void defer_hold(struct sunxi_mmc *h,uint64_t delay_us)
{
    if(delay_us==UINT64_MAX){fault(h,SUNXI_MMC_TIME);return;}
    defer_command(h,delay_us+1);
}
static uint32_t bits(const uint32_t *r, unsigned start, unsigned count)
{
    unsigned word = 3 - start / 32, shift = start % 32;
    uint32_t v = r[word] >> shift;
    if (shift + count > 32) v |= r[word - 1] << (32 - shift);
    return v & ((1u << count) - 1);
}
int sunxi_mmc_capacity(enum sunxi_mmc_kind kind, const uint32_t c[4], uint32_t ocr,
                       const uint8_t ext[512], uint64_t *out)
{
    if (!a733_span_excl(c, 16) || !a733_span_excl(out, sizeof(*out)) ||
        a733_extents_overlap_prechecked((uintptr_t)c, 16, (uintptr_t)out, sizeof(*out)) ||
        (kind != SUNXI_MMC_SD && kind != SUNXI_MMC_EMMC) || !(ocr & START)) return 0;
    unsigned structure = bits(c, 126, 2), blockbits = bits(c, 80, 4);
    if ((bits(c, 84, 12) & 5u) != 5u || blockbits < 9 || blockbits > 11) return 0;
    uint64_t n;
    if (kind == SUNXI_MMC_SD) {
        if (structure > 1 || !!(ocr & (1u << 30)) != (structure == 1)) return 0;
        if (structure == 1) {
            if (blockbits != 9) return 0;
            n = ((uint64_t)bits(c, 48, 22) + 1) << 10;
        } else {
            n = ((uint64_t)bits(c, 62, 12) + 1) << (bits(c, 47, 3) + 2 + blockbits - 9);
            if (n > (1u << 22)) return 0; /* SDSC maximum 2 GiB. */
        }
    } else {
        if (!a733_span_excl(ext, 512) ||
            a733_extents_overlap_prechecked((uintptr_t)ext, 512, (uintptr_t)out, sizeof(*out)) ||
            !structure || bits(c, 122, 4) != 4 || ext[194] > 2 || ext[192] > 8 ||
            (ext[179] & 7u) || ext[183] || ext[185] || ext[61] || ext[15]) return 0;
        unsigned mode = (ocr >> 29) & 3u;
        if (mode != 0 && mode != 2) return 0;
        if (mode == 2) {
            if (ext[192] < 2) return 0;
            n = (uint32_t)ext[212] | ((uint32_t)ext[213] << 8) |
                ((uint32_t)ext[214] << 16) | ((uint32_t)ext[215] << 24);
        } else {
            uint32_t ext_sectors = (uint32_t)ext[212] | ((uint32_t)ext[213] << 8) |
                ((uint32_t)ext[214] << 16) | ((uint32_t)ext[215] << 24);
            if (ext[192] >= 2 && ext_sectors > (1u << 22)) return 0;
            n = ((uint64_t)bits(c, 62, 12) + 1) << (bits(c, 47, 3) + 2 + blockbits - 9);
            if (n > (1u << 22)) return 0;
        }
    }
    if (!n) return 0;
    *out = n; return 1;
}
int sunxi_mmc_init(struct sunxi_mmc *h, const struct sunxi_mmc_config *c)
{
    if (!a733_span_excl(h, sizeof(*h)) || !a733_span_excl(c, sizeof(*c)) ||
        a733_extents_overlap_prechecked((uintptr_t)h, sizeof(*h), (uintptr_t)c, sizeof(*c)) ||
        h->initialized || !c->ops.read32 || !c->ops.write32 || !c->ops.barrier ||
        !c->ops.now_us || !c->ops.admit || !c->ops.retained || !c->token ||
        !c->ops.read_fifo || !c->ops.write_fifo ||
        (c->kind != SUNXI_MMC_SD && c->kind != SUNXI_MMC_EMMC) ||
        c->module_hz < 200000 || c->module_hz > 800000 || (c->module_hz & 1u) ||
        (unsigned)c->sd_profile>UHS ||
        (c->sd_profile&&(c->kind!=SUNXI_MMC_SD||!c->ops.sd_module)) ||
        (c->sd_profile==UHS&&(!UHS_ON||!c->ops.sd_signal)) ||
        !c->voltage_mask || (c->voltage_mask & ~0x00300000u)) return 0;
    if (c->dma) {
        uintptr_t base = (uintptr_t)c->dma;
        if (!c->ops.dma_sync || !sunxi_mmc_dma_span(base, c->dma_slots)) return 0;
        size_t bytes = c->dma_slots * sizeof *c->dma;
        /* The object spans and descriptor span passed admission above. */
        if (a733_extents_overlap_prechecked((uintptr_t)h, sizeof(*h), base, bytes) ||
            a733_extents_overlap_prechecked((uintptr_t)c, sizeof(*c), base, bytes)) return 0;
    } else if (c->dma_slots) return 0;
    /* Read-only builds cannot borrow write-snapshot memory. */
    if (!WRITE_ON && c->pio_snapshot) return 0;
    if (WRITE_ON && c->write_dma_segment &&
        !sunxi_mmc_dma_write_blocks(c->dma_slots,c->write_dma_segment)) return 0;
    if (WRITE_ON && c->pio_snapshot) {
        if (c->pio_snapshot_bytes < SUNXI_MMC_BLOCK_BYTES ||
            !a733_ranges_disjoint(h, sizeof(*h), c->pio_snapshot, c->pio_snapshot_bytes) ||
            !a733_ranges_disjoint(c, sizeof(*c), c->pio_snapshot, c->pio_snapshot_bytes) ||
            (c->dma && !a733_ranges_disjoint((const void *)c->dma, c->dma_slots * sizeof *c->dma,
                                             c->pio_snapshot, c->pio_snapshot_bytes))) return 0;
    } else if (c->pio_snapshot_bytes) return 0;
    *h = (struct sunxi_mmc){0};
    h->config = *c;
    h->initialized = 1;
    return 1;
}
int sunxi_mmc_observe_s18(struct sunxi_mmc *h)
{
    if (!h || !h->initialized || h->entered || h->state != SUNXI_MMC_COLD || h->config.kind != SUNXI_MMC_SD || h->config.sd_profile == UHS) return 0;
    h->observe_s18 = 1; return 1;
}

int sunxi_mmc_reenter(struct sunxi_mmc *h)
{
    if (!UHS_ON || !h || !h->initialized || h->entered || h->state != SUNXI_MMC_COLD || h->config.kind != SUNXI_MMC_SD ||
        h->config.sd_profile != UHS || h->observe_s18) return 0;
    h->reenter = 1; return 1;
}
int sunxi_mmc_sdr25_only(struct sunxi_mmc *h)
{
    if (!UHS_ON || !h || !h->initialized || h->entered || h->state != SUNXI_MMC_COLD || h->config.kind != SUNXI_MMC_SD ||
        h->config.sd_profile != UHS) return 0;
    h->sdr25_only = 1; h->ceil1 = 2; return 1;
}
int sunxi_mmc_set_ceiling(struct sunxi_mmc *h, unsigned timing)
{
    if (!UHS_ON || !h || !h->initialized || h->entered || h->state != SUNXI_MMC_COLD || h->config.kind != SUNXI_MMC_SD ||
        h->config.sd_profile != UHS || timing > 3) return 0;
    h->ceil1 = (uint8_t)(timing + 1); h->sdr25_only = timing < 2; return 1;
}
/* The ceiling in force: 3 unless lowered (ceil1 holds ceiling + 1, zero for none). */
static unsigned ceiling_of(const struct sunxi_mmc *h) { return h->ceil1 ? (unsigned)h->ceil1 - 1u : 3u; }
static void mode_note(struct sunxi_mmc *h, unsigned from, unsigned to, enum sunxi_mmc_mode_reason why, const struct sunxi_mmc *fault)
{
    if (h->card.mode_steps < SUNXI_MMC_MODE_LOG)
        h->card.mode_log[h->card.mode_steps] = (struct sunxi_mmc_mode_event){(uint8_t)from, (uint8_t)to, (uint8_t)why, h->card.signal_1v8,
            fault ? (uint8_t)fault->result.error : 0u, fault ? (uint8_t)fault->protocol : 0u, fault ? (uint16_t)(fault->result.interrupts & 0xffffu) : 0u,
            fault ? (uint16_t)(fault->result.tbc0 / 512u > UINT16_MAX ? UINT16_MAX : fault->result.tbc0 / 512u) : 0u, fault ? fault->result.desc_index : 0u,
            fault ? sunxi_mmc_idst4(fault->result.dma_status) : 0u, fault ? sunxi_mmc_piece_class(fault->write_request.blocks) : 0u};
    if (h->card.mode_steps < 255) ++h->card.mode_steps;
}

int sunxi_mmc_expire_transfer(struct sunxi_mmc *h, uint64_t now)
{
    if (!h || !h->initialized || now < h->deadline_us || now < h->last_us ||
        (h->state != SUNXI_MMC_READING && h->state != SUNXI_MMC_WRITING)) return 0;
    h->last_us = now;
    fatal(h, SUNXI_MMC_TIMEOUT);
    return 1;
}

int sunxi_mmc_recoverable(const struct sunxi_mmc *h)
{
    return UHS_ON && h && h->initialized && h->state == SUNXI_MMC_FAULT && h->config.kind == SUNXI_MMC_SD &&
           h->config.sd_profile == UHS && (h->result.error == SUNXI_MMC_CONTROLLER || h->result.error == SUNXI_MMC_CARD || h->result.error == SUNXI_MMC_TIMEOUT);
}
int sunxi_mmc_restart(struct sunxi_mmc *h, unsigned ceiling, enum sunxi_mmc_mode_reason why, uint64_t deadline)
{
    if (!UHS_ON || !h || !h->initialized || h->entered || h->config.kind != SUNXI_MMC_SD || h->config.sd_profile != UHS || ceiling > 3 ||
        deadline <= h->last_us || !h->config.ops.sd_module || (h->state != SUNXI_MMC_READY && !sunxi_mmc_recoverable(h))) return 0;
    struct sunxi_mmc fresh = {0};
    fresh.config = h->config; fresh.initialized = 1; fresh.irq_taken = h->irq_taken; fresh.irq_context = h->irq_context; fresh.last_us = h->last_us;
    fresh.borrowed = h->borrowed; fresh.borrowed_bytes = h->borrowed_bytes;
    fresh.card.signal_1v8 = h->card.signal_1v8; fresh.card.mode_steps = h->card.mode_steps;
    fresh.card.tuning_200_attempted = h->card.tuning_200_attempted;
    fresh.card.tuning_200_start = h->card.tuning_200_start;
    fresh.card.tuning_200_width = h->card.tuning_200_width;
    for (unsigned i = 0; i < SUNXI_MMC_MODE_LOG; ++i) fresh.card.mode_log[i] = h->card.mode_log[i];
    fresh.reenter = h->card.signal_1v8; fresh.ceil1 = (uint8_t)(ceiling + 1); fresh.sdr25_only = ceiling < 2;
    mode_note(&fresh, h->card.timing, ceiling < 3 && ceiling < h->card.timing ? ceiling : h->card.timing, why,
              h->state == SUNXI_MMC_FAULT ? h : NULL);
    fresh.restart = 1; fresh.deadline_us = deadline; fresh.state = SUNXI_MMC_IDENTIFY;
    *h = fresh; return 1;
}
/* The steps before the cold setup of a restart: reset the controller, clear the transfer state, stop the card clock with DAT0 masked (a card that was mid-read
 * may still hold it), and return the module to the identification clock. */
static void restart_step(struct sunxi_mmc *h)
{
    uint32_t v;
    switch (h->restart) {
    case 1:
        if (!rd(h, 0, &v) || !wr(h, 0, v | 7u)) return;
        ++h->restart; return;
    case 2:
        if (!rd(h, 0, &v) || (v & 7u)) return;
        if (!wr(h, 0x30, 0) || !wr(h, 0x8c, 0) || !wr(h, 0x80, 0) || (h->config.dma && !wr(h, 0x88, 0x337u)) || !rd(h, 0x38, &v) || !wr(h, 0x38, v & 0xffffu) ||
            !rd(h, 0x100, &v) || !wr(h, 0x100, v & ~0x1fff0005u) || !wr(h, 4, MASK_DAT0) || !fence(h) || !wr(h, 0x18, UPDATE)) return;
        ++h->restart; return;
    case 3:
        if (!rd(h, 0x18, &v) || (v & START)) return;
        if (!rd(h, 0x38, &v) || !wr(h, 0x38, v & 0xffffu) || !wr(h, 4, 0) || !rd(h, 4, &v)) return;
        if (v) { fault(h, SUNXI_MMC_CONTROLLER); return; }
        if (h->borrowed && h->config.dma) {
            if (!rd(h, SUNXI_SMHC_DMAC, &v) || (v & SUNXI_SMHC_DMAC_DEFINED) ||
                !rd(h, SUNXI_SMHC_IDST, &v) || SUNXI_SMHC_IDST_STATE(v) || !fence(h)) return;
        }
        if (SS_STACK_CALL(sunxi_mmc_ops.sd_module, h->config.ops.sd_module)(h->config.context, h->config.token, SUNXI_MMC_MODULE_IDENT) != 1) { fault(h, SUNXI_MMC_IO); return; }
        ++h->restart; return;
    default:
        h->borrowed = NULL; h->borrowed_bytes = 0;
        h->restart = 0; h->restarted = 1; h->setup = 0; return;
    }
}
int sunxi_mmc_open(struct sunxi_mmc *h, uint64_t deadline)
{
    if (!h || !h->initialized || h->entered || h->state != SUNXI_MMC_COLD ||
        deadline <= h->last_us) return 0;
    h->deadline_us = deadline; h->state = SUNXI_MMC_IDENTIFY; return 1;
}
#ifdef SUNXI_MMC_READ_ONLY
/* Present only in a read-only core; the runner requires it of an image that
 * declares SUNSTONE_PROBE_STORAGE_READ_ONLY (tools/board_probe.py). */
__attribute__((used,retain)) const uint32_t sunxi_mmc_read_only_build = UINT32_C(0x52444f4e);
/* A read-only image: queue() is the only function that sets h->command, and
 * it refuses every command index outside this set, so CMD24, CMD25 and CMD38
 * (single-block write, multiple-block write, erase) never reach the controller
 * whatever the caller passes. checks/sd-read-only.py proves both facts on the
 * linked image. The set is CMD0, 1, 2, 3, 6, 7, 8, 9, 11, 13, 16, 17, 18, 19,
 * 41, 51 and 55; CMD12 is the automatic stop that the read command carries. */
#define READ_ONLY_COMMANDS ((UINT64_C(1)<<0)|(UINT64_C(1)<<1)|(UINT64_C(1)<<2)|(UINT64_C(1)<<3)|(UINT64_C(1)<<6)| \
    (UINT64_C(1)<<7)|(UINT64_C(1)<<8)|(UINT64_C(1)<<9)|(UINT64_C(1)<<11)|(UINT64_C(1)<<13)|(UINT64_C(1)<<16)| \
    (UINT64_C(1)<<17)|(UINT64_C(1)<<18)|(UINT64_C(1)<<19)|(UINT64_C(1)<<41)|(UINT64_C(1)<<51)|(UINT64_C(1)<<55))
#endif
static void queue(struct sunxi_mmc *h, unsigned protocol, uint32_t cmd, uint32_t arg,
                  uint8_t *data, size_t bytes)
{
#ifdef SUNXI_MMC_READ_ONLY
    if (!((READ_ONLY_COMMANDS >> (cmd & 63u)) & 1u)) { fault(h, SUNXI_MMC_ADMISSION); return; }
#endif
    h->protocol = (uint16_t)protocol; h->command = cmd | START;
    h->argument = arg; h->data = data; h->data_bytes = bytes; h->position = 0;
    h->command_step = 0; h->seen = 0; h->response_seen = 0; h->wait_us = 0;
    for (unsigned i = 0; i < 4; ++i) h->response[i] = 0;
}
int sunxi_mmc_read(struct sunxi_mmc *h, uint64_t first, uint32_t blocks,
                   uint8_t *buffer, size_t bytes, uint64_t deadline)
{
    unsigned dma = h && h->config.dma;
    uintptr_t base = (uintptr_t)buffer;
    /* Init admitted the owned spans, and the buffer must pass its own check. */
    if (!h || !h->initialized || h->entered || h->state != SUNXI_MMC_READY ||
        deadline <= h->last_us || !blocks || blocks > (dma ? sunxi_mmc_dma_blocks(h->config.dma_slots) : SUNXI_MMC_COMMAND_BLOCKS) ||
        bytes != (size_t)blocks * 512u || !a733_span_excl(buffer, bytes) ||
        (dma && ((base & 63u) || base > (UINT64_C(1) << 34) - bytes ||
                 a733_extents_overlap_prechecked(base, bytes, (uintptr_t)h->config.dma,
                                                h->config.dma_slots * sizeof *h->config.dma))) ||
        a733_extents_overlap_prechecked((uintptr_t)h, sizeof(*h), base, bytes) ||
        (WRITE_ON && h->config.pio_snapshot &&
         a733_extents_overlap_prechecked(base, bytes, (uintptr_t)h->config.pio_snapshot,
                                        h->config.pio_snapshot_bytes)) ||
        first >= h->card.sectors || blocks > h->card.sectors - first) return 0;
    uint64_t last = first + blocks - 1;
    if ((h->card.sector_addressed && last > UINT32_MAX) ||
        (!h->card.sector_addressed && last > UINT32_MAX / 512u)) return 0;
    uint32_t arg = (uint32_t)(h->card.sector_addressed ? first : first * 512);
    h->result = (struct sunxi_mmc_result){0}; h->deadline_us = deadline;
    h->borrowed = buffer; h->borrowed_bytes = bytes; h->state = SUNXI_MMC_READING;
    h->read_tail = blocks > 1 && blocks == h->card.sectors - first;
    h->dma_read = (uint8_t)dma;
    h->entered=1;
    int timed=time_ok(h);
    h->entered=0;
    if (!timed) return 0;
    h->read_start_us = h->last_us;
    queue(h, P_READ, (blocks == 1 ? 17u : (18u | AUTO)) | RESP | CRC | DATA | WAIT,
          arg, buffer, bytes);
    return 1;
}
/* ACMD13 (SD_STATUS): CMD55 with the card's RCA, then CMD13 with a 64-byte data block in the
 * four-bit width (SD Physical Layer Simplified Specification 9.10, section 4.10.2 and Table 4-44).
 * A read: the same bounds as sunxi_mmc_read, no card state changes. The result is received == 64. */
int sunxi_mmc_sd_status(struct sunxi_mmc *h, uint8_t *buffer, uint64_t deadline)
{
    if (!h || !h->initialized || h->entered || h->state != SUNXI_MMC_READY || h->config.kind != SUNXI_MMC_SD ||
        deadline <= h->last_us || !a733_span_excl(buffer, SUNXI_MMC_SD_STATUS_BYTES) ||
        a733_extents_overlap_prechecked((uintptr_t)h, sizeof(*h), (uintptr_t)buffer, SUNXI_MMC_SD_STATUS_BYTES)) return 0;
    h->result = (struct sunxi_mmc_result){0}; h->deadline_us = deadline;
    h->borrowed = buffer; h->borrowed_bytes = SUNXI_MMC_SD_STATUS_BYTES; h->state = SUNXI_MMC_READING;
    h->dma_read = 0; h->read_tail = 0;
    h->entered = 1;
    int timed = time_ok(h);
    h->entered = 0;
    if (!timed) return 0;
    h->read_start_us = h->last_us;
    queue(h, P_SD_STATUS_APP, 55u | RESP | CRC, (uint32_t)h->card.rca << 16, 0, 0);
    return 1;
}
/* AU_SIZE is bits 431:428 and UHS_AU_SIZE bits 395:392 of the 512-bit status, sent most significant
 * byte first (Table 4-44); Table 4-47 and Table 4-53 give the sizes: 16 KB doubling to 8 MB, then
 * 12, 16, 24, 32 and 64 MB. A UHS-I bus mode reports the unit in UHS_AU_SIZE (section 4.10.2.9).
 * Returns the unit in 512-byte sectors, or 0 when the card does not define one. */
uint32_t sunxi_mmc_au_sectors(const uint8_t status[SUNXI_MMC_SD_STATUS_BYTES], int uhs_mode)
{
    static const uint32_t sectors[16] = {0, 32, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 24576, 32768,
                                         49152, 65536, 131072};
    unsigned value = uhs_mode ? (status[14] & 15u) : (status[10] >> 4);
    if (uhs_mode && !value) value = status[10] >> 4;     /* a card that leaves UHS_AU_SIZE undefined uses AU_SIZE */
    return sectors[value];
}
#ifndef SUNXI_MMC_READ_ONLY
static int same_card(const struct sunxi_mmc_card *a,const struct sunxi_mmc_card *b)
{
    for(unsigned i=0;i<4;++i)if(a->cid[i]!=b->cid[i]||a->csd[i]!=b->csd[i])return 0;
    return a->ocr==b->ocr&&a->sectors==b->sectors&&a->rca==b->rca&&
        a->sector_addressed==b->sector_addressed&&a->ext_revision==b->ext_revision;
}
static int same_request(const struct sunxi_mmc_write_request *a,const struct sunxi_mmc_write_request *b)
{
    return a->policy_token==b->policy_token&&a->first_sector==b->first_sector&&
        a->blocks==b->blocks&&a->source==b->source&&a->bytes==b->bytes&&a->deadline_us==b->deadline_us;
}
static int writable(const struct sunxi_mmc *h)
{
    /* CSD command class4, 512-byte writes, and neither whole-card WP flag.
     * Per-group protection is never changed; a card WP error remains terminal. */
    if(!(bits(h->card.csd,84,12)&(1u<<4))||bits(h->card.csd,22,4)!=9||
       bits(h->card.csd,12,2))return 0;
    return h->config.kind!=SUNXI_MMC_EMMC||
        (!(h->ext_csd[179]&7u)&&!h->ext_csd[61]&&!h->ext_csd[15]&&!h->ext_csd[33]&&
         !(h->ext_csd[171]&5u));
}
static int write_admitted(struct sunxi_mmc *h)
{
    const struct sunxi_mmc_write_identity *i=&h->write_identity;
    if(!h->writing||!h->write_authority.admit||i->core!=(uintptr_t)h||
       i->token!=h->config.token||i->kind!=h->config.kind||!same_card(&i->card,&h->card)||
       !writable(h)||h->deadline_us!=h->write_request.deadline_us||
       h->borrowed!=h->write_request.source||h->borrowed_bytes!=h->write_request.bytes)goto fail;
    struct sunxi_mmc_write_identity identity=*i;
    struct sunxi_mmc_write_request request=h->write_request;
    struct sunxi_mmc_write_authority authority=h->write_authority;
    int result=SS_STACK_CALL(sunxi_mmc_write_authority.admit, authority.admit)(authority.context,&identity,&request);
    if(result!=1||identity.core!=(uintptr_t)h||identity.token!=h->config.token||
       identity.kind!=h->config.kind||!same_card(&identity.card,&h->card)||
       !same_card(&identity.card,&h->write_identity.card)||
       identity.core!=h->write_identity.core||identity.token!=h->write_identity.token||
       identity.kind!=h->write_identity.kind||!same_request(&request,&h->write_request)||
       authority.admit!=h->write_authority.admit||authority.context!=h->write_authority.context||
       !writable(h)||h->deadline_us!=request.deadline_us||h->borrowed!=request.source||
       h->borrowed_bytes!=request.bytes)goto fail;
    return 1;
fail: fault(h,SUNXI_MMC_ADMISSION);return 0;
}
int sunxi_mmc_write(struct sunxi_mmc *h,const struct sunxi_mmc_write_request *r,
                    const struct sunxi_mmc_write_authority *a)
{
    if(!h||!h->initialized||h->entered||h->state!=SUNXI_MMC_READY||
       !a733_span_excl(r,sizeof(*r))||!a733_span_excl(a,sizeof(*a))||!a->admit||!r->policy_token||
       a733_extents_overlap_prechecked((uintptr_t)h,sizeof(*h),(uintptr_t)r,sizeof(*r))||
       a733_extents_overlap_prechecked((uintptr_t)h,sizeof(*h),(uintptr_t)a,sizeof(*a))||
       !r->blocks||r->blocks>SUNXI_MMC_COMMAND_BLOCKS||r->bytes!=(size_t)r->blocks*512u||
       !h->config.pio_snapshot||r->bytes>h->config.pio_snapshot_bytes||
       !a733_ranges_disjoint(h->config.pio_snapshot,h->config.pio_snapshot_bytes,r->source,r->bytes)||
       !a733_ranges_disjoint(h->config.pio_snapshot,h->config.pio_snapshot_bytes,r,sizeof(*r))||
       !a733_ranges_disjoint(h->config.pio_snapshot,h->config.pio_snapshot_bytes,a,sizeof(*a))||
       !a733_span_excl(r->source,r->bytes)||
       a733_extents_overlap_prechecked((uintptr_t)h,sizeof(*h),(uintptr_t)r->source,r->bytes)||
       a733_extents_overlap_prechecked((uintptr_t)r,sizeof(*r),(uintptr_t)r->source,r->bytes)||
       a733_extents_overlap_prechecked((uintptr_t)a,sizeof(*a),(uintptr_t)r->source,r->bytes)||
       r->deadline_us<=h->last_us||r->first_sector>=h->card.sectors||
       r->blocks>h->card.sectors-r->first_sector||!writable(h))return 0;
    uint64_t last=r->first_sector+r->blocks-1;
    if((h->card.sector_addressed&&last>UINT32_MAX)||
       (!h->card.sector_addressed&&last>UINT32_MAX/512u))return 0;
    h->write_request=*r;h->write_authority=*a;
    h->write_identity=(struct sunxi_mmc_write_identity){(uintptr_t)h,h->config.token,h->config.kind,h->card};
    for(size_t n=0;n<r->bytes;++n)h->config.pio_snapshot[n]=r->source[n];
    h->result=(struct sunxi_mmc_result){0};h->deadline_us=r->deadline_us;
    h->borrowed=(uint8_t *)r->source;h->borrowed_bytes=r->bytes;
    h->writing=1;h->state=SUNXI_MMC_WRITING;
    queue(h,P_WRITE_PRE,13u|RESP|CRC|WAIT,(uint32_t)h->card.rca<<16,0,0);
    return 1;
}
/* One CMD25 write through the registered descriptor DMA area. The
 * source is read by the controller, so it must stay exclusive and cache-clean for the whole operation
 * (the adapter cleans it before the transfer); the core keeps no copy. The authority callback sees the
 * exact request as for sunxi_mmc_write and every poll re-authenticates it. A transfer is not atomic: a
 * fault retains the operation. Requires a DMA configuration. */
int sunxi_mmc_write_dma(struct sunxi_mmc *h,const struct sunxi_mmc_write_request *r,
                        const struct sunxi_mmc_write_authority *a)
{
    if(!h||!h->initialized||h->entered||h->state!=SUNXI_MMC_READY||!h->config.dma||
       !a733_span_excl(r,sizeof(*r))||!a733_span_excl(a,sizeof(*a))||!a->admit||!r->policy_token||
       a733_extents_overlap_prechecked((uintptr_t)h,sizeof(*h),(uintptr_t)r,sizeof(*r))||
       a733_extents_overlap_prechecked((uintptr_t)h,sizeof(*h),(uintptr_t)a,sizeof(*a))||
       !r->blocks||r->blocks>sunxi_mmc_dma_write_blocks(h->config.dma_slots,h->config.write_dma_segment)||r->bytes!=(size_t)r->blocks*512u||
       ((uintptr_t)r->source&63u)||(uint64_t)(uintptr_t)r->source>(UINT64_C(1)<<34)-r->bytes||
       !a733_span_excl(r->source,r->bytes)||
       a733_extents_overlap_prechecked((uintptr_t)h,sizeof(*h),(uintptr_t)r->source,r->bytes)||
       a733_extents_overlap_prechecked((uintptr_t)r,sizeof(*r),(uintptr_t)r->source,r->bytes)||
       a733_extents_overlap_prechecked((uintptr_t)a,sizeof(*a),(uintptr_t)r->source,r->bytes)||
       !a733_ranges_disjoint(r->source,r->bytes,(const void *)h->config.dma,h->config.dma_slots*sizeof(*h->config.dma))||
       r->deadline_us<=h->last_us||r->first_sector>=h->card.sectors||
       r->blocks>h->card.sectors-r->first_sector||!writable(h))return 0;
    uint64_t last=r->first_sector+r->blocks-1;
    if((h->card.sector_addressed&&last>UINT32_MAX)||
       (!h->card.sector_addressed&&last>UINT32_MAX/512u))return 0;
    h->write_request=*r;h->write_authority=*a;
    h->write_identity=(struct sunxi_mmc_write_identity){(uintptr_t)h,h->config.token,h->config.kind,h->card};
    h->result=(struct sunxi_mmc_result){0};h->deadline_us=r->deadline_us;
    h->borrowed=(uint8_t *)r->source;h->borrowed_bytes=r->bytes;
    h->writing=1;h->dma_write=1;h->dma_read=1;h->state=SUNXI_MMC_WRITING;
    h->entered=1;
    int timed=time_ok(h);
    h->entered=0;
    if(!timed)return 0;
    h->read_start_us=h->last_us;
    queue(h,P_WRITE_PRE,13u|RESP|CRC|WAIT,(uint32_t)h->card.rca<<16,0,0);
    return 1;
}
#endif /* SUNXI_MMC_READ_ONLY */
/* Where a DMA write stopped (best effort: a failed read only marks the field, it does not fault). */
static void write_where(struct sunxi_mmc *h)
{
    uint32_t t0 = 0, t1 = 0, chda = 0;
    int ok = SS_STACK_CALL(sunxi_mmc_ops.read32, h->config.ops.read32)(h->config.context, 0x48, &t0) == 1 && SS_STACK_CALL(sunxi_mmc_ops.read32, h->config.ops.read32)(h->config.context, 0x4c, &t1) == 1;
    int have_chda = SS_STACK_CALL(sunxi_mmc_ops.read32, h->config.ops.read32)(h->config.context, 0x90, &chda) == 1;
    uint32_t idst = 0, late = 0;
    if (SS_STACK_CALL(sunxi_mmc_ops.read32, h->config.ops.read32)(h->config.context, SUNXI_SMHC_IDST, &idst) == 1) h->result.dma_status = idst;
    if (SS_STACK_CALL(sunxi_mmc_ops.read32, h->config.ops.read32)(h->config.context, 0x38, &late) == 1) h->result.rint_late = late;   /* the error that the IDST card-error summary shows may have arrived after the first read */
    h->result.tbc0 = t0; h->result.tbc1 = t1; h->result.where_valid = (uint8_t)ok;
    uint32_t base = (uint32_t)(uintptr_t)h->config.dma;
    uintptr_t index = chda >= base ? (chda - base) / sizeof *h->config.dma : h->config.dma_slots;
    h->result.desc_index = !have_chda ? 62u : index >= h->config.dma_slots ?
        63u : index > 61u ? 61u : (uint8_t)index;
}
static int interrupts(struct sunxi_mmc *h)
{
    uint32_t v;
    if (!rd(h, 0x38, &v)) return 0;
    /* Bits the interrupt handler already acknowledged: read after the raw status, so none is lost to either order. */
    if (IRQ_ON && h->irq_taken) v |= SS_STACK_CALL(sunxi_mmc.irq_taken, h->irq_taken)(h->irq_context);
    h->result.interrupts = v; h->seen |= v;
    /* Bit 10 reports switch completion while the CMD11 sequence runs. */
    uint32_t errors = v & ERRORS & ~(UHS_ON && h->signal_window ? VSD : 0u);
    /* The controller's own limit on the card's busy time after written data (SMHC_WR_BUSY_TMOUT, default 0xffffff card clocks: 112 ms at 150 MHz, 336 ms at 50 MHz) raises bit 18.
     * The board kernel's error mask does not contain it and its write path waits for the card on DAT0 itself; a card that programs a piece for longer than the limit is slow, not
     * broken, and the busy wait after the data (busy_wait, with its own deadline) bounds it. The bit is cleared and counted, also when it
     * rises while the status command after the data waits for the card. */
    if ((errors & (1u << 18)) && (WRITE_ON && (h->protocol == P_WRITE_DMA || h->protocol == P_WRITE_DMA_STATUS))) {
        if (!wr(h, 0x38, 1u << 18)) return 0;
        errors &= ~(1u << 18); if (h->result.busy_timeouts < 255) ++h->result.busy_timeouts;
    }
    if (errors) {
        /* Card removal ends everything; any other error is the CMD19 attempt's failure in a sweep (see fault). */
        if (errors & ((1u << 18) | (1u << 31))) { fatal(h, SUNXI_MMC_CONTROLLER); return 0; }
        if ((WRITE_ON && h->protocol == P_WRITE_DMA) && !h->result.where_valid) write_where(h);
        fault(h, SUNXI_MMC_CONTROLLER); return 0;
    }
    return 1;
}
/* Cold controller setup; admission is physical evidence supplied by a binding,
 * never inferred from a successful register read or a modeled callback. */
static void setup(struct sunxi_mmc *h)
{
    uint32_t v;
    switch (h->setup) {
    case 0:
        if (SS_STACK_CALL(sunxi_mmc_ops.admit, h->config.ops.admit)(h->config.context, h->config.token, h->config.kind,
                                h->config.module_hz) != 1) { fault(h, SUNXI_MMC_ADMISSION); return; }
        h->admitted = 1; ++h->setup; return;
    case 1:
        if (!rd(h, 0x300, &h->version)) return;
        v = h->version & 0xffffffu;
        if (v < 0x50300u || v >= 0x60000u) { fault(h, SUNXI_MMC_VARIANT); return; }
        if (!rd(h, 0x18, &v)) return;
        if (v & START) { fault(h, SUNXI_MMC_ADMISSION); return; }
        if (!rd(h, 0x3c, &v)) return;
        if ((v & START) || ((v & BUSY) && !h->restarted)) { fault(h, SUNXI_MMC_ADMISSION); return; }
        if (!rd(h, 0x80, &v)) return;
        if (v & (1u << 7)) { fault(h, SUNXI_MMC_ADMISSION); return; }
        if (!wr(h, 0, 7)) return;
        ++h->setup; return;
    case 2:
        if (!rd(h, 0, &v) || (v & 7u)) return;
        if (!wr(h, 4, MASK_DAT0) || !wr(h, 0x30, 0) || !wr(h, 0x8c, 0) ||      /* every clock update masks DAT0, as the vendor's does: a card left programming holds it low */
            !wr(h, 0x80, 0) || !wr(h, 0, START)) return;
        ++h->setup; return;
    case 3:
        if (!rd(h, 0x5c, &v) || !wr(h, 0x5c, v & ~(START | 0x331u)) ||
            !rd(h, 0x104, &v) || !wr(h, 0x104, v & ~1u) ||
            !rd(h, 0x10c, &v) || !wr(h, 0x10c, v & ~START) ||
            !rd(h, 0x54, &v) || !wr(h, 0x54, (v & ~15u) | 3u) ||
            !rd(h, 0x140, &v) || !wr(h, 0x140, (v & ~(3u << 16)) | (1u << 16)) ||
            !wr(h, 0x144, 0x80) || !wr(h, 0xc, 0) || !wr(h, 8, UINT32_MAX) ||
            !fence(h) || !wr(h, 0x18, UPDATE)) return;
        ++h->setup; return;
    case 4:
        if (!rd(h, 0x18, &v) || (v & START)) return;
        if (!interrupts(h) || !wr(h, 4, (1u << 16) | MASK_DAT0) || !fence(h) || !wr(h, 0x18, UPDATE)) return;
        ++h->setup; return;
    case 5:
        if (!rd(h, 0x18, &v) || (v & START)) return;
        if (!interrupts(h) || !wr(h, 4, 1u << 16) || !rd(h, 4, &v)) return;
        if (v != (1u << 16)) { fault(h, SUNXI_MMC_CONTROLLER); return; }
        if (!rd(h, 0xc, &v)) return;
        if (v) { fault(h, SUNXI_MMC_CONTROLLER); return; }
        if (!rd(h, 0, &v)) return;
        if ((v & ((1u << 31) | (1u << 5) | 7u)) != START) { fault(h, SUNXI_MMC_CONTROLLER); return; }
        h->setup = 6;
        queue(h, P_IDLE, 1u << 15, 0, 0, 0);
        defer_hold(h, 1000); return;
    default: return;
    }
}
/* One STATUS sample sizes a FIFO burst of at most one 512-byte block per poll.
 * Reads take the reported fill level, or one word when only FIFO_EMPTY is
 * clear; writes take the free space. Controller completion does not publish
 * data; the protocol subsequently confirms the card's ready/TRAN state. */
static int fifo_step(struct sunxi_mmc *h)
{
    uint32_t words[SUNXI_MMC_FIFO_WORDS], s;
    if (!rd(h, 0x3c, &h->result.status)) return 0;
    s = h->result.status;
    unsigned level = SUNXI_SMHC_STATUS_FIFO_LEVEL(s), n;
    size_t left = (h->data_bytes - h->position) / 4;
    if (h->command & WRITE)
        n = (s & FIFO_FULL) || level >= SUNXI_SMHC_FIFO_DEPTH ? 0 : SUNXI_SMHC_FIFO_DEPTH - level;
    else n = (s & FIFO_EMPTY) ? 0 : level ? level : 1;
    if (n > left) n = (unsigned)left;
    if (n > SUNXI_MMC_FIFO_WORDS) n = SUNXI_MMC_FIFO_WORDS;
    if (!n) return 1;
    if (h->command & WRITE) {
        for (unsigned i = 0; i < n; ++i) {
            const uint8_t *p = h->data + h->position + 4 * i;
            words[i] = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
        }
        h->result.submitted += 4 * n;
        if (SS_STACK_CALL(sunxi_mmc_ops.write_fifo, h->config.ops.write_fifo)(h->config.context, words, n) != 1) { fault(h, SUNXI_MMC_IO); return 0; }
        h->position += 4 * n;
    } else {
        if (SS_STACK_CALL(sunxi_mmc_ops.read_fifo, h->config.ops.read_fifo)(h->config.context, words, n) != 1) { fault(h, SUNXI_MMC_IO); return 0; }
        for (unsigned i = 0; i < n; ++i)
            for (unsigned b = 0; b < 4; ++b) h->data[h->position++] = (uint8_t)(words[i] >> (8 * b));
        if (h->protocol == P_READ || h->protocol == P_SD_STATUS) h->result.received = h->position;
    }
    return 1;
}
static int dma_command(const struct sunxi_mmc *h)
{ return h->dma_read && (h->protocol == P_READ || (WRITE_ON && h->protocol == P_WRITE_DMA)) && h->data_bytes; }
static int since_read(struct sunxi_mmc *h,uint32_t *out)
{
    if (!time_ok(h)) return 0;
    uint64_t n = h->last_us-h->read_start_us;
    *out = n > UINT32_MAX ? UINT32_MAX : (uint32_t)n;
    return 1;
}
static uint32_t dma_segment(const struct sunxi_mmc *h)
{
    return WRITE_ON && h->dma_write && h->config.write_dma_segment ? h->config.write_dma_segment : SUNXI_MMC_DMA_SEGMENT;
}
/* The board kernel's per-read IDMAC start after the resets (K:2737-2738,
 * K:787-813, K:951-958): watermarks, list base, stale status cleared,
 * descriptors chained in the non-cacheable area with the last one pointing at
 * the zeroed spare slot, the buffer cleaned, DMA enabled, IDMAC on. IDIE stays
 * 0: SD0's interrupt is not used, and completion rests on the OWN bits. */
static int dma_start(struct sunxi_mmc *h)
{
    volatile struct sunxi_mmc_dma_descriptor *d = h->config.dma;
    uintptr_t buffer = (uintptr_t)h->data;
    uint32_t segment = dma_segment(h);
    unsigned n = (unsigned)((h->data_bytes - 1) / segment + 1);
    uint32_t v, t0, t1;
    if (!wr(h, SUNXI_SMHC_FTRGL, SUNXI_SMHC_FTRGL_VALUE) || !wr(h, SUNXI_SMHC_DLBA, (uint32_t)((uintptr_t)d >> 2)) ||
        !wr(h, SUNXI_SMHC_IDST, SUNXI_SMHC_IDST_CLEAR) || !rd(h, SUNXI_SMHC_IDST, &v)) return 0;
    if (v & SUNXI_SMHC_IDST_CLEAR) { fault(h, SUNXI_MMC_CONTROLLER); return 0; }
    for (unsigned i = 0; i < n; ++i) {
        size_t left = h->data_bytes - (size_t)i * segment;
        uint32_t config = SUNXI_SMHC_DES_OWN | SUNXI_SMHC_DES_CH | SUNXI_SMHC_DES_DIC;
        if (!i) config |= SUNXI_SMHC_DES_FD;
        if (i == n - 1) config = (config | SUNXI_SMHC_DES_LD) & ~SUNXI_SMHC_DES_DIC;
        d[i].size = (uint32_t)(left < segment ? left : segment);
        d[i].buffer = (uint32_t)((buffer + (uintptr_t)i * segment) >> 2);
        d[i].next = (uint32_t)((uintptr_t)&d[i + 1] >> 2);
        d[i].config = config;
    }
    d[n].config = 0; d[n].size = 0; d[n].buffer = 0; d[n].next = 0;
    if (!fence(h)) return 0;
    if (!since_read(h,&t0)) return 0;
    if (SS_STACK_CALL(sunxi_mmc_ops.dma_sync, h->config.ops.dma_sync)(h->config.context, h->data, h->data_bytes, SUNXI_MMC_DMA_BEFORE) != 1) {
        fault(h, SUNXI_MMC_IO); return 0;
    }
    if (!since_read(h,&t1)) return 0;
    h->result.clean_us = t1 - t0;
    return rd(h, SUNXI_SMHC_GCTRL, &v) && wr(h, SUNXI_SMHC_GCTRL, v | SUNXI_SMHC_GCTRL_DMA_ENABLE) &&
        wr(h, SUNXI_SMHC_IDIE, 0) && wr(h, SUNXI_SMHC_DMAC, SUNXI_SMHC_DMAC_ON);
}
/* Every used descriptor's OWN bit is clear: IDMAC has closed each one. */
static int dma_closed(const struct sunxi_mmc *h)
{
    unsigned n = (unsigned)((h->data_bytes - 1) / SUNXI_MMC_DMA_SEGMENT + 1);
    for (unsigned i = 0; i < n; ++i) if (h->config.dma[i].config & SUNXI_SMHC_DES_OWN) return 0;
    return 1;
}
/* OWN writeback measures delivery into the FIFO. A733 manual 11.3.8.16
 * STATUS counts the occupied 32-bit locations. Sample it after OWN, so
 * additional DMA bytes can only lower the observed bound. Keep byte
 * precision so a partly filled descriptor cannot hide a block's progress. */
static int dma_write_progress(struct sunxi_mmc *h)
{
    /* In block-granular DMA writes, position tracks the returned OWN prefix. */
    while (h->position < h->data_bytes &&
           !(h->config.dma[h->position / SUNXI_MMC_BLOCK_BYTES].config & SUNXI_SMHC_DES_OWN))
        h->position += SUNXI_MMC_BLOCK_BYTES;
    uint32_t written = (uint32_t)h->position;
    uint32_t status;
    if (written <= h->result.transferred_bytes) return 1;
    if (!rd(h, SUNXI_SMHC_STATUS, &status)) return 0;
    uint32_t queued = SUNXI_SMHC_STATUS_FIFO_LEVEL(status) * sizeof(uint32_t);
    if (written > queued && written - queued > h->result.transferred_bytes)
        h->result.transferred_bytes = written - queued;
    return 1;
}
/* Called only after the reset and idle proof: return buffer ownership to
 * the CPU through the concrete caller's cache adapter. */
static int dma_finish(struct sunxi_mmc *h)
{
    uint32_t t0,t1;
    if (!fence(h) || !since_read(h,&t0)) return 0;
    if (SS_STACK_CALL(sunxi_mmc_ops.dma_sync, h->config.ops.dma_sync)(h->config.context,h->data,h->data_bytes,SUNXI_MMC_DMA_AFTER)!=1) {
        fault(h,SUNXI_MMC_IO);return 0;
    }
    if (!since_read(h,&t1)) return 0;
    h->result.invalidate_us=t1-t0;
    return 1;
}
/* Card or data busy has no interrupt on this controller (the board kernel's v5p3x path never enables the busy-clear
 * interrupt either and polls card busy in its bottom half), so the caller sleeps on a one-shot timer. The delay doubles
 * from 100 us to 2 ms, so a busy of hundreds of milliseconds costs a few hundred wakes, not a spin. */
static void busy_wait(struct sunxi_mmc *h)
{
    h->wait = SUNXI_MMC_WAIT_TIMER;
    h->wait_us = !h->wait_us ? 100u : h->wait_us < 2000u ? h->wait_us * 2u : 2000u;
}
static int command_step(struct sunxi_mmc *h)
{
    uint32_t v;
    switch (h->command_step) {
    case 0:
        if (!rd(h, 0x18, &v)) return 0;
        if (v & START) { fault(h, SUNXI_MMC_CONTROLLER); return 0; }
        if (!rd(h, 0x3c, &h->result.status)) return 0;
        if (h->result.status & BUSY) { busy_wait(h); return 0; }
        if (!interrupts(h)) return 0;
        /* Acknowledge stale command/data flags only; leave card-detect/SDIO. */
        if (!wr(h, 0x38, h->result.interrupts & 0xffffu)) return 0;
        if (IRQ_ON && h->irq_taken) (void)SS_STACK_CALL(sunxi_mmc.irq_taken, h->irq_taken)(h->irq_context);
        h->seen = 0;
        /* Programmed I/O routes the FIFO to the CPU (bit 31); a DMA read
         * leaves it to IDMAC and also resets the DMA interface and IDMAC. */
        if (dma_command(h)) {
            if (!wr(h, SUNXI_SMHC_GCTRL, SUNXI_SMHC_GCTRL_FIFO_RESET | SUNXI_SMHC_GCTRL_DMA_RESET) ||
                !wr(h, SUNXI_SMHC_DMAC, SUNXI_SMHC_DMAC_RESET)) return 0;
        } else if (h->data_bytes && !wr(h, 0, START | 2u)) return 0;
        h->command_step = 1; return 0;
    case 1:
        if (dma_command(h)) {
            uint32_t d;
            if (!rd(h, 0, &v) || (v & 6u) || !rd(h, SUNXI_SMHC_DMAC, &d) || (d & SUNXI_SMHC_DMAC_RESET)) return 0;
            if (v & (START | (1u << 5) | 7u)) { fault(h, SUNXI_MMC_CONTROLLER); return 0; }
        } else if (h->data_bytes) {
            if (!rd(h, 0, &v) || (v & 2u)) return 0;
            if ((v & (START | (1u << 5) | 7u)) != START) { fault(h, SUNXI_MMC_CONTROLLER); return 0; }
        }
        if (h->data_bytes) {
            uint32_t block = h->data_bytes < 512 ? (uint32_t)h->data_bytes : 512;
            if (!wr(h, 0x10, block) || !wr(h, 0x14, (uint32_t)h->data_bytes)) return 0;
            /* SDR104 read threshold: start a block only with room for all of
             * it, sized to the block as the board kernel's thld_ctl does. */
            if (UHS_ON && h->card.timing >= 2 && !(h->command & WRITE)) {
                uint32_t t;
                /* The vendor's mask (V:676-701): bits 27:16 and the write
                 * threshold enable (bit 2) cleared, the read threshold on. */
                if (!rd(h, 0x100, &t) || !wr(h, 0x100, (t & ~0x0fff0004u) | (block << 16) | 1u)) return 0;
            }
        }
        /* A DMA write sets the write threshold as the board kernel's thld_ctl does for every 512-byte
         * write (sunxi-mmc-v5p3x.c:647-701; docs/sd-card.md, section 4): the block size in
         * bits 27:16, the write enable (bit 2) set and the read enable (bit 0) clear. */
        if ((WRITE_ON && h->protocol == P_WRITE_DMA)) {
            uint32_t t;
            if (!rd(h, 0x100, &t) || !wr(h, 0x100, ((t & ~0x0fff0001u) | (512u << 16) | 4u))) return 0;
        }
        /* A tuned card's data write runs in the new timing mode, as the writes that complete do (SDR25 at 1.8 V and high speed at 3.3 V both write with NTSR bit 31 set and
         * 180 degree sample phases, SAMP_DL delay 0), not in the old mode with the read sweep's delay in which the first block's CRC status token is not seen at 100 and 150 MHz.
         * The new mode carries the controller's own handling of the token (manual 11.3.8.23: bit 22, clear the data input phase before the CRC status) and the sample phase of
         * the vendor's v5p3x row for the clock (phase 0 for 104 and 208 MHz, sunxi-mmc-v5p3x.c:838-855). The tuned old mode and delay return when the data and the automatic
         * stop are done (P_WRITE_DMA below). */
        if (UHS_ON && (WRITE_ON && h->protocol == P_WRITE_DMA) && h->config.sd_profile == UHS && h->card.timing >= 2) {
            uint32_t n;
            if (!rd(h, 0x5c, &n) || !wr(h, 0x5c, (n & ~(START | 0x331u)) | START | (SUNXI_MMC_WRITE_NTSR_PHASE << 8) | (SUNXI_MMC_WRITE_NTSR_PHASE << 4)) || !wr(h, 0x144, 0x80u)) return 0;
            h->write_delay_set = 1;
        }
        if ((h->command & AUTO) && !wr(h, 0x58, 0)) return 0;
        if (dma_command(h) && !dma_start(h)) return 0;
        /* Interrupt mask for a DMA command (board kernel sunxi_mmc_parse_cmd): the error bits, and the one completion bit
         * that ends it, the automatic stop for a command that carries one, else data over. */
        if (IRQ_ON && h->irq_taken && dma_command(h)) {
            /* The controller raises its line only with the global interrupt enable (GCTRL bit 4) set, which the board kernel sets once at host
             * init (sunxi_mmc_init_host); this core keeps it off while idle, so it is set with the mask and cleared with it. Without it the
             * mask is inert and every wait ends on the recheck timer (the first board reads and writes spent 5 ms per request there). */
            uint32_t g;
            if (!rd(h, SUNXI_SMHC_GCTRL, &g) || !wr(h, SUNXI_SMHC_GCTRL, g | SUNXI_SMHC_GCTRL_INT_ENABLE) ||
                !wr(h, 0x30, ERRORS | ((h->command & AUTO) ? ACD : DTC))) return 0;
        }
        if (!wr(h, 0x1c, h->argument) || !fence(h)) return 0;
        if(h->command&WRITE)h->result.write_started=1;
        if(!wr(h, 0x18, h->command))return 0;
        if (h->protocol == P_SD_OCR && !h->sd_ocr_since) h->sd_ocr_since = h->last_us;
        if (h->protocol == P_READ && !since_read(h,&h->result.command_us)) return 0;
        h->command_step = 2; return 0;
    case 2:
        if (!interrupts(h)) return 0;
        /* The IDMAC returns OWN as each descriptor completes (A733 User
         * Manual 11.3.8.27). Sample the FIFO too for in-flight write progress. */
        int block_progress = WRITE_ON && h->dma_write && h->config.write_dma_segment && dma_command(h);
        if (dma_command(h)) {
            if (!rd(h, SUNXI_SMHC_IDST, &h->result.dma_status)) return 0;
            if (h->result.dma_status & SUNXI_SMHC_IDST_ERRORS) { if ((WRITE_ON && h->protocol == P_WRITE_DMA) && !h->result.where_valid) write_where(h); fault(h, SUNXI_MMC_CONTROLLER); return 0; }
            if (block_progress && !dma_write_progress(h)) return 0;
            if (!h->result.first_byte_us) {
                if (!rd(h, SUNXI_SMHC_CBCR, &v)) return 0;
                if (v && !since_read(h,&h->result.first_byte_us)) return 0;
            }
        }
        if((h->command&WRITE)&&!dma_command(h)&&(h->seen&DTC)&&h->position<h->data_bytes) {
            fault(h,SUNXI_MMC_CONTROLLER);return 0;
        }
        /* CMD11 with the voltage-switch bit completes on the controller's
         * voltage-switch bit (10), not command done: the board kernel masks
         * only that bit and the errors for CMD11 and finishes the request on
         * it (sunxi-mmc.c:2656-2659, :1333-1338; sunxi-mmc.h:221-223). Command
         * done follows only at the end of the switch, with bit 10 again
         * (sunxi-mmc.h:226-227, sunxi-mmc.c:2296-2307). */
        uint32_t command_done = (UHS_ON && h->protocol == P_SD_VOLTAGE) ? VSD : CC;
        if ((h->seen & command_done) && !h->response_seen) {
            if (h->command & LONG) {
                for (unsigned i = 0; i < 4; ++i)
                    if (!rd(h, 0x2c - 4 * i, &h->response[i])) return 0;
            } else if (h->command & RESP) {
                if (!rd(h, 0x20, &h->response[0])) return 0;
            }
            h->response_seen = 1;
            if (h->data_bytes) {
                h->result.response = h->response[0];
                /* Not during the sweep: its CMD19 status is not judged (see P_SD_TUNE). */
                if ((h->response[0] & CARD_ERRORS) && !(UHS_ON && h->tuning && h->protocol == P_SD_TUNE)) { fault(h, SUNXI_MMC_CARD); return 0; }
            }
        }
        if (!dma_command(h) && h->position < h->data_bytes && (!(h->command & WRITE) || h->response_seen) &&
            !fifo_step(h)) return 0;
        v = command_done | (h->data_bytes ? DTC : 0) | ((h->command & AUTO) ? ACD : 0);
        if ((h->seen & v) != v) { if (IRQ_ON && h->irq_taken && dma_command(h)) h->wait = SUNXI_MMC_WAIT_IRQ; return 0; }
        if (dma_command(h)) {
            /* The done bits first, then the OWN bits (uncached reads). */
            if (block_progress ? h->position != h->data_bytes : !dma_closed(h)) return 0;
            h->position = h->data_bytes; h->result.received = h->data_bytes;
        }
        if (h->position != h->data_bytes) return 0;
        if (h->protocol == P_READ && !since_read(h,&h->result.done_us)) return 0;
        h->command_step = 3; return 0;
    case 3:
        /* The board kernel checks nothing more after CMD11's voltage-switch
         * bit; the switch sequence (sd_signal) follows. */
        if (UHS_ON && h->protocol == P_SD_VOLTAGE) return interrupts(h);
        if (!rd(h, 0x18, &v) || (v & START)) return 0;
        if (!rd(h, 0x3c, &h->result.status)) return 0;
        if (h->result.status & BUSY) { busy_wait(h); return 0; }
        if (h->data_bytes && !(h->result.status & FIFO_EMPTY)) { fault(h, SUNXI_MMC_CONTROLLER); return 0; }
        if (!interrupts(h)) return 0;
        if (h->command & AUTO) {
            if (!rd(h, 0x24, &h->result.stop_response)) return 0;
            /* SD 4.10 section 4.3.3 and JESD84-B51 section 6.8.3 let a card
             * report OUT_OF_RANGE after an open-ended CMD18 reaches the last
             * user-area sector; the pinned Linux block driver ignores it. */
            if (h->result.stop_response & CARD_ERRORS & ~(h->read_tail ? OUT_OF_RANGE : 0)) {
                fault(h, SUNXI_MMC_CARD); return 0;
            }
        }
        if (!dma_command(h)) return 1;
        /* Do not erase an error arriving after the final completion poll. */
        if (!rd(h,SUNXI_SMHC_IDST,&v)) return 0;
        h->result.dma_status|=v;
        if (v&SUNXI_SMHC_IDST_ERRORS) { fault(h,SUNXI_MMC_CONTROLLER);return 0; }
        /* Snapshot W1C preserves errors arriving after this sample for the
         * post-reset check; unlike the vendor teardown's constant clear. */
        if (!wr(h,SUNXI_SMHC_IDST,v&SUNXI_SMHC_IDST_CLEAR) || !wr(h,SUNXI_SMHC_IDIE,0) ||
            !wr(h,SUNXI_SMHC_DMAC,SUNXI_SMHC_DMAC_RESET)) return 0;
        h->command_step=4;return 0;
    case 4:
        if (!rd(h,SUNXI_SMHC_DMAC,&v) || (v&SUNXI_SMHC_DMAC_RESET)) return 0;
        if (!rd(h,SUNXI_SMHC_IDST,&v)) return 0;
        if (v&SUNXI_SMHC_IDST_ERRORS) { fault(h,SUNXI_MMC_CONTROLLER);return 0; }
        if (SUNXI_SMHC_IDST_STATE(v)) return 0;
        if (!rd(h,SUNXI_SMHC_GCTRL,&v) || !wr(h,SUNXI_SMHC_GCTRL,v|SUNXI_SMHC_GCTRL_DMA_RESET)) return 0;
        h->command_step=5;return 0;
    case 5:
        if (!rd(h,SUNXI_SMHC_GCTRL,&v) || (v&SUNXI_SMHC_GCTRL_DMA_RESET)) return 0;
        v &= ~SUNXI_SMHC_GCTRL_DMA_ENABLE;
        if (!wr(h,SUNXI_SMHC_GCTRL,v) || !wr(h,SUNXI_SMHC_GCTRL,v|SUNXI_SMHC_GCTRL_FIFO_RESET)) return 0;
        h->command_step=6;return 0;
    case 6:
        if (!rd(h,SUNXI_SMHC_GCTRL,&v) || (v&SUNXI_SMHC_GCTRL_FIFO_RESET)) return 0;
        if (v&(SUNXI_SMHC_GCTRL_DMA_ENABLE|SUNXI_SMHC_GCTRL_DMA_RESET)) { fault(h,SUNXI_MMC_CONTROLLER);return 0; }
        /* The DMA command is over: disarm the interrupt mask the command armed. */
        if (IRQ_ON && h->irq_taken) {
            uint32_t g;
            if (!wr(h, 0x30, 0) || !rd(h, SUNXI_SMHC_GCTRL, &g) || !wr(h, SUNXI_SMHC_GCTRL, g & ~SUNXI_SMHC_GCTRL_INT_ENABLE)) return 0;
        }
        return interrupts(h)&&dma_finish(h);
    default: fault(h, SUNXI_MMC_CONTROLLER); return 0;
    }
}
static int card_status(struct sunxi_mmc *h, uint32_t ignored)
{
    h->result.response = h->response[0];
    if (h->response[0] & CARD_ERRORS & ~ignored) { fault(h, SUNXI_MMC_CARD); return 0; }
    return 1;
}
static int card_response(struct sunxi_mmc *h) { return card_status(h, 0); }
static void ready_status(struct sunxi_mmc *h, unsigned next)
{ queue(h, next, 13u | RESP | CRC | WAIT, (uint32_t)h->card.rca << 16, 0, 0); }
static int ready_except(struct sunxi_mmc *h, uint32_t ignored)
{
    if (!card_status(h, ignored)) return 0;
    if ((h->response[0] & 0x1f00u) != TRAN_READY) { fault(h, SUNXI_MMC_CARD); return 0; }
    return 1;
}
static int ready(struct sunxi_mmc *h) { return ready_except(h, 0); }
#ifndef SUNXI_MMC_READ_ONLY
static void next_write(struct sunxi_mmc *h)
{
    if(h->dma_write) {
        uint64_t first=h->write_request.first_sector;
        queue(h,P_WRITE_DMA,25u|RESP|CRC|DATA|WRITE|AUTO|WAIT,(uint32_t)(h->card.sector_addressed?first:first*512u),
              h->borrowed,h->borrowed_bytes);
        return;
    }
    uint64_t first=h->write_request.first_sector+h->result.confirmed_blocks;
    uint32_t arg=(uint32_t)(h->card.sector_addressed?first:first*512u);
    queue(h,P_WRITE,24u|RESP|CRC|DATA|WRITE|WAIT,arg,
          h->config.pio_snapshot+h->result.confirmed_blocks*512u,512);
}
#endif
/* SD v2 capability data is read at the admitted identification clock. No
 * capability probe failure permits a mode fallback or repeated switch command. */
static void sd_modes(struct sunxi_mmc *h)
{
    if(!h->config.sd_profile){h->state=SUNXI_MMC_READY;return;}
    queue(h,P_SD_SCR_APP,55u|RESP|CRC,(uint32_t)h->card.rca<<16,0,0);
}
static int sd_rate(struct sunxi_mmc *h)
{
    static const unsigned units[]={100000,1000000,10000000,100000000};
    static const unsigned values[]={0,10,12,13,15,20,25,30,35,40,45,50,55,60,70,80};
    unsigned speed=bits(h->card.csd,96,8),u=speed&7,m=(speed>>3)&15;
    if((speed&128)||u>3||!values[m])return 0;
    uint32_t cap=(uint32_t)((uint64_t)units[u]*values[m]/10);
    if(cap>25000000)cap=25000000;
    unsigned divisor=h->config.sd_profile>=SUNXI_MMC_SD_HIGH_SPEED4&&!(UHS_ON&&h->card.timing==0)?4:
        (unsigned)((UINT64_C(400000000)+2u*cap-1)/(2u*cap));
    if(divisor<4||divisor>32||((h->config.sd_profile==SUNXI_MMC_SD_DEFAULT4||(UHS_ON&&h->card.timing==0))&&divisor<8))return 0;
    h->card.module_divisor=divisor;return 1;
}
static void hs_check(struct sunxi_mmc *h)
{queue(h,P_SD_SWITCH_CHECK,6u|RESP|CRC|DATA|WAIT,0x00fffff1,h->card.switch_status,64);}
static void tune_next(struct sunxi_mmc *h)
{h->tune_attempt=1;h->attempt_us=h->last_us;queue(h,P_SD_TUNE,19u|RESP|CRC|DATA|WAIT,0,h->tuning_block,64);}
/* SDR104 timing, from the board kernel's v4p6x method that its tuning selects:
 * old sample mode (NTSR MODE_SEL 0), 180-degree command and data drive (the v4p6x
 * clock-delay rule for SDR50 and SDR104: sunxi_mmc_set_clk_dly sets dat_drv_ph for
 * both, and the in-kernel tuning leaves the host in that method) and the
 * software sample delay; each read also sets the read threshold. TMOUT bounds
 * a failed CMD19. Writing restores the set after a controller reset; reading
 * verifies it. */
static int uhs_registers(struct sunxi_mmc *h,unsigned write)
{
    uint32_t v,delay=0x80u|h->card.sample_delay;
    if(write)return rd(h,0x140,&v)&&wr(h,0x140,v|(3u<<16))&&rd(h,0x5c,&v)&&wr(h,0x5c,v&~(START|0x331u))&&
        wr(h,0x144,delay)&&wr(h,8,h->tuning?TUNE_TIMEOUT:UINT32_MAX)&&wr(h,0xc,1)&&wr(h,4,1u<<16);
    if(!rd(h,0x140,&v))return 0;
    if(((v>>16)&3)!=3)goto bad;
    if(!rd(h,0x5c,&v))return 0;
    if(v&(START|0x331u))goto bad;
    if(!rd(h,0x144,&v))return 0;
    if((v&0xbfu)!=delay)goto bad;
    if(!rd(h,0xc,&v))return 0;
    if(v!=1)goto bad;
    if(!rd(h,4,&v))return 0;
    if(v!=(1u<<16))goto bad;
    return 1;
bad:fault(h,SUNXI_MMC_CONTROLLER);return 0;
}
static int set_delay(struct sunxi_mmc *h,unsigned d)
{
    uint32_t v;h->card.sample_delay=(uint8_t)d;
    if(!wr(h,0x144,0x80u|d)||!rd(h,0x144,&v))return 0;
    if((v&0xbfu)!=(0x80u|d)){fault(h,SUNXI_MMC_CONTROLLER);return 0;}
    return 1;
}
/* After every delay, choose the first longest run of passing delays and its
 * midpoint, as the board kernel's get_best_sdly does. A run shorter than the
 * vendor threshold returns the card to SDR25 at 50 MHz without a power cycle. */
static void tune_advance(struct sunxi_mmc *h,unsigned passed)
{
    if(passed)h->card.tuning_map|=UINT64_C(1)<<h->tune_delay;
    h->tune_repeat=0;
    if(++h->tune_delay<SUNXI_MMC_TUNING_DELAYS){if(set_delay(h,h->tune_delay))tune_next(h);return;}
    unsigned best=0,start=0,run=0;
    for(unsigned d=0;d<SUNXI_MMC_TUNING_DELAYS;++d){
        if((h->card.tuning_map>>d)&1u){if(++run>best){best=run;start=d+1-run;}}else run=0;
    }
    h->tuning=0;h->card.tuning_start=(uint8_t)start;h->card.tuning_width=(uint8_t)best;
    if (h->card.module_divisor == SUNXI_MMC_DIVISOR_SDR104_200) {
        h->card.tuning_200_attempted = 1;
        h->card.tuning_200_start = (uint8_t)start;
        h->card.tuning_200_width = (uint8_t)best;
        if (best < TUNE_WINDOW) {
            /* CMD6 already selected SDR104. Reuse its stopped-clock sequence
             * and retune at 150 MHz on the same signalling voltage. */
            mode_note(h, 3, 3, SUNXI_MMC_MODE_NO_WINDOW, NULL);
            h->card.module_divisor = SUNXI_MMC_MODULE_300M | 1u;
            h->protocol = P_SD_CLOCK;
            h->sd_ios = 0;
            return;
        }
    }
    if(best>=TUNE_WINDOW){
        if(!set_delay(h,start+best/2)||!wr(h,8,UINT32_MAX))return;
        h->card.uhs_outcome=h->card.timing==3?SUNXI_MMC_UHS_SDR104:SUNXI_MMC_UHS_SDR50;ready_status(h,P_SD_MODE_STATUS);return;
    }
    /* No window: one mode down, through SDR25's clock (50 MHz), which the card accepts a function switch at. SDR104 goes to SDR50 when the card
     * has it, otherwise to SDR25; SDR50 goes to SDR25. */
    h->card.uhs_outcome=SUNXI_MMC_UHS_NO_WINDOW;
    {
        unsigned from=h->card.timing,to=1;
        if(from==3&&(h->card.group1_support&4))to=2;
        mode_note(h,from,to,SUNXI_MMC_MODE_NO_WINDOW,NULL);
        h->ceil1=(uint8_t)(to+1);
        h->card.timing=1;h->card.module_divisor=4;h->after_clock=to==2?2:1;
    }
    h->card.sample_delay=0;h->protocol=P_SD_CLOCK;h->sd_ios=0;
}
static void sd_clock(struct sunxi_mmc *h)
{
    uint32_t v;unsigned hs=h->card.timing==1,uhs=UHS_ON&&h->card.timing>=2;
    switch(h->sd_ios){
    case 0:
        if(!rd(h,0x18,&v)||(v&START)||!rd(h,0x3c,&v)||(v&BUSY))return;
        if(!interrupts(h)||!wr(h,4,MASK_DAT0)||!fence(h)||!wr(h,0x18,UPDATE))return;
        ++h->sd_ios;return;
    case 1:
        if(!rd(h,0x18,&v)||(v&START))return;
        if(!interrupts(h)||!wr(h,4,0)||!rd(h,4,&v))return;
        if(v){fault(h,SUNXI_MMC_CONTROLLER);return;}
        /* Fresh time/ownership surround the provider's bounded rate change. */
        if(!time_ok(h)||SS_STACK_CALL(sunxi_mmc_ops.retained, h->config.ops.retained)(h->config.context,h->config.token)!=1){fault(h,SUNXI_MMC_ADMISSION);return;}
        if(SS_STACK_CALL(sunxi_mmc_ops.sd_module, h->config.ops.sd_module)(h->config.context,h->config.token,h->card.module_divisor)!=1){fault(h,SUNXI_MMC_IO);return;}
        if(!time_ok(h)||SS_STACK_CALL(sunxi_mmc_ops.retained, h->config.ops.retained)(h->config.context,h->config.token)!=1){fault(h,SUNXI_MMC_ADMISSION);return;}
        ++h->sd_ios;return;
    case 2:
        if(uhs){
            h->tuning=1;h->tune_forced=0;h->tune_hung=0;h->tune_attempt=0;h->card.sample_delay=0;
            if(!uhs_registers(h,1)||!wr(h,4,(1u<<16)|MASK_DAT0)||!fence(h)||!wr(h,0x18,UPDATE))return;
            ++h->sd_ios;return;
        }
        /* UHS fallback at 1.8 V leaves tuning with SDR25's fixed phases and
         * without the read threshold, which the vendor uses only in SDR50/104. */
        if(UHS_ON&&h->config.sd_profile==UHS&&(!wr(h,0x144,0x80u)||!wr(h,8,UINT32_MAX)||
           !rd(h,0x100,&v)||!wr(h,0x100,v&~0x1fff0001u)))return;
        /* Pinned v5p3x defaults: CMD drive180, data drive90/180 and
         * CMD/data sample phases0/1 for <=26MHz/default and <=52MHz/HS. */
        if(!rd(h,0x140,&v)||!wr(h,0x140,(v&~(3u<<16))|((hs?3u:1u)<<16))||
           !rd(h,0x5c,&v)||!wr(h,0x5c,(v&~(START|0x331u))|START|(hs?0x110u:0))||
           !wr(h,4,(1u<<16)|MASK_DAT0)||!fence(h)||!wr(h,0x18,UPDATE))return;
        ++h->sd_ios;return;
    case 3:
        if(!rd(h,0x18,&v)||(v&START))return;
        if(!interrupts(h)||!wr(h,4,1u<<16))return;
        if(uhs){if(!uhs_registers(h,0))return;}
        else {
            if(!rd(h,4,&v))return;
            if(v!=(1u<<16)){fault(h,SUNXI_MMC_CONTROLLER);return;}
            if(!rd(h,0xc,&v)||v!=1||!rd(h,0x140,&v)||((v>>16)&3)!=(hs?3u:1u)||
               !rd(h,0x5c,&v)||(v&(START|0x331u))!=(START|(hs?0x110u:0))){fault(h,SUNXI_MMC_CONTROLLER);return;}
        }
        {
            uint32_t parent=UHS_ON&&(h->card.module_divisor&SUNXI_MMC_MODULE_300M)?300000000u:400000000u;
            unsigned divisor=UHS_ON?h->card.module_divisor&0xffu:h->card.module_divisor;
            h->card.module_hz=parent/divisor;h->card.card_hz=parent/(2*divisor);
        }
        if(uhs){h->tune_delay=0;h->tune_repeat=0;h->card.tuning_map=0;tune_next(h);return;}
        if(UHS_ON&&h->config.sd_profile==UHS){
            if(!rd(h,0x100,&v))return;
            if(v&0x1fff0001u){fault(h,SUNXI_MMC_CONTROLLER);return;}
        }
        if(UHS_ON&&h->after_clock==2){h->after_clock=0;h->uhs_func=2;queue(h,P_SD_UHS_SET,6u|RESP|CRC|DATA|WAIT,0x80fffff2,h->card.switch_status,64);return;}
        if(UHS_ON&&h->after_clock){hs_check(h);return;}
        ready_status(h,P_SD_MODE_STATUS);return;
    default:fault(h,SUNXI_MMC_CONTROLLER);return;
    }
}
/* CMD11 host sequence: pinned Linux mmc_set_uhs_voltage and
 * mmc_host_set_uhs_voltage with the board kernel's sunxi-mmc callbacks.
 * Steps: check DAT held low at least 1 ms after the response, stop the card
 * clock with the voltage-switch update, select 1.8 V for the pin bank and wait
 * for it, keep the clock stopped 10 ms, restart it, then require DAT3 high and
 * the controller's switch-done bit within 10 ms after a further 1 ms. */
static void sd_signal(struct sunxi_mmc *h)
{
    uint32_t v,r;uint64_t restart_us;unsigned state=0;
    switch(h->sd_sig){
    case 0:
        if(!rd(h,0x3c,&h->result.status))return;
        if(h->result.status&DAT3){fault(h,SUNXI_MMC_SIGNAL);return;}
        if(!interrupts(h)||!wr(h,4,MASK_DAT0)||!fence(h)||!wr(h,0x18,UPDATE|VSW))return;
        ++h->sd_sig;return;
    case 1:
        if(!rd(h,0x18,&v)||(v&START))return;
        if(!interrupts(h)||!wr(h,0x38,h->result.interrupts&0xffffu)||!wr(h,4,0)||!rd(h,4,&v))return;
        if(v){fault(h,SUNXI_MMC_CONTROLLER);return;}
        if(!time_ok(h)||SS_STACK_CALL(sunxi_mmc_ops.retained, h->config.ops.retained)(h->config.context,h->config.token)!=1){fault(h,SUNXI_MMC_ADMISSION);return;}
        if(SS_STACK_CALL(sunxi_mmc_ops.sd_signal, h->config.ops.sd_signal)(h->config.context,h->config.token,SUNXI_MMC_SIGNAL_SET,&state)!=1){fault(h,SUNXI_MMC_IO);return;}
        if(!time_ok(h))return;
        h->signal_us=h->last_us;++h->sd_sig;return;
    case 2:
        if(SS_STACK_CALL(sunxi_mmc_ops.sd_signal, h->config.ops.sd_signal)(h->config.context,h->config.token,SUNXI_MMC_SIGNAL_POLL,&state)!=1||state>1){fault(h,SUNXI_MMC_IO);return;}
        if(!time_ok(h))return;
        if(!state){
            /* The board kernel's PF switch polls every 100 us for 10 ms. */
            if(h->last_us-h->signal_us>=10000){fault(h,SUNXI_MMC_SIGNAL);return;}
            defer_command(h,100);return;
        }
        h->card.signal_1v8=1;defer_hold(h,10000);++h->sd_sig;return;
    case 3:
        if(!wr(h,4,(1u<<16)|MASK_DAT0)||!fence(h)||!wr(h,0x18,UPDATE|VSW))return;
        if(!time_ok(h))return;
        restart_us=h->last_us;
        /* The vendor waits up to 250 ms, then clears the update's flags
         * without yielding a protocol step. A tick here can erase the later
         * switch completion. The overall operation deadline still applies. */
        for(;;){
            if(!rd(h,0x18,&v))return;
            if(!(v&START))break;
            if(!time_ok(h))return;
            if(h->last_us-restart_us>=250000){fault(h,SUNXI_MMC_TIMEOUT);return;}
        }
        /* Clear every flag the update set, as the board kernel does after each
         * clock update (sunxi-mmc-v5p3x.c:386-388); the switch's own
         * voltage-switch and command-done bits arrive after the clock restart. */
        if(!interrupts(h)||!wr(h,0x38,h->result.interrupts&0xffffu)||!wr(h,4,1u<<16)||!rd(h,4,&v))return;
        if(v!=(1u<<16)){fault(h,SUNXI_MMC_CONTROLLER);return;}
        defer_hold(h,1000);++h->sd_sig;return;
    case 4:
        /* card_busy's separate 10 ms begins after Linux's 1 ms delay. */
        h->signal_us=h->last_us;++h->sd_sig;
        /* fall through */
    case 5:
        if(!rd(h,0x3c,&h->result.status)||!rd(h,0x38,&r))return;
        h->result.interrupts=r;
        if(r&ERRORS&~VSD){fault(h,SUNXI_MMC_CONTROLLER);return;}
        /* Switch done: DAT3 high, and both the voltage-switch and command-done
         * bits, as the board kernel's card_busy requires (sunxi-mmc.c:2296-2307). */
        if((h->result.status&DAT3)&&(r&(VSD|CC))==(VSD|CC)){
            if(!wr(h,0x38,r&0xffffu))return;
            h->signal_window=0;queue(h,P_CID,2u|RESP|LONG|CRC,0,0,0);return;
        }
        if(!time_ok(h))return;
        if(h->last_us-h->signal_us>=10000){fault(h,SUNXI_MMC_SIGNAL);return;}
        defer_command(h,100);return;
    default:fault(h,SUNXI_MMC_CONTROLLER);return;
    }
}
/* After a failed CMD19, as the board kernel's tuning loop (sunxi_mmc_execute_tuning) recovers: no wait for the command or the data state machine and no abort,
 * the controller is reset at once, its registers are restored, and the clock is updated with DAT0 masked (sunxi_mmc_oclk_onoff passes ignore_dat0 and clears
 * the mask after the update), then the next delay. The reset is the vendor's sunxi_mmc_reset_host write (GCTRL soft reset, FIFO reset and DMA reset together).
 * SUNXI_MMC_TUNING_RESET_TRIES caps the consecutive recoveries that did not complete in 10 ms (reset bits still set, or the clock update still pending): the
 * recovery is then repeated, and after the cap the sweep stops with TIMEOUT. A recovery that completes clears the count. */
static void tune_recover(struct sunxi_mmc *h)
{
    uint32_t v;
    switch(h->tune_recover){
    case 0:
        if(!time_ok(h))return;
        h->protocol=P_SD_TUNE_RECOVER;h->tune_failed=0;h->signal_us=h->last_us;++h->tune_recover;return;
    case 1:
        if(!rd(h,0,&v)||!wr(h,0,v|7u))return;
        h->signal_us=h->last_us;++h->tune_recover;return;
    case 2:
        if(!rd(h,0,&v))return;
        if(v&7u){
            if(!time_ok(h))return;
            if(h->last_us-h->signal_us>=10000){if(++h->tune_forced>=SUNXI_MMC_TUNING_RESET_TRIES){fault(h,SUNXI_MMC_TIMEOUT);return;}h->tune_recover=1;return;}
            defer_command(h,100);return;
        }
        if(!(v&START)){fault(h,SUNXI_MMC_CONTROLLER);return;}
        if(!rd(h,0x38,&v)||!wr(h,0x38,v&0xffffu)||!uhs_registers(h,1)||!wr(h,4,(1u<<16)|MASK_DAT0)||!fence(h)||!wr(h,0x18,UPDATE))return;
        h->signal_us=h->last_us;++h->tune_recover;return;
    case 3:
        if(!rd(h,0x18,&v))return;
        if(v&START){
            if(!time_ok(h))return;
            if(h->last_us-h->signal_us>=10000){if(++h->tune_forced>=SUNXI_MMC_TUNING_RESET_TRIES){fault(h,SUNXI_MMC_TIMEOUT);return;}h->tune_recover=1;return;}
            defer_command(h,100);return;
        }
        if(!rd(h,0x38,&v)||!wr(h,0x38,v&0xffffu)||!wr(h,4,1u<<16)||!uhs_registers(h,0))return;
        h->tune_forced=0;h->tune_recover=0;h->protocol=P_SD_TUNE;tune_advance(h,0);return;
    default:fault(h,SUNXI_MMC_CONTROLLER);return;
    }
}
static void protocol(struct sunxi_mmc *h)
{
    uint32_t r = h->response[0], voltage = h->config.voltage_mask;
    unsigned mmc = h->config.kind == SUNXI_MMC_EMMC;
    switch (h->protocol) {
    case P_IDLE:
        queue(h, mmc ? P_MMC_QUERY : P_SD_IF, mmc ? (1u | RESP) : (8u | RESP | CRC),
              mmc ? 0 : 0x1aa, 0, 0);
        defer_hold(h, 2000); return;
    case P_SD_IF:
        if (r != 0x1aa) { fault(h, SUNXI_MMC_UNSUPPORTED); return; }
        if (UHS_ON && h->config.sd_profile == UHS) {
            /* The first ACMD41 argument fixes S18R for every repetition. */
            unsigned caps = 0;
            if (SS_STACK_CALL(sunxi_mmc_ops.sd_signal, h->config.ops.sd_signal)(h->config.context, h->config.token,
                                        SUNXI_MMC_SIGNAL_QUERY, &caps) != 1 || (caps & ~SUNXI_MMC_SIGNAL_CAPS)) {
                fault(h, SUNXI_MMC_IO); return;
            }
            h->card.uhs_caps = (uint8_t)caps; h->s18r = !!(caps & SUNXI_MMC_SIGNAL_1V8) || h->reenter;
        } else if (h->observe_s18) h->s18r = 1;
        queue(h, P_SD_APP, 55u | RESP | CRC, 0, 0, 0); return;
    case P_SD_APP:
        if (!card_response(h)) return;
        if (!(r & (1u << 5))) { fault(h, SUNXI_MMC_CARD); return; }
        queue(h, P_SD_OCR, 41u | RESP, voltage | (1u << 30) | (h->s18r ? S18R : 0), 0, 0); return;
    case P_MMC_QUERY:
        if (!(r & voltage) || (((r >> 29) & 3u) != 0 && ((r >> 29) & 3u) != 2)) {
            fault(h, SUNXI_MMC_UNSUPPORTED); return;
        }
        queue(h, P_MMC_OCR, 1u | RESP, (r & voltage) | (1u << 30), 0, 0); return;
    case P_SD_OCR:
    case P_MMC_OCR:
        if (!(r & voltage) || (!mmc && !h->s18r && (r & S18R)) ||
            (mmc && ((r >> 29) & 3u) != 0 && ((r >> 29) & 3u) != 2)) {
            fault(h, SUNXI_MMC_UNSUPPORTED); return;
        }
        if (!(r & START)) {
            if (!mmc && h->last_us - h->sd_ocr_since > SUNXI_SD_INIT_US) {
                fault(h, SUNXI_MMC_TIMEOUT); return;
            }
            if (!a733_deadline_after(h->last_us, SUNXI_SD_INIT_POLL_US, &h->retry_us)) { fault(h, SUNXI_MMC_TIME); return; }
            queue(h, mmc ? P_MMC_OCR : P_SD_APP, mmc ? (1u | RESP) : (55u | RESP | CRC),
                  mmc ? ((r & voltage) | (1u << 30)) : 0, 0, 0); return;
        }
        h->card.ocr = r; h->card.sector_addressed = !!(r & (1u << 30));
        /* A re-entry skips CMD11: the card already signals 1.8 V and treats CMD11 as an illegal command (specification 4.2.4.4). */
        if (UHS_ON && !mmc && h->reenter) {
            h->card.signal_1v8 = 1; h->card.reentered = 1;
            queue(h, P_CID, 2u | RESP | LONG | CRC, 0, 0, 0); return;
        }
        /* S18A requests CMD11 before CMD2. Like the pinned Linux core, the
         * switch does not also require CCS. */
        if (UHS_ON && !mmc && h->s18r && h->config.sd_profile == UHS && (r & S18R)) {
            h->signal_window = 1;
            queue(h, P_SD_VOLTAGE, 11u | RESP | CRC | VSW, 0, 0, 0); return;
        }
        if (!mmc && h->config.sd_profile == UHS)
            h->card.uhs_outcome = h->s18r ? SUNXI_MMC_UHS_DECLINED : SUNXI_MMC_UHS_HOST;
        queue(h, P_CID, 2u | RESP | LONG | CRC, 0, 0, 0); return;
    case P_SD_VOLTAGE:
        if (!UHS_ON || !card_response(h)) { fault(h, SUNXI_MMC_CARD); return; }
        h->protocol = P_SD_SIGNAL; h->sd_sig = 0; defer_hold(h, 1000); return;
    case P_CID:
        for (unsigned i = 0; i < 4; ++i) h->card.cid[i] = h->response[i];
        queue(h, P_RCA, 3u | RESP | CRC, mmc ? (1u << 16) : 0, 0, 0); return;
    case P_RCA:
        if (mmc) {
            if (!card_response(h)) return;
            h->card.rca = 1;
        } else {
            if ((r & 0xe000u) || !(r >> 16)) { fault(h, SUNXI_MMC_CARD); return; }
            h->card.rca = (uint16_t)(r >> 16);
        }
        queue(h, P_CSD, 9u | RESP | LONG | CRC, (uint32_t)h->card.rca << 16, 0, 0); return;
    case P_CSD:
        for (unsigned i = 0; i < 4; ++i) h->card.csd[i] = h->response[i];
        if ((!mmc && !sunxi_mmc_capacity(SUNXI_MMC_SD, h->card.csd, h->card.ocr, 0, &h->card.sectors)) ||
            (mmc && (!bits(h->card.csd, 126, 2) || bits(h->card.csd, 122, 4) != 4))) {
            fault(h, SUNXI_MMC_UNSUPPORTED); return;
        }
        queue(h, P_SELECT, 7u | RESP | CRC | WAIT, (uint32_t)h->card.rca << 16, 0, 0); return;
    case P_SELECT:
        if (!card_response(h)) return;
        ready_status(h, P_STATUS); return;
    case P_STATUS:
        if (!ready(h)) return;
        if (!h->card.sector_addressed) {
            queue(h, P_BLOCKLEN, 16u | RESP | CRC | WAIT, 512, 0, 0); return;
        }
        if (mmc) queue(h, P_EXT, 8u | RESP | CRC | DATA | WAIT, 0, h->ext_csd, 512);
        else {h->card.bus_width=1;h->card.module_hz=h->config.module_hz;h->card.card_hz=h->config.module_hz/2;sd_modes(h);}
        return;
    case P_BLOCKLEN:
        if (!card_response(h)) return;
        if (mmc) queue(h, P_EXT, 8u | RESP | CRC | DATA | WAIT, 0, h->ext_csd, 512);
        else ready_status(h, P_EXT_STATUS);
        return;
    case P_EXT:
        if (!card_response(h)) return;
        if (!sunxi_mmc_capacity(SUNXI_MMC_EMMC, h->card.csd, h->card.ocr, h->ext_csd, &h->card.sectors)) {
            fault(h, SUNXI_MMC_UNSUPPORTED); return;
        }
        h->card.ext_revision = h->ext_csd[192]; ready_status(h, P_EXT_STATUS); return;
    case P_EXT_STATUS:
        if (ready(h)) {h->card.bus_width=1;h->card.module_hz=h->config.module_hz;h->card.card_hz=h->config.module_hz/2;if(mmc)h->state=SUNXI_MMC_READY;else sd_modes(h);}
        return;
    case P_SD_SCR_APP:
        if(!card_response(h))return;
        if(!(r&(1u<<5))){fault(h,SUNXI_MMC_CARD);return;}
        queue(h,P_SD_SCR,51u|RESP|CRC|DATA|WAIT,0,h->card.scr,8);return;
    case P_SD_SCR:
        if(!card_response(h))return;
        if((h->card.scr[0]>>4)!=0||(h->card.scr[0]&15)>2||(h->card.scr[1]&5)!=5){fault(h,SUNXI_MMC_UNSUPPORTED);return;}
        queue(h,P_SD_WIDTH_APP,55u|RESP|CRC,(uint32_t)h->card.rca<<16,0,0);return;
    case P_SD_WIDTH_APP:
        if(!card_response(h))return;
        if(!(r&(1u<<5))){fault(h,SUNXI_MMC_CARD);return;}
        queue(h,P_SD_WIDTH,6u|RESP|CRC|WAIT,2,0,0);return;
    case P_SD_WIDTH:
        if(!card_response(h)||!wr(h,0xc,1)||!rd(h,0xc,&r))return;
        if(r!=1){fault(h,SUNXI_MMC_CONTROLLER);return;}h->card.bus_width=4;
        if(h->config.sd_profile>=SUNXI_MMC_SD_HIGH_SPEED4){
            int hs_ok=(h->card.scr[0]&15)>=1&&(bits(h->card.csd,84,12)&(1u<<10));
            /* A card without high speed, or a ceiling of default speed at 3.3 V: 25 MHz default speed (UHS-I profile only). */
            if(UHS_ON&&h->config.sd_profile==UHS&&!h->card.signal_1v8&&(!hs_ok||ceiling_of(h)==0)){
                h->card.timing=0;h->card.uhs_outcome=hs_ok?SUNXI_MMC_UHS_LIMITED:SUNXI_MMC_UHS_NO_SDR104;
                if(!sd_rate(h)){fault(h,SUNXI_MMC_UNSUPPORTED);return;}
                h->protocol=P_SD_CLOCK;h->sd_ios=0;return;
            }
            if(!hs_ok){fault(h,SUNXI_MMC_UNSUPPORTED);return;}
            /* At 1.8 V the ceiling gives the highest mode tried: SDR104 (function 3) or SDR50 (function 2) with tuning, SDR25 (function 1)
             * or SDR12 (default timing) without. */
            if(UHS_ON&&h->card.signal_1v8){
                if(ceiling_of(h)==0){h->card.uhs_outcome=SUNXI_MMC_UHS_LIMITED;h->card.timing=0;h->card.module_divisor=8;h->protocol=P_SD_CLOCK;h->sd_ios=0;return;}
                if(ceiling_of(h)<2){h->card.uhs_outcome=SUNXI_MMC_UHS_LIMITED;hs_check(h);return;}
                queue(h,P_SD_UHS_CHECK,6u|RESP|CRC|DATA|WAIT,0x00fffff3,h->card.switch_status,64);return;
            }
            hs_check(h);return;
        }
        if(!sd_rate(h)){fault(h,SUNXI_MMC_UNSUPPORTED);return;}
        h->protocol=P_SD_CLOCK;return;
    case P_SD_SWITCH_CHECK:
        if(!card_response(h))return;
        if(!(h->card.switch_status[13]&2)||(h->card.switch_status[29]&2)){fault(h,SUNXI_MMC_UNSUPPORTED);return;}
        queue(h,P_SD_SWITCH_SET,6u|RESP|CRC|DATA|WAIT,0x80fffff1,h->card.switch_status,64);return;
    case P_SD_SWITCH_SET:
        if(!card_response(h))return;
        if((h->card.switch_status[16]&15)!=1||!(h->card.switch_status[13]&2)||(h->card.switch_status[29]&2)){fault(h,SUNXI_MMC_CARD);return;}
        h->card.timing=1;
        if(UHS_ON&&h->after_clock){h->after_clock=0;ready_status(h,P_SD_MODE_STATUS);return;}
        if(!sd_rate(h)){fault(h,SUNXI_MMC_UNSUPPORTED);return;}
        h->protocol=P_SD_CLOCK;h->sd_ios=0;return;
    case P_SD_UHS_CHECK:
        /* Status byte 13: the group 1 support bits (bit 3 SDR104, bit 2 SDR50, bit 1 SDR25, bit 0 SDR12); byte 29: busy bits; byte 16 low
         * nibble: the function the set would select. The best function the card supports and the ceiling allows is set; a card that
         * lacks both stays at SDR25. */
        if(!UHS_ON){fault(h,SUNXI_MMC_CARD);return;}
        if(!card_response(h))return;
        h->card.group1_support=h->card.switch_status[13];
        if(ceiling_of(h)>=3&&(h->card.switch_status[13]&8)&&!(h->card.switch_status[29]&8)&&(h->card.switch_status[16]&15)==3){
            h->uhs_func=3;queue(h,P_SD_UHS_SET,6u|RESP|CRC|DATA|WAIT,0x80fffff3,h->card.switch_status,64);return;
        }
        if(ceiling_of(h)>=2&&(h->card.switch_status[13]&4)&&!(h->card.switch_status[29]&4)){
            h->uhs_func=2;queue(h,P_SD_UHS_SET,6u|RESP|CRC|DATA|WAIT,0x80fffff2,h->card.switch_status,64);return;
        }
        h->card.uhs_outcome=SUNXI_MMC_UHS_NO_SDR104;hs_check(h);return;
    case P_SD_UHS_SET:
        if(!UHS_ON){fault(h,SUNXI_MMC_CARD);return;}
        if(!card_response(h))return;
        if((h->card.switch_status[16]&15)!=h->uhs_func){
            /* The card refused the function: the next one down, or SDR25. */
            if(h->uhs_func==3&&ceiling_of(h)>=2&&(h->card.switch_status[13]&4)&&!(h->card.switch_status[29]&4)){
                h->uhs_func=2;queue(h,P_SD_UHS_SET,6u|RESP|CRC|DATA|WAIT,0x80fffff2,h->card.switch_status,64);return;
            }
            h->card.uhs_outcome=SUNXI_MMC_UHS_NO_SDR104;hs_check(h);return;
        }
        h->card.timing=h->uhs_func;
        h->card.module_divisor = 2;
        if (h->uhs_func == 3 && (h->card.uhs_caps & SUNXI_MMC_SIGNAL_300M)) {
            h->card.module_divisor = SUNXI_MMC_MODULE_300M | 1u;
            if ((h->card.uhs_caps & SUNXI_MMC_SIGNAL_SDR104_200) &&
                (!h->card.tuning_200_attempted || h->card.tuning_200_width >= TUNE_WINDOW))
                h->card.module_divisor = SUNXI_MMC_DIVISOR_SDR104_200;
        }
        h->protocol=P_SD_CLOCK;h->sd_ios=0;return;
    case P_SD_TUNE:
        if(!UHS_ON){fault(h,SUNXI_MMC_CARD);return;}
        /* The R1 status is not judged during the sweep, as the board kernel's loop does (it looks at the host's command and data errors and compares the
         * block): after a command aborted by a controller reset the card reports COM_CRC_ERROR in its next response, and the third SDR104 trial on 3-3
         * stopped on that at delay 16 or 17, which the first trial had passed. */
        h->tune_attempt=0;h->tune_hung=0;
        for(unsigned i=0;i<64;++i)if(h->tuning_block[i]!=tuning_pattern[i]){h->tune_failed=1;return;}
        if(++h->tune_repeat<SUNXI_MMC_TUNING_REPEATS){tune_next(h);return;}
        tune_advance(h,1);return;
    case P_SD_MODE_STATUS:
        if(ready(h)){h->card.ceiling=(uint8_t)ceiling_of(h);h->state=SUNXI_MMC_READY;}return;
    case P_SD_STATUS_APP:
        if (!card_response(h)) return;
        if (!(r & (1u << 5))) { fault(h, SUNXI_MMC_CARD); return; }
        queue(h, P_SD_STATUS, 13u | RESP | CRC | DATA | WAIT, 0, h->borrowed, SUNXI_MMC_SD_STATUS_BYTES); return;
    case P_SD_STATUS:
        if (!card_response(h)) return;
        h->state = SUNXI_MMC_DONE; return;
    case P_READ:
        /* No CMD13 after a read, as the board kernel's block driver; only an
         * open-ended CMD18 that reached the card's last sector confirms the
         * card's state, so its OUT_OF_RANGE cannot reach the next read. */
        if (!card_response(h)) return;
        if (h->read_tail) ready_status(h, P_READ_STATUS);
        else h->state = SUNXI_MMC_DONE;
        return;
    case P_READ_STATUS:
        /* The same end-of-card rule covers a status bit not yet cleared. */
        if (ready_except(h, h->read_tail ? OUT_OF_RANGE : 0)) h->state = SUNXI_MMC_DONE;
        return;
#ifndef SUNXI_MMC_READ_ONLY
    case P_WRITE_PRE:
        if(ready(h))next_write(h);
        return;
    case P_WRITE:
        if(card_response(h))ready_status(h,P_WRITE_STATUS);
        return;
    case P_WRITE_DMA:
        /* The data, the automatic CMD12 and the controller teardown are done; the card may still program. */
        if(card_response(h)){
            if(UHS_ON&&h->write_delay_set){uint32_t n;if(!rd(h,0x5c,&n)||!wr(h,0x5c,n&~(START|0x331u))||!wr(h,0x144,0x80u|h->card.sample_delay))return;h->write_delay_set=0;}
            h->result.submitted=h->borrowed_bytes;ready_status(h,P_WRITE_DMA_STATUS);}
        return;
    case P_WRITE_DMA_STATUS:
        if(!card_response(h))return;
        if((r&0x1f00u)==TRAN_READY) {
            h->result.confirmed_blocks=h->write_request.blocks;
            h->state=SUNXI_MMC_DONE;
        } else if(((r>>9)&15u)==7u||((r&0x1f00u)==0x800u)) {
            if(!a733_deadline_after(h->last_us,1000,&h->retry_us)){fault(h,SUNXI_MMC_TIME);return;}
            ready_status(h,P_WRITE_DMA_STATUS);
        } else fault(h,SUNXI_MMC_CARD);
        return;
    case P_WRITE_STATUS:
        if(!card_response(h))return;
        if((r&0x1f00u)==TRAN_READY) {
            ++h->result.confirmed_blocks;
            if(h->result.confirmed_blocks==h->write_request.blocks)h->state=SUNXI_MMC_DONE;
            else next_write(h);
        } else if(((r>>9)&15u)==7u||((r&0x1f00u)==0x800u)) {
            if(!a733_deadline_after(h->last_us,1000,&h->retry_us)){fault(h,SUNXI_MMC_TIME);return;}
            ready_status(h,P_WRITE_STATUS);
        } else fault(h,SUNXI_MMC_CARD);
        return;
#endif
    default: fault(h, SUNXI_MMC_CARD); return;
    }
}
void sunxi_mmc_poll(struct sunxi_mmc *h)
{
    if (!h || !h->initialized || h->entered ||
        (h->state != SUNXI_MMC_IDENTIFY && h->state != SUNXI_MMC_READING&&h->state!=SUNXI_MMC_WRITING)) return;
    h->entered = 1;
    if (!time_ok(h)) goto out;
    if (h->admitted && SS_STACK_CALL(sunxi_mmc_ops.retained, h->config.ops.retained)(h->config.context, h->config.token) != 1) {
        fault(h, SUNXI_MMC_ADMISSION); goto out;
    }
#ifndef SUNXI_MMC_READ_ONLY
    if(h->writing&&(!write_admitted(h)||!time_ok(h)))goto out;
#endif
    h->wait = SUNXI_MMC_WAIT_NONE;
    if (h->state == SUNXI_MMC_READING) ++h->result.polls;
    if (UHS_ON && h->restart) restart_step(h);
    else if (h->setup < 6) setup(h);
    else if(h->protocol==P_SD_CLOCK)sd_clock(h);
    else if(h->last_us<h->retry_us){h->wait=SUNXI_MMC_WAIT_TIMER;h->wait_us=(uint32_t)(h->retry_us-h->last_us>UINT32_MAX?UINT32_MAX:h->retry_us-h->last_us);}
    else if(UHS_ON&&h->protocol==P_SD_SIGNAL)sd_signal(h);
    else if(UHS_ON&&h->tune_attempt&&h->last_us-h->attempt_us>=SUNXI_MMC_TUNING_COMMAND_US){
        /* No completion and no error: this delay fails. Consecutive attempts that hang stop the sweep. */
        h->tune_attempt=0;h->tune_failed=1;
        if(++h->tune_hung>TUNE_HUNG_CAP)fatal(h,SUNXI_MMC_TIMEOUT);
    }
    else if(UHS_ON&&(h->tune_failed||h->protocol==P_SD_TUNE_RECOVER))tune_recover(h);
    else if(command_step(h))protocol(h);
    if (h->state != SUNXI_MMC_FAULT) (void)time_ok(h);
out:
    h->entered = 0;
}
int sunxi_mmc_set_irq(struct sunxi_mmc *h, uint32_t (*taken)(void *), void *context)
{
    if (!h || !h->initialized || h->entered || h->state != SUNXI_MMC_READY || !taken || h->irq_taken) return 0;
    h->irq_taken = taken; h->irq_context = context;
    return 1;
}
enum sunxi_mmc_wait sunxi_mmc_wait_hint(const struct sunxi_mmc *h, uint32_t *delay_us)
{
    if (!h || h->wait == SUNXI_MMC_WAIT_NONE || h->state == SUNXI_MMC_DONE || h->state == SUNXI_MMC_FAULT) return SUNXI_MMC_WAIT_NONE;
    if (delay_us) *delay_us = h->wait == SUNXI_MMC_WAIT_TIMER ? h->wait_us : 0;
    return (enum sunxi_mmc_wait)h->wait;
}
int sunxi_mmc_take(struct sunxi_mmc *h, struct sunxi_mmc_result *out)
{
    if (!h || !h->initialized || h->entered || !a733_span_excl(out, sizeof(*out)) ||
        a733_extents_overlap_prechecked((uintptr_t)h, sizeof(*h), (uintptr_t)out, sizeof(*out)) ||
        (h->borrowed &&
            a733_extents_overlap_prechecked((uintptr_t)h->borrowed, h->borrowed_bytes, (uintptr_t)out, sizeof(*out))) ||
        (h->state != SUNXI_MMC_DONE && h->state != SUNXI_MMC_FAULT)) return 0;
    *out = h->result;
    if (h->state == SUNXI_MMC_DONE) {
        h->state = SUNXI_MMC_READY; h->borrowed = 0; h->borrowed_bytes = 0; h->data = 0; h->data_bytes = 0;
        h->writing=0;h->dma_write=0;
    }
    return 1;
}
