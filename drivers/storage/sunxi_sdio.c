/* Native bounded controller implementation. Register/protocol references and
 * source identities are documented in docs/sdio.md. */
#include "sunstone_stack_callbacks.h"
#include "sunxi_sdio.h"
#include "sunxi_smhc.h"
#include "a733_range.h"
#ifdef SUNSTONE_RADIO_PROFILE
#include "a733_radio_profile.h" /* the radio owner's diagnostic profile (include/a733_radio_profile.h) */
#else
#define A733_PROFILE_BEGIN(name) do{}while(0)
#define A733_PROFILE_END(region,name) do{}while(0)
#endif

#define GCTRL SUNXI_SMHC_GCTRL
#define CLKCR SUNXI_SMHC_CLKCR
#define TMOUT SUNXI_SMHC_TMOUT
#define WIDTH SUNXI_SMHC_WIDTH
#define BLKSZ SUNXI_SMHC_BLKSZ
#define BCNT SUNXI_SMHC_BCNT
#define CMD SUNXI_SMHC_CMD
#define ARG SUNXI_SMHC_ARG
#define RESP SUNXI_SMHC_RESP0
#define IMASK SUNXI_SMHC_IMASK
#define RINT SUNXI_SMHC_RINT
#define STATUS SUNXI_SMHC_STATUS
#define NTSR SUNXI_SMHC_NTSR
#define DMAC SUNXI_SMHC_DMAC
#define DLBA SUNXI_SMHC_DLBA
#define IDST SUNXI_SMHC_IDST
#define IDIE SUNXI_SMHC_IDIE
#define EDSD SUNXI_SMHC_EDSD
#define DRIVE SUNXI_SMHC_DRIVE
#define SAMPLE SUNXI_SMHC_SAMPLE
#define FIFO SUNXI_SMHC_FIFO
#define VERSION SUNXI_SMHC_VERSION
#define START SUNXI_SMHC_CMD_START
#define AHB (1u << 31) /* GCTRL CPU FIFO access. */
#define CMD_DONE SUNXI_SMHC_INT_CMD_DONE
#define DATA_OVER SUNXI_SMHC_INT_DATA_DONE
#define SDIO_IRQ SUNXI_SMHC_INT_SDIO
#define ERRORS SUNXI_SMHC_ERRORS
#define UPDATE SUNXI_SMHC_UPDATE
#define TX_REQUEST (1u << 4)
#define RX_REQUEST (1u << 5)
#define GLOBAL_IRQ SUNXI_SMHC_GCTRL_INT_ENABLE
#define FIFO_RESET SUNXI_SMHC_GCTRL_FIFO_RESET
#define DMA_RESET SUNXI_SMHC_GCTRL_DMA_RESET
#define DMA_ENABLE SUNXI_SMHC_GCTRL_DMA_ENABLE
#define SEGMENT SUNXI_SMHC_DMA_SEGMENT
#define LINE 64u /* Cache maintenance covers whole 64-byte lines (include/aarch64_device_memory.h). */

int sunxi_sdio_bind_events(struct sunxi_sdio *h)
{
    if(!h||!h->initialized||h->entered||h->events||h->state!=SUNXI_SDIO_UNPREPARED)return 0;
    h->events=1;return 1;
}
/* The current request's data moves by descriptor DMA. */
static int dma_request(const struct sunxi_sdio *h){return h->config.dma&&!h->request.pio;}
/* A request without data ends within the controller's own bound: the command (48 bits), the response timeout that TMOUT
 * bits 7:0 allow (prepare and retime write 0xff: 255 card clocks) and the response (48 bits), 351 card clocks in all.
 * Where that is shorter than one interrupt and wake of the owner on the interrupt's core (3.97 us measured,
 * docs/designs/service-placement.md), from 88.4 MHz of card clock, the owner waits for it in place (sunxi_sdio_poll).
 * At 200 MHz the bound is 1.8 us and a CMD52 itself about 0.5 us of wire. */
#define RESPONSE_BOUND_CLOCKS (48u + 255u + 48u)
#define WAKE_NS 3970u
static int fast_clock(const struct sunxi_sdio *h)
{ return (uint64_t)RESPONSE_BOUND_CLOCKS * 1000000000u <= (uint64_t)h->card_hz * WAKE_NS; }
static int in_place(const struct sunxi_sdio *h) { return !h->request.bytes && fast_clock(h); }
static uint32_t event_mask(const struct sunxi_sdio *h)
{
    uint32_t mask=h->sdio_pending?0:SDIO_IRQ;
    if(h->state==SUNXI_SDIO_ACTIVE){
        mask|=ERRORS;
        /* A data transfer wakes its owner once, at its end: data-over follows the response, and a missing or failed
         * response raises an error bit. */
        if(!h->response_seen&&!h->request.bytes)mask|=CMD_DONE;
        if(h->request.bytes){
            if(!(h->result.interrupts&DATA_OVER))mask|=DATA_OVER;
            if(!dma_request(h)&&h->result.transferred<h->request.bytes)
                mask|=h->request.argument&START?TX_REQUEST:RX_REQUEST;
        }
    }
    return mask;
}

void sunxi_sdio_stop(struct sunxi_sdio *h, enum sunxi_sdio_error error)
{
    if (h && h->state != SUNXI_SDIO_FAULT) {
        h->result.error = error == SUNXI_SDIO_NO_ERROR ? SUNXI_SDIO_CARD_ERROR : error;
        h->state = SUNXI_SDIO_FAULT;
    }
}
static int rd(struct sunxi_sdio *h, uint32_t offset, uint32_t *value)
{
    if (h->state == SUNXI_SDIO_FAULT) return 0;
    if (SS_STACK_LOAD(sunxi_sdio_ops.read32, h->config.ops.read32)(h->config.context, offset, value)) return 1;
    sunxi_sdio_stop(h, SUNXI_SDIO_IO_ERROR); return 0;
}
static int wr(struct sunxi_sdio *h, uint32_t offset, uint32_t value)
{
    if (h->state == SUNXI_SDIO_FAULT) return 0;
    if (SS_STACK_LOAD(sunxi_sdio_ops.write32, h->config.ops.write32)(h->config.context, offset, value)) return 1;
    sunxi_sdio_stop(h, SUNXI_SDIO_IO_ERROR); return 0;
}
static int barrier(struct sunxi_sdio *h)
{
    if (SS_STACK_LOAD(sunxi_sdio_ops.barrier, h->config.ops.barrier)(h->config.context)) return 1;
    sunxi_sdio_stop(h, SUNXI_SDIO_IO_ERROR); return 0;
}
int sunxi_sdio_time(struct sunxi_sdio *h, uint64_t *out)
{
    uint64_t now;
    if (!h || !a733_span_excl(out, sizeof(*out)) ||
        a733_extents_overlap_prechecked((uintptr_t)h, sizeof(*h), (uintptr_t)out, sizeof(*out)) ||
        h->state == SUNXI_SDIO_FAULT) return 0;
    if (!SS_STACK_LOAD(sunxi_sdio_ops.now, h->config.ops.now)(h->config.context, &now)) {
        sunxi_sdio_stop(h, SUNXI_SDIO_IO_ERROR); return 0;
    }
    if (!a733_monotonic_advance(now, &h->last_now)) { sunxi_sdio_stop(h, SUNXI_SDIO_CLOCK_ERROR); return 0; }
    *out = now; return 1;
}
/* In a trial, a request's own failure ends it in DONE with the error kept and the controller marked for a reset. */
static int trial_end(struct sunxi_sdio *h, enum sunxi_sdio_error e)
{
    if (!h->trial || (h->state != SUNXI_SDIO_QUEUED && h->state != SUNXI_SDIO_ACTIVE)) return 0;
    h->result.error = e; h->dirty = 1; h->state = SUNXI_SDIO_DONE; return 1;
}
static int time_limit(struct sunxi_sdio *h)
{
    uint64_t now;
    if (!sunxi_sdio_time(h, &now)) return 0;
    if (h->deadline && now >= h->deadline) { sunxi_sdio_stop(h, SUNXI_SDIO_TIMEOUT); return 0; }
    return 1;
}
/* The deadline has not passed and, in a trial, the request has been open less than SUNXI_SDIO_TRIAL_US. */
static int still_open(struct sunxi_sdio *h)
{
    if (!time_limit(h)) return 0;
    if ((h->state == SUNXI_SDIO_QUEUED || h->state == SUNXI_SDIO_ACTIVE) && h->trial &&
        h->last_now - h->submitted >= SUNXI_SDIO_TRIAL_US) { (void)trial_end(h, SUNXI_SDIO_TIMEOUT); return 0; }
    return 1;
}
/* While the owner waits in place (fast_clock), the controller's own timeouts end the wait; the clock is read once per
 * SPIN_READS register reads, so that a controller that ends nothing still stops at the request's deadline without a
 * clock read beside every register read. */
#define SPIN_READS 16u
int sunxi_sdio_init(struct sunxi_sdio *h, const struct sunxi_sdio_config *c)
{
    if (!a733_span_excl(h, sizeof(*h)) || !a733_span_excl(c, sizeof(*c)) ||
        a733_extents_overlap_prechecked((uintptr_t)h, sizeof(*h), (uintptr_t)c, sizeof(*c)) ||
        !c->ops.read32 || !c->ops.write32 || !c->ops.barrier || !c->ops.now ||
        !c->module_hz || c->module_hz > 800000 || h->initialized) return 0;
    /* DLBA and the descriptors' next field hold the address shifted right by two: the list ends below 16 GiB. */
    if (c->dma && (!c->ops.dma_sync || ((uintptr_t)c->dma & (LINE - 1u)) ||
        (uint64_t)(uintptr_t)c->dma > (UINT64_C(1) << 34) - SUNXI_SDIO_DMA_DESCRIPTORS * sizeof(*c->dma) ||
        a733_extents_overlap_prechecked((uintptr_t)h, sizeof(*h), (uintptr_t)c->dma,
                                        SUNXI_SDIO_DMA_DESCRIPTORS * sizeof(*c->dma)))) return 0;
    struct sunxi_sdio initial = {0};
    initial.initialized = 1; initial.config = *c; initial.card_hz = c->module_hz / 2;
    if (!initial.card_hz) return 0;
    *h = initial; return 1;
}
int sunxi_sdio_prepare(struct sunxi_sdio *h, uint64_t deadline)
{
    if (!h || h->entered || h->state != SUNXI_SDIO_UNPREPARED || deadline <= h->last_now) return 0;
    h->deadline = deadline; h->step = 0; h->state = SUNXI_SDIO_PREPARING; return 1;
}
static int valid_request(const struct sunxi_sdio_request *r)
{
    if (r->command != 3 && r->command != 5 && r->command != 7 &&
        r->command != 52 && r->command != 53) return 0;
    if (r->command != 53) {
        if ((r->command == 3 && r->argument) ||
            (r->command == 5 && (r->argument & 0xfe000000u)) ||
            (r->command == 7 && (r->argument & 0xffffu)) ||
            (r->command == 52 && (r->argument & ((1u << 26) | (1u << 8))))) return 0;
        return r->data == NULL && r->bytes == 0 && r->block_bytes == 0;
    }
    uint32_t fn = (r->argument >> 28) & 7u, count = r->argument & 511u;
    if ((!fn && !r->pio) || !a733_span_excl(r->data, r->bytes) || !r->bytes || r->bytes > SUNXI_SDIO_MAX_BYTES ||
        (r->bytes & 3u)) return 0;
    size_t expected;
    if (r->argument & (1u << 27)) {
        if (!count || r->block_bytes < 4 || r->block_bytes > 512 || (r->block_bytes & 3u)) return 0;
        expected = count * (size_t)r->block_bytes;
    } else {
        if (r->block_bytes) return 0;
        expected = count ? count : 512;
    }
    if (r->bytes != expected) return 0;
    if ((r->argument & (1u << 26)) && r->bytes - 1 > 0x1ffffu - ((r->argument >> 9) & 0x1ffffu)) return 0;
    return 1;
}
int sunxi_sdio_submit(struct sunxi_sdio *h, const struct sunxi_sdio_request *r, uint64_t deadline)
{
    if (!h || h->entered || h->state != SUNXI_SDIO_READY || h->dirty || deadline <= h->last_now ||
        !a733_span_excl(r, sizeof(*r)) ||
        a733_extents_overlap_prechecked((uintptr_t)h, sizeof(*h), (uintptr_t)r, sizeof(*r)) ||
        !valid_request(r)) return 0;
    /* With DMA the buffer is the lines the cache maintenance covers, and the descriptors reach it below 16 GiB. */
    const int dma = h->config.dma && !r->pio;
    size_t span = dma ? (r->bytes + LINE - 1u) & ~(size_t)(LINE - 1u) : r->bytes;
    if (r->bytes && dma &&
        (((uintptr_t)r->data & (LINE - 1u)) || (uint64_t)(uintptr_t)r->data > (UINT64_C(1) << 34) - span ||
         a733_extents_overlap_prechecked((uintptr_t)h->config.dma, SUNXI_SDIO_DMA_DESCRIPTORS * sizeof(*h->config.dma),
                                         (uintptr_t)r->data, span))) return 0;
    if (r->bytes &&
        (a733_extents_overlap_prechecked((uintptr_t)h, sizeof(*h), (uintptr_t)r->data, span) ||
         a733_extents_overlap_prechecked((uintptr_t)r, sizeof(*r), (uintptr_t)r->data, span))) return 0;
    h->request = *r; h->result = (struct sunxi_sdio_result){0}; h->deadline = deadline; h->submitted = h->last_now;
    h->step = 0; h->response_seen = 0; h->state = SUNXI_SDIO_QUEUED; return 1;
}
/* Programmed I/O with events, manual 11.3.8.17: receive above 15 words, transmit at or below 240 words; packet tails
 * request service below the watermark. DMA: the board kernel's v5p3x value, 8-word bursts, receive watermark 7,
 * transmit watermark 248 (SUNXI_SMHC_FTRGL_VALUE). Written and read back. */
static int fifo_levels(struct sunxi_sdio *h)
{
    uint32_t value, want = h->config.dma ? SUNXI_SMHC_FTRGL_VALUE : 0x000f00f0u;
    if (!h->events && !h->config.dma) return 1;
    if (!wr(h, SUNXI_SMHC_FTRGL, want) || !rd(h, SUNXI_SMHC_FTRGL, &value)) return 0;
    if (value != want) { sunxi_sdio_stop(h, SUNXI_SDIO_SETUP_ERROR); return 0; }
    return 1;
}
static void prepare_step(struct sunxi_sdio *h)
{
    uint32_t value;
    switch (h->step) {
    case 0:
        if (!rd(h, VERSION, &h->version)) return;
        value = h->version & 0xffffffu;
        if (value < 0x50300u || value >= 0x60000u) { sunxi_sdio_stop(h, SUNXI_SDIO_VARIANT_ERROR); return; }
        if (!wr(h, GCTRL, 7)) return;
        h->step = 1; return;
    case 1:
        if (!rd(h, GCTRL, &value) || (value & 7)) return;
        if(h->events)h->event_live=1; /* A failed following write may take effect. */
        if (!wr(h, CLKCR, 0) || !wr(h, IMASK, 0) || !wr(h, IDIE, 0) ||
            !wr(h, DMAC, 0) || !wr(h, GCTRL, AHB|(h->events?GLOBAL_IRQ:0))) return;
        if (!fifo_levels(h)) return;
        h->step = 2; return;
    case 2:
        if (!rd(h, NTSR, &value) || !wr(h, NTSR, value & ~START)) return;
        if (!rd(h, EDSD, &value) || !wr(h, EDSD, value & ~1u)) return;
        if (!rd(h, DRIVE, &value) || !wr(h, DRIVE, (value & ~(3u << 16)) | (3u << 16))) return;
        if (!wr(h, SAMPLE, 1u << 7) || !wr(h, WIDTH, 0) || !wr(h, TMOUT, UINT32_MAX) ||
            !barrier(h) || !wr(h, CMD, UPDATE)) return;
        h->step = 3; return;
    case 3:
        if (!rd(h, CMD, &value) || (value & START)) return;
        if (!wr(h, CLKCR, 1u << 16) || !barrier(h) || !wr(h, CMD, UPDATE)) return;
        h->step = 4; return;
    default:
        if (!rd(h, CMD, &value) || (value & START)) return;
        if (!rd(h, CLKCR, &value)) return;
        if (value != (1u << 16)) { sunxi_sdio_stop(h, SUNXI_SDIO_SETUP_ERROR); return; }
        if (!rd(h, WIDTH, &value)) return;
        if (value != 0) { sunxi_sdio_stop(h, SUNXI_SDIO_SETUP_ERROR); return; }
        if (!rd(h, NTSR, &value)) return;
        if (value & START) { sunxi_sdio_stop(h, SUNXI_SDIO_SETUP_ERROR); return; }
        /* poll's final clock check still covers completion. */
        h->state = SUNXI_SDIO_READY; return;
    }
}
/* Set THLD's read threshold to the block size, read back. The value found is kept for quiesce. */
static int read_threshold(struct sunxi_sdio *h, uint32_t block)
{
    uint32_t value, want;
    if (!rd(h, SUNXI_SMHC_THLD, &value)) return 0;
    if (!h->thld_set) { h->thld_found = value; h->thld_set = 1; }
    want = (value & ~SUNXI_SMHC_THLD_READ_MASK) | SUNXI_SMHC_THLD_READ_SIZE(block) | SUNXI_SMHC_THLD_READ_ENABLE;
    if (value == want) return 1;
    if (!wr(h, SUNXI_SMHC_THLD, want) || !rd(h, SUNXI_SMHC_THLD, &value)) return 0;
    if (value != want) { sunxi_sdio_stop(h, SUNXI_SDIO_SETUP_ERROR); return 0; }
    return 1;
}
/* The resets issue_step started for a data transfer have completed: the FIFO, and with DMA the DMA interface and
 * the IDMAC. */
static int resets_done(struct sunxi_sdio *h, uint32_t *value)
{
    if (!rd(h, GCTRL, value) || (*value & (dma_request(h) ? FIFO_RESET | DMA_RESET : FIFO_RESET))) return 0;
    return !dma_request(h) || (rd(h, DMAC, value) && !(*value & SUNXI_SMHC_DMAC_RESET));
}
/* Chain the request's buffer in 4 KiB descriptors, the last pointing at a zeroed slot, as the board kernel's
 * sunxi_mmc_init_idma_des does; clean the buffer; then point the IDMAC at the list and start it
 * (sunxi_mmc_start_dma). Only a read's last descriptor raises the receive interrupt, which IDIE enables when the
 * owner waits on events: the board kernel enables it for reads and waits for it besides data-over. */
static int sdio_dma_start(struct sunxi_sdio *h)
{
    volatile struct sunxi_mmc_dma_descriptor *d = h->config.dma;
    uintptr_t buffer = (uintptr_t)h->request.data;
    size_t bytes = h->request.bytes;
    unsigned n = (unsigned)((bytes + SEGMENT - 1u) / SEGMENT);
    uint64_t began, ended;
    uint32_t value;
    for (unsigned i = 0; i < n; ++i) {
        size_t left = bytes - (size_t)i * SEGMENT;
        uint32_t config = SUNXI_SMHC_DES_OWN | SUNXI_SMHC_DES_CH | SUNXI_SMHC_DES_DIC;
        if (!i) config |= SUNXI_SMHC_DES_FD;
        if (i == n - 1u) config = (config | SUNXI_SMHC_DES_LD) & ~SUNXI_SMHC_DES_DIC;
        d[i].size = (uint32_t)(left < SEGMENT ? left : SEGMENT);
        d[i].buffer = (uint32_t)((buffer + (uintptr_t)i * SEGMENT) >> 2);
        d[i].next = (uint32_t)((uintptr_t)&d[i + 1u] >> 2);
        d[i].config = config;
    }
    d[n].config = 0; d[n].size = 0; d[n].buffer = 0; d[n].next = 0;
    if (!sunxi_sdio_time(h, &began)) return 0;
    if (SS_STACK_LOAD(sunxi_sdio_ops.dma_sync, h->config.ops.dma_sync)(h->config.context, h->request.data, bytes, SUNXI_SDIO_DMA_BEFORE) != 1) {
        sunxi_sdio_stop(h, SUNXI_SDIO_IO_ERROR); return 0;
    }
    if (!sunxi_sdio_time(h, &ended)) return 0;
    h->counts.copy += ended - began; h->dma_received = 0;
    return barrier(h) && wr(h, DLBA, (uint32_t)((uintptr_t)d >> 2)) && wr(h, IDST, SUNXI_SMHC_IDST_CLEAR) &&
        wr(h, IDIE, h->events && !(h->request.argument & START) ? SUNXI_SMHC_IDST_RECEIVE : 0) &&
        rd(h, GCTRL, &value) && wr(h, GCTRL, value | DMA_ENABLE) && wr(h, DMAC, SUNXI_SMHC_DMAC_ON);
}
/* A DMA transfer's data is in place: data-over, and for a read the receive interrupt, have been seen and every used
 * descriptor is closed. A read's buffer is then invalidated. Returns 1 once the data is complete. */
static int sdio_dma_step(struct sunxi_sdio *h)
{
    uint32_t idst;
    int write = (h->request.argument & START) != 0;
    if (!rd(h, IDST, &idst)) return 0;
    h->result.dma_status = idst;
    if (idst & SUNXI_SMHC_IDST_ERRORS) { sunxi_sdio_stop(h, SUNXI_SDIO_CONTROLLER_ERROR); return 0; }
    if (idst & SUNXI_SMHC_IDST_RECEIVE) h->dma_received = 1;
    if ((idst & SUNXI_SMHC_IDST_CLEAR) && !wr(h, IDST, idst & SUNXI_SMHC_IDST_CLEAR)) return 0;
    if (!h->response_seen || !(h->result.interrupts & DATA_OVER) || (!write && !h->dma_received)) return 0;
    unsigned n = (unsigned)((h->request.bytes + SEGMENT - 1u) / SEGMENT);
    for (unsigned i = 0; i < n; ++i) if (h->config.dma[i].config & SUNXI_SMHC_DES_OWN) return 0;
    if (!write) {
        uint64_t began, ended;
        if (!sunxi_sdio_time(h, &began)) return 0;
        if (SS_STACK_LOAD(sunxi_sdio_ops.dma_sync, h->config.ops.dma_sync)(h->config.context, h->request.data, h->request.bytes, SUNXI_SDIO_DMA_AFTER) != 1) {
            sunxi_sdio_stop(h, SUNXI_SDIO_IO_ERROR); return 0;
        }
        if (!sunxi_sdio_time(h, &ended)) return 0;
        h->counts.copy += ended - began;
    }
    h->result.transferred = h->request.bytes; h->counts.words += h->request.bytes / 4u;
    return 1;
}
#define TIMING_FIELDS (START | 0x331u) /* NTSR: new mode (bit 31), data (9:8) and command (5:4) sample phase, bit 0. */
#define HIGH_SPEED_NTSR (START | 0x110u)
/* A TUNED CMD53 write runs in the new timing mode with phases 0 and SAMP_DL 0x80 (writing 1); its end restores the
 * old mode and the tuned delay (writing 0). */
static int tuned_write(struct sunxi_sdio *h, unsigned writing)
{
    uint32_t value;
    return rd(h, NTSR, &value) && wr(h, NTSR, (value & ~TIMING_FIELDS) | (writing ? START : 0u)) &&
        wr(h, SAMPLE, writing ? 0x80u : 0x80u | h->sample_delay);
}
static void issue_step(struct sunxi_sdio *h)
{
    uint32_t value;
    if (!rd(h, STATUS, &value)) return;
    h->result.status = value;
    if (value & ((1u << 9) | (1u << 10))) return;
    if (h->request.bytes && h->step == 0) {
        if (!rd(h, GCTRL, &value)) return;
        if (dma_request(h)) {
            /* The board kernel's start of every data transfer (sunxi-mmc.c sunxi_mmc_start_dma): reset the FIFO, the
             * DMA interface and the IDMAC, with the FIFO routed to the DMA. */
            if (!wr(h, GCTRL, (value | FIFO_RESET | DMA_RESET) & ~(AHB | DMA_ENABLE)) ||
                !wr(h, DMAC, SUNXI_SMHC_DMAC_RESET)) return;
        } else if (!wr(h, GCTRL, (value | AHB | FIFO_RESET) & ~DMA_ENABLE)) return;
        /* The resets usually finish within the next register read: go on in this poll when they have, as the board
         * kernel programs the transfer straight after them (sunxi_mmc_start_dma). */
        h->step = 1;
    }
    if (h->request.bytes && !resets_done(h, &value)) return;
    uint32_t command = START | SUNXI_SMHC_CMD_RESP | h->request.command;
    if (h->request.command != 5) command |= SUNXI_SMHC_CMD_CRC; /* R4 has no CRC. */
    if (h->request.bytes) {
        command |= SUNXI_SMHC_CMD_DATA | SUNXI_SMHC_CMD_WAIT;
        if (h->request.argument & START) command |= SUNXI_SMHC_CMD_WRITE;
        uint32_t block = h->request.block_bytes ? h->request.block_bytes : (uint32_t)h->request.bytes;
        if (!wr(h, BLKSZ, block) || !wr(h, BCNT, (uint32_t)h->request.bytes)) return;
        /* A read longer than the FIFO fills it whenever the CPU drains more slowly than the card sends (25 MB/s at
         * 50 MHz four-bit fills 4 KiB in 164 us). The read threshold at the block size makes the controller pause
         * between blocks; without it the clock stops inside a block and the block's CRC fails. */
        if (!(h->request.argument & START) && !read_threshold(h, block)) return;
        size_t blocks = (h->request.bytes + 511u) / 512u;
        if (!(h->request.argument & START) && blocks > h->largest_read_blocks)
            h->largest_read_blocks = (uint16_t)(blocks > 65535u ? 65535u : blocks);
        if (!(h->request.argument & START)) { ++h->counts.reads; h->counts.read_blocks += blocks; }
        if (dma_request(h) && !sdio_dma_start(h)) return;
        if ((h->request.argument & START) && h->timing == SUNXI_SDIO_TUNED && !tuned_write(h, 1)) return;
    }
    /* Preserve persistent SDIO/card interrupt bits; never request auto-CMD12. */
    uint32_t mask=(h->sdio_pending?0:SDIO_IRQ)|ERRORS|(h->request.bytes?0u:CMD_DONE);
    if(h->request.bytes)mask|=DATA_OVER|(dma_request(h)?0u:h->request.argument&START?TX_REQUEST:RX_REQUEST);
    if (!wr(h, RINT, 0xffffu) || (h->events&&!wr(h,IMASK,mask)) || !wr(h, ARG, h->request.argument) ||
        !barrier(h) || !wr(h, CMD, command)) return;
    h->state = SUNXI_SDIO_ACTIVE;
}
/* Old-mode (NTSR bit 31 clear) default speed at 25 MHz uses the same delays
 * as identification in the pinned tm4 table: command and data output at 180
 * degrees, sample delay zero with the enable bit. Preparation set both. */
#define DRIVE_PH180 (3u << 16)
#define SAMPLE_DELAY 0xbfu
/* A controller error ends the request. The result keeps the raw interrupt bits that named it and the status
 * register (FIFO level and state machines) read at that moment, so the fault can be told apart afterwards. */
static void controller_fault(struct sunxi_sdio *h, uint32_t raw)
{
    uint32_t status;
    h->result.interrupts |= raw;
    if (!rd(h, STATUS, &status)) return;
    h->result.status = status;
    if (!trial_end(h, SUNXI_SDIO_CONTROLLER_ERROR)) sunxi_sdio_stop(h, SUNXI_SDIO_CONTROLLER_ERROR);
}
static int controller_errors(struct sunxi_sdio *h)
{
    uint32_t raw;
    if (!rd(h, RINT, &raw)) return 0;
    h->sdio_pending |= (raw & SDIO_IRQ) != 0;
    if (raw & ERRORS) { controller_fault(h, raw); return 0; }
    return 1;
}
/* CLKCR bit 31: a clock update ignores DAT0, which a card may hold low (sunxi_mmc_oclk_onoff, ignore_dat0). */
#define MASK_DAT0 (1u << 31)
/* TMOUT during the sweep, the microSD core's: 262,144 card clocks of data timeout (1.3 ms at 200 MHz) and 255 of
 * response timeout, so a CMD19 at a failing delay ends quickly. */
#define TUNE_TIMEOUT 0x040000ffu
/* SD physical layer 9.10 section 4.2.4.5 and the board kernel's tuning_blk_4b: the four-bit tuning block. */
static const uint8_t tuning_pattern[64] = {
    0xff, 0x0f, 0xff, 0x00, 0xff, 0xcc, 0xc3, 0xcc, 0xc3, 0x3c, 0xcc, 0xff, 0xfe, 0xff, 0xfe, 0xef,
    0xff, 0xdf, 0xff, 0xdd, 0xff, 0xfb, 0xff, 0xfb, 0xbf, 0xff, 0x7f, 0xff, 0x77, 0xf7, 0xbd, 0xef,
    0xff, 0xf0, 0xff, 0xf0, 0x0f, 0xfc, 0xcc, 0x3c, 0xcc, 0x33, 0xcc, 0xcf, 0xff, 0xef, 0xff, 0xee,
    0xff, 0xfd, 0xff, 0xfd, 0xdf, 0xff, 0xbf, 0xff, 0xbb, 0xff, 0xf7, 0xff, 0xf7, 0x7f, 0x7b, 0xde };
static uint32_t timing_ntsr(unsigned timing) { return timing == SUNXI_SDIO_HIGH_SPEED ? HIGH_SPEED_NTSR : 0u; }
static void retime_start(struct sunxi_sdio *h, uint64_t deadline)
{
    h->deadline = deadline; h->step = 0;
    h->request = (struct sunxi_sdio_request){0}; h->result = (struct sunxi_sdio_result){0};
    h->state = SUNXI_SDIO_RETIMING;
}
int sunxi_sdio_retime(struct sunxi_sdio *h, unsigned timing, unsigned divisor, uint32_t module_hz, uint64_t deadline)
{
    uint32_t limit = timing == SUNXI_SDIO_DEFAULT_SPEED ? 50000000u : timing == SUNXI_SDIO_HIGH_SPEED ? 100000000u :
                     timing == SUNXI_SDIO_TUNED ? 416000000u : 0u;
    if (!h || h->entered || h->state != SUNXI_SDIO_READY || !h->wide || !module_hz || module_hz > limit ||
        divisor > 32 || (divisor ? !h->config.ops.module : module_hz != 2u * h->card_hz) || deadline <= h->last_now) return 0;
    h->divisor = (uint8_t)divisor; h->module_change = divisor != 0; h->next_timing = (uint8_t)timing;
    h->next_module_hz = module_hz; h->tuning = 0; h->sample_delay = 0;
    retime_start(h, deadline); return 1;
}
int sunxi_sdio_tune(struct sunxi_sdio *h, uint64_t deadline)
{
    if (!h || h->entered || h->state != SUNXI_SDIO_READY || h->dirty || h->timing != SUNXI_SDIO_TUNED ||
        deadline <= h->last_now) return 0;
    h->module_change = 0; h->next_timing = SUNXI_SDIO_TUNED; h->next_module_hz = 2u * h->card_hz;
    h->tuning = 1; h->tune_delay = 0; h->tune_repeat = 0; h->tune_map = 0; h->tune_start = 0; h->tune_width = 0;
    h->sample_delay = 0;
    retime_start(h, deadline); return 1;
}
int sunxi_sdio_trial(struct sunxi_sdio *h, unsigned on)
{
    if (!h || h->entered || h->state != SUNXI_SDIO_READY || on > 1 || (!on && h->dirty)) return 0;
    h->trial = (uint8_t)on; return 1;
}
/* After a delay is judged: the next delay, or once all 64 are, the window and its middle. Either way the retime
 * steps run again from the reset. */
static void tune_next(struct sunxi_sdio *h, unsigned passed)
{
    if (passed) h->tune_map |= UINT64_C(1) << h->tune_delay;
    h->tune_repeat = 0; h->step = 0;
    if (++h->tune_delay < 64u) { h->sample_delay = h->tune_delay; return; }
    unsigned best = 0, start = 0, run = 0;
    for (unsigned d = 0; d < 64u; ++d) {
        if ((h->tune_map >> d) & 1u) { if (++run > best) { best = run; start = d + 1u - run; } } else run = 0;
    }
    h->tune_start = (uint8_t)start; h->tune_width = (uint8_t)best; h->tuning = 0;
    h->sample_delay = (uint8_t)(best >= SUNXI_SDIO_TUNE_WINDOW ? start + best / 2u : 0u);
}
static void retime_step(struct sunxi_sdio *h)
{
    uint32_t value;
    switch (h->step) {
    case 0:
        if (!rd(h, GCTRL, &value) || !wr(h, GCTRL, value | 7u)) return;
        h->step = 1; return;
    case 1:
        if (!rd(h, GCTRL, &value) || (value & 7u)) return;
        /* The set prepare made; then the card clock stops. */
        if (!wr(h, RINT, 0xffffu) || !wr(h, IMASK, 0) || !wr(h, IDIE, 0) || !wr(h, DMAC, 0) ||
            !wr(h, GCTRL, AHB | (h->events ? GLOBAL_IRQ : 0u)) || !fifo_levels(h) ||
            !wr(h, CLKCR, MASK_DAT0) || !barrier(h) || !wr(h, CMD, UPDATE)) return;
        h->dirty = 0; h->step = 2; return;
    case 2:
        if (!rd(h, CMD, &value) || (value & START)) return;
        if (h->module_change) {
            /* Fresh deadline observations surround the platform's module change. */
            if (!time_limit(h)) return;
            if (SS_STACK_LOAD(sunxi_sdio_ops.module, h->config.ops.module)(h->config.context, h->divisor) != 1) { sunxi_sdio_stop(h, SUNXI_SDIO_IO_ERROR); return; }
            if (!time_limit(h)) return;
            h->module_change = 0;
        }
        if (!rd(h, NTSR, &value) || !wr(h, NTSR, (value & ~TIMING_FIELDS) | timing_ntsr(h->next_timing)) ||
            !rd(h, DRIVE, &value) || !wr(h, DRIVE, value | DRIVE_PH180) || !wr(h, SAMPLE, 0x80u | h->sample_delay) ||
            !wr(h, TMOUT, h->tuning ? TUNE_TIMEOUT : UINT32_MAX) || !wr(h, WIDTH, 1) ||
            !wr(h, CLKCR, (1u << 16) | MASK_DAT0) || !barrier(h) || !wr(h, CMD, UPDATE)) return;
        h->step = 3; return;
    case 3: {
        if (!rd(h, CMD, &value) || (value & START)) return;
        uint32_t clock, width, drive, sample, timing, timeout;
        if (!wr(h, CLKCR, 1u << 16) || !rd(h, CLKCR, &clock) || !rd(h, WIDTH, &width) || !rd(h, DRIVE, &drive) ||
            !rd(h, SAMPLE, &sample) || !rd(h, NTSR, &timing) || !rd(h, TMOUT, &timeout)) return;
        if (clock != (1u << 16) || width != 1 || (drive & DRIVE_PH180) != DRIVE_PH180 ||
            (sample & SAMPLE_DELAY) != (0x80u | h->sample_delay) || (timing & TIMING_FIELDS) != timing_ntsr(h->next_timing) ||
            timeout != (h->tuning ? TUNE_TIMEOUT : UINT32_MAX)) {
            sunxi_sdio_stop(h, SUNXI_SDIO_SETUP_ERROR); return;
        }
        h->timing = h->next_timing; h->card_hz = h->next_module_hz / 2u;
        if (h->tuning) { h->step = 4; return; }
        h->state = SUNXI_SDIO_READY; return;
    }
    case 4: /* CMD19 moves its block through the FIFO by the CPU. */
        if (!rd(h, GCTRL, &value) || !wr(h, GCTRL, (value | FIFO_RESET) & ~DMA_ENABLE)) return;
        h->step = 5; return;
    case 5:
        if (!rd(h, GCTRL, &value) || (value & FIFO_RESET)) return;
        if (!read_threshold(h, 64) || !wr(h, BLKSZ, 64) || !wr(h, BCNT, 64) || !wr(h, RINT, 0xffffu) ||
            !wr(h, ARG, 0) || !barrier(h) ||
            !wr(h, CMD, START | SUNXI_SMHC_CMD_RESP | SUNXI_SMHC_CMD_CRC | SUNXI_SMHC_CMD_DATA | SUNXI_SMHC_CMD_WAIT | 19u))
            return;
        h->attempt_at = h->last_now; h->step = 6; return;
    default: {
        /* The R1 status is not judged, as the board kernel's loop does not: it looks at the command and data errors
         * and compares the block. */
        uint32_t raw, word;
        if (!rd(h, RINT, &raw)) return;
        h->sdio_pending |= (raw & SDIO_IRQ) != 0;
        if ((raw & ERRORS) || h->last_now - h->attempt_at >= SUNXI_SDIO_TUNE_ATTEMPT_US) { tune_next(h, 0); return; }
        if ((raw & (CMD_DONE | DATA_OVER)) != (CMD_DONE | DATA_OVER)) return;
        unsigned same = 1;
        for (unsigned i = 0; i < 16u; ++i) {
            if (!rd(h, FIFO, &word)) return;
            const uint8_t *b = tuning_pattern + 4u * i;
            same &= word == ((uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24);
        }
        if (!same) { tune_next(h, 0); return; }
        if (++h->tune_repeat < SUNXI_SDIO_TUNE_REPEATS) { h->step = 4; return; }
        tune_next(h, 1); return;
    }
    }
}
int sunxi_sdio_widen(struct sunxi_sdio *h, unsigned divisor, uint64_t deadline)
{
    if (!h || h->entered || h->state != SUNXI_SDIO_READY || h->wide || !h->config.ops.module ||
        divisor < 8 || divisor > 32 || deadline <= h->last_now) return 0;
    h->deadline = deadline; h->step = 0; h->divisor = (uint8_t)divisor;
    h->request = (struct sunxi_sdio_request){0}; h->result = (struct sunxi_sdio_result){0};
    h->state = SUNXI_SDIO_WIDENING; return 1;
}
static void widen_step(struct sunxi_sdio *h)
{
    uint32_t value;
    unsigned divisor = h->divisor;
    switch (h->step) {
    case 0:
        /* Stop the card clock only between commands, with no card busy state. */
        if (!rd(h, CMD, &value) || (value & START) || !rd(h, STATUS, &value)) return;
        h->result.status = value;
        if (value & SUNXI_SMHC_STATUS_BUSY) return;
        if (!controller_errors(h) || !wr(h, CLKCR, 0) || !barrier(h) || !wr(h, CMD, UPDATE)) return;
        h->step = 1; return;
    case 1:
        if (!rd(h, CMD, &value) || (value & START)) return;
        if (!controller_errors(h) || !rd(h, CLKCR, &value)) return;
        if (value) { sunxi_sdio_stop(h, SUNXI_SDIO_SETUP_ERROR); return; }
        /* Fresh deadline observations surround the platform's module change. */
        if (!time_limit(h)) return;
        if (SS_STACK_LOAD(sunxi_sdio_ops.module, h->config.ops.module)(h->config.context, divisor) != 1) { sunxi_sdio_stop(h, SUNXI_SDIO_IO_ERROR); return; }
        if (!time_limit(h)) return;
        h->step = 2; return;
    case 2:
        if (!wr(h, WIDTH, 1) || !wr(h, CLKCR, 1u << 16) || !barrier(h) || !wr(h, CMD, UPDATE)) return;
        h->step = 3; return;
    default:
        if (!rd(h, CMD, &value) || (value & START)) return;
        if (!controller_errors(h)) return;
        uint32_t clock, width, drive, sample, timing;
        if (!rd(h, CLKCR, &clock) || !rd(h, WIDTH, &width) || !rd(h, DRIVE, &drive) ||
            !rd(h, SAMPLE, &sample) || !rd(h, NTSR, &timing)) return;
        if (clock != (1u << 16) || width != 1 || (drive & DRIVE_PH180) != DRIVE_PH180 ||
            (sample & SAMPLE_DELAY) != (1u << 7) || (timing & START) != 0) {
            sunxi_sdio_stop(h, SUNXI_SDIO_SETUP_ERROR); return;
        }
        h->card_hz = 400000000u / (2u * divisor); h->wide = 1; h->state = SUNXI_SDIO_READY; return;
    }
}
int sunxi_sdio_quiesce(struct sunxi_sdio *h, uint64_t deadline)
{
    if (!h || h->entered || h->state != SUNXI_SDIO_READY || deadline <= h->last_now) return 0;
    h->deadline = deadline; h->step = 0;
    h->request = (struct sunxi_sdio_request){0}; h->result = (struct sunxi_sdio_result){0};
    h->state = SUNXI_SDIO_QUIESCING; return 1;
}
static void quiesce_step(struct sunxi_sdio *h)
{
    uint32_t value;
    switch (h->step) {
    case 0:
        if (!rd(h, CMD, &value) || (value & START) || !rd(h, STATUS, &value)) return;
        h->result.status = value;
        if (value & SUNXI_SMHC_STATUS_BUSY) return;
        if (!controller_errors(h) || !wr(h, CLKCR, 0) || !barrier(h) || !wr(h, CMD, UPDATE)) return;
        h->step = 1; return;
    case 1:
        if (!rd(h, CMD, &value) || (value & START)) return;
        if (!rd(h, CLKCR, &value)) return;
        if (value) { sunxi_sdio_stop(h, SUNXI_SDIO_SETUP_ERROR); return; }
        /* With DMA, the IDMAC is reset, which also turns it off, and the FIFO goes back to the DMA-off state. */
        if (!wr(h, IMASK, 0) || !wr(h, IDIE, 0) ||
            (h->config.dma && !wr(h, DMAC, SUNXI_SMHC_DMAC_RESET)) ||
            ((h->events || h->config.dma) && (!rd(h, GCTRL, &value) ||
                !wr(h, GCTRL, value & ~(GLOBAL_IRQ | (h->config.dma ? DMA_ENABLE : 0u)))))) return;
        if (h->thld_set) {
            if (!wr(h, SUNXI_SMHC_THLD, h->thld_found) || !rd(h, SUNXI_SMHC_THLD, &value)) return;
            if (value != h->thld_found) { sunxi_sdio_stop(h, SUNXI_SDIO_SETUP_ERROR); return; }
            h->thld_set = 0;
        }
        if (!barrier(h)) return;
        h->step = 2; return;
    default: {
        uint32_t clock, mask, dma, control=0, idmac=0;
        if (!rd(h, CLKCR, &clock) || !rd(h, IMASK, &mask) || !rd(h, IDIE, &dma) ||
            ((h->events || h->config.dma) && !rd(h, GCTRL, &control)) || (h->config.dma && !rd(h, DMAC, &idmac))) return;
        if (idmac & SUNXI_SMHC_DMAC_RESET) return; /* The reset clears itself; the deadline bounds the wait. */
        if (clock || mask || dma || (control & (GLOBAL_IRQ | DMA_ENABLE)) || (idmac & SUNXI_SMHC_DMAC_DEFINED)) {
            sunxi_sdio_stop(h, SUNXI_SDIO_SETUP_ERROR); return;
        }
        h->card_hz = 0; h->deadline = 0; h->state = SUNXI_SDIO_QUIESCED; return;
    }
    }
}
/* One-bit operation samples STATUS before every word. Four-bit operation
 * sizes each burst from one FIFO-level sample: the fill level for reads, or
 * one word when the level reads zero but FIFO-empty is clear, and the free
 * space for writes. Raw underrun/overflow remains a terminal error. Returns 0
 * only when a register access failed. */
static int fifo_step(struct sunxi_sdio *h)
{
    uint32_t status, word;
    int write = (h->request.argument & START) != 0;
    unsigned budget = h->wide ? SUNXI_SDIO_FIFO_BUDGET_WIDE : SUNXI_SDIO_FIFO_BUDGET, moved = 0, empty = 0;
    uint64_t began, ended;
    if (!sunxi_sdio_time(h, &began)) return 0;
    while (moved < budget && h->result.transferred < h->request.bytes) {
        if (!rd(h, STATUS, &status)) return 0;
        h->result.status = status;
        unsigned level = SUNXI_SMHC_STATUS_FIFO_LEVEL(status), n;
        if (level > h->peak_level) h->peak_level = (uint16_t)level;
        if (write) n = (status & SUNXI_SMHC_STATUS_FIFO_FULL) || level >= SUNXI_SMHC_FIFO_DEPTH ? 0 : SUNXI_SMHC_FIFO_DEPTH - level;
        else n = (status & SUNXI_SMHC_STATUS_FIFO_EMPTY) ? 0 : level ? level : 1;
        size_t left = (h->request.bytes - h->result.transferred) / 4;
        if (n > left) n = (unsigned)left;
        if (n > budget - moved) n = budget - moved;
        if (n && !h->wide) n = 1;
        if (!n) { empty = 1; break; }
        for (unsigned i = 0; i < n; ++i) {
            uint8_t *p = h->request.data + h->result.transferred;
            if (write) {
                word = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
                if (!wr(h, FIFO, word)) return 0;
            } else {
                if (!rd(h, FIFO, &word)) return 0;
                for (unsigned b = 0; b < 4; ++b) p[b] = (uint8_t)(word >> (8 * b));
            }
            h->result.transferred += 4;
        }
        moved += n;
    }
    if (!sunxi_sdio_time(h, &ended)) return 0;
    h->counts.copy += ended - began; h->counts.words += moved; ++h->counts.polls;
    if (empty) ++h->counts.empty_ends;
    else if (moved == budget && h->result.transferred < h->request.bytes) ++h->counts.cap_ends;
    return 1;
}
static void transfer_step(struct sunxi_sdio *h)
{
    uint32_t raw, status;
    if (!rd(h, RINT, &raw)) return;
    h->sdio_pending |= (raw & SDIO_IRQ) != 0;
    h->result.interrupts |= raw;
    if (raw & ERRORS) { controller_fault(h, raw); return; }
    if ((h->result.interrupts & CMD_DONE) && !h->response_seen) {
        if (!rd(h, RESP, &h->result.response)) return;
        h->response_seen = 1;
        /* R1 error bits31..16, excluding informational CARD_IS_LOCKED bit25.
         * Current-state, ready, ECC-disabled and other status bits are not errors. */
        uint32_t errors = (h->request.command == 52 || h->request.command == 53) ? 0xcb00u :
                          h->request.command == 3 ? 0xe000u : h->request.command == 7 ? 0xfdff0000u : 0;
        if (h->result.response & errors) { if (!trial_end(h, SUNXI_SDIO_RESPONSE_ERROR)) sunxi_sdio_stop(h, SUNXI_SDIO_RESPONSE_ERROR); return; }
    }
    /* A request record retains these bits. Leaving an accounted CMD_DONE
     * asserted would wake the owner repeatedly while its FIFO is empty. */
    if(h->events&&!wr(h,RINT,raw&0xffffu))return;
    if (h->result.transferred < h->request.bytes && !(dma_request(h) ? sdio_dma_step(h) : fifo_step(h))) return;
    if (!h->response_seen || (h->request.bytes &&
        (!(h->result.interrupts & DATA_OVER) || h->result.transferred != h->request.bytes))) return;
    if (!rd(h, STATUS, &status)) return;
    h->result.status = status;
    /* CMD7 and a data write end when the card releases DAT0. At a fast clock that is waited for in place: in run
     * cd122e86 a data write took 162 us on average from its issue to the owner seeing it end, against about 131 us of
     * wire for its 8.6 frames at 200 MHz and a wake and an owner pass of about 20 us, so the card rarely holds DAT0 at
     * data-over, and then briefly. Before, a held DAT0 cost a 50 us observation and a pass. */
    if (h->request.command == 7 || (h->request.bytes && (h->request.argument & START))) {
        A733_PROFILE_BEGIN(busy);
        for (unsigned reads = 1; status & (1u << 9); ++reads) {
            if (!fast_clock(h) || (!(reads % SPIN_READS) && !still_open(h))) return;
            if (!rd(h, STATUS, &status)) return;
            h->result.status = status;
        }
        A733_PROFILE_END(A733_PROFILE_WRITE_BUSY, busy);
    }
    /* Observe late controller errors before accepting a completed transfer. */
    if (!rd(h, RINT, &raw)) return;
    h->result.interrupts |= raw; h->sdio_pending |= (raw & SDIO_IRQ) != 0;
    if (raw & ERRORS) { controller_fault(h, raw); return; }
    if (!wr(h, RINT, h->result.interrupts & 0xffffu)) return;
    if ((h->request.argument & START) && h->request.bytes && h->timing == SUNXI_SDIO_TUNED && !tuned_write(h, 0)) return;
    h->state = SUNXI_SDIO_DONE;
}
/* A request without data at a fast clock (in_place), from its issue to its end in one poll: the raw interrupt bits are
 * read until the response or an error, a response timeout included, has come, and the transfer step then ends it. */
static void respond(struct sunxi_sdio *h)
{
    A733_PROFILE_BEGIN(waited);
    for (unsigned reads = 1; h->state == SUNXI_SDIO_ACTIVE; ++reads) {
        uint32_t raw = 0;
        if (!h->response_seen && !rd(h, RINT, &raw)) return;
        if (h->response_seen || (raw & (CMD_DONE | ERRORS))) transfer_step(h);
        if (h->state == SUNXI_SDIO_ACTIVE && !(reads % SPIN_READS) && !still_open(h)) return;
    }
    A733_PROFILE_END(A733_PROFILE_RESPOND, waited);
}
void sunxi_sdio_poll(struct sunxi_sdio *h)
{
    if (!h || h->entered || h->state == SUNXI_SDIO_FAULT || h->state == SUNXI_SDIO_UNPREPARED || h->state == SUNXI_SDIO_DONE ||
        h->state == SUNXI_SDIO_QUIESCED) return;
    h->entered = 1; ++h->calls;
    enum sunxi_sdio_state state = h->state;
    uint8_t step = h->step, seen = h->response_seen;
    size_t moved = h->result.transferred;
    if (!still_open(h)) goto out;
    switch (h->state) {
    case SUNXI_SDIO_PREPARING: prepare_step(h); break;
    case SUNXI_SDIO_WIDENING: widen_step(h); break;
    case SUNXI_SDIO_RETIMING: retime_step(h); break;
    case SUNXI_SDIO_QUIESCING: quiesce_step(h); break;
    case SUNXI_SDIO_QUEUED: issue_step(h); if (h->state == SUNXI_SDIO_ACTIVE && in_place(h)) respond(h); break;
    case SUNXI_SDIO_ACTIVE: if (in_place(h)) respond(h); else transfer_step(h); break;
    case SUNXI_SDIO_READY: {
        uint32_t raw;
        if (rd(h, RINT, &raw)) h->sdio_pending |= (raw & SDIO_IRQ) != 0;
        break;
    }
    default: break;
    }
    if (h->state != SUNXI_SDIO_FAULT && time_limit(h) &&
        (h->state == SUNXI_SDIO_READY || h->state == SUNXI_SDIO_DONE)) h->deadline = 0;
out:
    if ((h->state != state || h->step != step || h->response_seen != seen ||
         h->result.transferred != moved) && h->progress != UINT64_MAX) ++h->progress;
    h->entered = 0;
}
int sunxi_sdio_take_result(struct sunxi_sdio *h, struct sunxi_sdio_result *r)
{
    if (!h || h->entered || (h->state != SUNXI_SDIO_DONE && h->state != SUNXI_SDIO_FAULT) ||
        !a733_span_excl(r, sizeof(*r)) ||
        a733_extents_overlap_prechecked((uintptr_t)h, sizeof(*h), (uintptr_t)r, sizeof(*r)) ||
        (h->request.bytes &&
            a733_extents_overlap_prechecked((uintptr_t)r, sizeof(*r), (uintptr_t)h->request.data, h->request.bytes))) return 0;
    *r = h->result;
    if (h->state == SUNXI_SDIO_DONE) { h->state = SUNXI_SDIO_READY; h->deadline = 0; }
    return 1;
}
int sunxi_sdio_ack_irq(struct sunxi_sdio *h)
{
    uint32_t raw;
    if (!h || h->entered || h->state != SUNXI_SDIO_READY) return 0;
    h->entered = 1; ++h->calls;
    int ok = time_limit(h) && wr(h, RINT, SDIO_IRQ) && rd(h, RINT, &raw) && time_limit(h);
    if (ok) h->sdio_pending = (raw & SDIO_IRQ) != 0;
    h->entered = 0; return ok;
}
static int event_prepare(struct sunxi_sdio *h,uint64_t *until);
/* One controller call, as a poll is: its time read checks the owner and the deadline once, and the platform may then
 * admit its register accesses plainly (a733_radio_platform.c host_access). */
int sunxi_sdio_event_prepare(struct sunxi_sdio *h,uint64_t *until)
{
    if(!h)return -1;
    if(!a733_span_excl(until,sizeof(*until))||
       a733_extents_overlap_prechecked((uintptr_t)h,sizeof(*h),(uintptr_t)until,sizeof(*until))){
        h->prepare_fail=SUNXI_SDIO_PREPARE_ARGS;return -1;
    }
    if(!h->events){h->prepare_fail=SUNXI_SDIO_PREPARE_NO_EVENTS;return -1;}
    if(h->entered){h->prepare_fail=SUNXI_SDIO_PREPARE_ENTERED;return -1;}
    if(h->state==SUNXI_SDIO_FAULT){h->prepare_fail=SUNXI_SDIO_PREPARE_FAULT;return -1;}
    h->prepare_fail=SUNXI_SDIO_PREPARE_OK;
    h->entered=1;++h->calls;
    const int ready=event_prepare(h,until);
    h->entered=0;return ready;
}
static int event_prepare(struct sunxi_sdio *h,uint64_t *until)
{
    *until=h->deadline;
    if((h->state==SUNXI_SDIO_QUEUED||h->state==SUNXI_SDIO_ACTIVE)&&h->trial&&
       (!*until||h->submitted+SUNXI_SDIO_TRIAL_US<*until))*until=h->submitted+SUNXI_SDIO_TRIAL_US;
    if(h->state==SUNXI_SDIO_UNPREPARED||h->state==SUNXI_SDIO_QUIESCED)return 0;
    if(h->state==SUNXI_SDIO_DONE)return 1;
    uint64_t now;
    if(!sunxi_sdio_time(h,&now)){h->prepare_fail=SUNXI_SDIO_PREPARE_TIME;return -1;}
    if(h->deadline&&now>=h->deadline){h->prepare_fail=SUNXI_SDIO_PREPARE_DEADLINE;sunxi_sdio_stop(h,SUNXI_SDIO_TIMEOUT);return -1;}
    if(h->state==SUNXI_SDIO_ACTIVE||h->state==SUNXI_SDIO_READY){
        uint32_t raw,mask=event_mask(h);
        if(!wr(h,IMASK,mask)||!barrier(h)||!rd(h,RINT,&raw)){h->prepare_fail=SUNXI_SDIO_PREPARE_MMIO;return -1;}
        unsigned function=(raw&SDIO_IRQ)&&!h->sdio_pending;
        h->sdio_pending|=(raw&SDIO_IRQ)!=0;
        if(raw&mask)return 1;
        if(function)return 1;
        if(h->state==SUNXI_SDIO_READY)return 0;
        if(dma_request(h)&&h->result.transferred<h->request.bytes){
            /* A DMA read ends on the IDMAC's receive interrupt (IDIE), after data-over. Closed descriptors and a
             * write's DAT0 release trail the completion bits and raise nothing: those are observed. */
            uint32_t idst;
            if(!rd(h,IDST,&idst)){h->prepare_fail=SUNXI_SDIO_PREPARE_MMIO;return -1;}
            if(idst&(SUNXI_SMHC_IDST_RECEIVE|SUNXI_SMHC_IDST_ERRORS))return 1;
            if(!h->response_seen||!(h->result.interrupts&DATA_OVER)||
                (!(h->request.argument&START)&&!h->dma_received))return 0;
        }else if(!h->response_seen||h->result.transferred<h->request.bytes||
            (h->request.bytes&&!(h->result.interrupts&DATA_OVER)))return 0;
        /* Completion can precede DAT0 release. No new CMD_DONE is promised. */
    }else if(h->state==SUNXI_SDIO_QUEUED){
        uint32_t status,control=0;
        if(!rd(h,STATUS,&status)){h->prepare_fail=SUNXI_SDIO_PREPARE_MMIO;return -1;}
        if(!(status&((1u<<9)|(1u<<10)))){
            if(!h->request.bytes||!h->step)return 1;
            if(resets_done(h,&control))return 1;
            if(h->state==SUNXI_SDIO_FAULT){h->prepare_fail=SUNXI_SDIO_PREPARE_MMIO;return -1;}
        }
    }else{
        uint32_t value;
        if(h->state==SUNXI_SDIO_PREPARING&&h->step==0)return 1;
        if(h->state==SUNXI_SDIO_PREPARING&&h->step==1){
            if(!rd(h,GCTRL,&value)){h->prepare_fail=SUNXI_SDIO_PREPARE_MMIO;return -1;}
            if(!(value&7))return 1;
        }else if((h->state==SUNXI_SDIO_PREPARING&&h->step==2)||
                 (h->state==SUNXI_SDIO_WIDENING&&h->step==2)||
                 (h->state==SUNXI_SDIO_QUIESCING&&h->step>=2))return 1;
        else{
            if(!rd(h,CMD,&value)){h->prepare_fail=SUNXI_SDIO_PREPARE_MMIO;return -1;}
            if(!(value&START)){
                if((h->state==SUNXI_SDIO_WIDENING||h->state==SUNXI_SDIO_QUIESCING)&&h->step==0){
                    if(!rd(h,STATUS,&value)){h->prepare_fail=SUNXI_SDIO_PREPARE_MMIO;return -1;}
                    if(!(value&SUNXI_SMHC_STATUS_BUSY))return 1;
                }else return 1;
            }
        }
    }
    if(now>UINT64_MAX-50){h->prepare_fail=SUNXI_SDIO_PREPARE_OVERFLOW;sunxi_sdio_stop(h,SUNXI_SDIO_CLOCK_ERROR);return -1;}
    uint64_t observe=now+50;
    if(!*until||observe<*until)*until=observe;
    return 0;
}
