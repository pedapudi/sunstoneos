/* Native bounded controller implementation. Register/protocol references and
 * source identities are documented in docs/sdio.md. */
#include "sunxi_sdio.h"
#include "sunxi_smhc.h"
#include "a733_range.h"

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

int sunxi_sdio_bind_events(struct sunxi_sdio *h)
{
    if(!h||!h->initialized||h->entered||h->events||h->state!=SUNXI_SDIO_UNPREPARED)return 0;
    h->events=1;return 1;
}
static uint32_t event_mask(const struct sunxi_sdio *h)
{
    uint32_t mask=h->sdio_pending?0:SDIO_IRQ;
    if(h->state==SUNXI_SDIO_ACTIVE){
        mask|=ERRORS;
        if(!h->response_seen)mask|=CMD_DONE;
        if(h->request.bytes){
            if(!(h->result.interrupts&DATA_OVER))mask|=DATA_OVER;
            if(h->result.transferred<h->request.bytes)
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
    if (h->config.ops.read32(h->config.context, offset, value)) return 1;
    sunxi_sdio_stop(h, SUNXI_SDIO_IO_ERROR); return 0;
}
static int wr(struct sunxi_sdio *h, uint32_t offset, uint32_t value)
{
    if (h->state == SUNXI_SDIO_FAULT) return 0;
    if (h->config.ops.write32(h->config.context, offset, value)) return 1;
    sunxi_sdio_stop(h, SUNXI_SDIO_IO_ERROR); return 0;
}
static int barrier(struct sunxi_sdio *h)
{
    if (h->config.ops.barrier(h->config.context)) return 1;
    sunxi_sdio_stop(h, SUNXI_SDIO_IO_ERROR); return 0;
}
int sunxi_sdio_time(struct sunxi_sdio *h, uint64_t *out)
{
    uint64_t now;
    if (!h || !a733_span_excl(out, sizeof(*out)) ||
        a733_extents_overlap_prechecked((uintptr_t)h, sizeof(*h), (uintptr_t)out, sizeof(*out)) ||
        h->state == SUNXI_SDIO_FAULT) return 0;
    if (!h->config.ops.now(h->config.context, &now)) {
        sunxi_sdio_stop(h, SUNXI_SDIO_IO_ERROR); return 0;
    }
    if (!a733_monotonic_advance(now, &h->last_now)) { sunxi_sdio_stop(h, SUNXI_SDIO_CLOCK_ERROR); return 0; }
    *out = now; return 1;
}
static int time_limit(struct sunxi_sdio *h)
{
    uint64_t now;
    if (!sunxi_sdio_time(h, &now)) return 0;
    if (h->deadline && now >= h->deadline) { sunxi_sdio_stop(h, SUNXI_SDIO_TIMEOUT); return 0; }
    return 1;
}
int sunxi_sdio_init(struct sunxi_sdio *h, const struct sunxi_sdio_config *c)
{
    if (!a733_span_excl(h, sizeof(*h)) || !a733_span_excl(c, sizeof(*c)) ||
        a733_extents_overlap_prechecked((uintptr_t)h, sizeof(*h), (uintptr_t)c, sizeof(*c)) ||
        !c->ops.read32 || !c->ops.write32 || !c->ops.barrier || !c->ops.now ||
        !c->module_hz || c->module_hz > 800000 || h->initialized) return 0;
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
            (r->command == 5 && (r->argument & 0xff000000u)) ||
            (r->command == 7 && (r->argument & 0xffffu)) ||
            (r->command == 52 && (r->argument & ((1u << 26) | (1u << 8))))) return 0;
        return r->data == NULL && r->bytes == 0 && r->block_bytes == 0;
    }
    uint32_t fn = (r->argument >> 28) & 7u, count = r->argument & 511u;
    if (!fn || !a733_span_excl(r->data, r->bytes) || !r->bytes || r->bytes > SUNXI_SDIO_MAX_BYTES ||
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
    if (!h || h->entered || h->state != SUNXI_SDIO_READY || deadline <= h->last_now ||
        !a733_span_excl(r, sizeof(*r)) ||
        a733_extents_overlap_prechecked((uintptr_t)h, sizeof(*h), (uintptr_t)r, sizeof(*r)) ||
        !valid_request(r)) return 0;
    if (r->bytes &&
        (a733_extents_overlap_prechecked((uintptr_t)h, sizeof(*h), (uintptr_t)r->data, r->bytes) ||
         a733_extents_overlap_prechecked((uintptr_t)r, sizeof(*r), (uintptr_t)r->data, r->bytes))) return 0;
    h->request = *r; h->result = (struct sunxi_sdio_result){0}; h->deadline = deadline;
    h->step = 0; h->response_seen = 0; h->state = SUNXI_SDIO_QUEUED; return 1;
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
        /* Manual 11.3.8.17: receive above 15 words, transmit at or below
         * 240 words; packet tails request service below the watermark. */
        if(h->events){
            if(!wr(h,SUNXI_SMHC_FTRGL,0x000f00f0u)||!rd(h,SUNXI_SMHC_FTRGL,&value))return;
            if(value!=0x000f00f0u){sunxi_sdio_stop(h,SUNXI_SDIO_SETUP_ERROR);return;}
        }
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
static void issue_step(struct sunxi_sdio *h)
{
    uint32_t value;
    if (!rd(h, STATUS, &value)) return;
    h->result.status = value;
    if (value & ((1u << 9) | (1u << 10))) return;
    if (h->request.bytes && h->step == 0) {
        if (!rd(h, GCTRL, &value) || !wr(h, GCTRL, (value | AHB | 2u) & ~(1u << 5))) return;
        h->step = 1; return;
    }
    if (h->request.bytes && (!rd(h, GCTRL, &value) || (value & 2))) return;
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
    }
    /* Preserve persistent SDIO/card interrupt bits; never request auto-CMD12. */
    uint32_t mask=(h->sdio_pending?0:SDIO_IRQ)|ERRORS|CMD_DONE;
    if(h->request.bytes)mask|=DATA_OVER|(h->request.argument&START?TX_REQUEST:RX_REQUEST);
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
    sunxi_sdio_stop(h, SUNXI_SDIO_CONTROLLER_ERROR);
}
static int controller_errors(struct sunxi_sdio *h)
{
    uint32_t raw;
    if (!rd(h, RINT, &raw)) return 0;
    h->sdio_pending |= (raw & SDIO_IRQ) != 0;
    if (raw & ERRORS) { controller_fault(h, raw); return 0; }
    return 1;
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
        if (h->config.ops.module(h->config.context, divisor) != 1) { sunxi_sdio_stop(h, SUNXI_SDIO_IO_ERROR); return; }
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
            (sample & SAMPLE_DELAY) != (1u << 7) || (timing & START)) {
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
        if (!wr(h, IMASK, 0) || !wr(h, IDIE, 0) ||
            (h->events&&(!rd(h,GCTRL,&value)||!wr(h,GCTRL,value&~GLOBAL_IRQ)))) return;
        if (h->thld_set) {
            if (!wr(h, SUNXI_SMHC_THLD, h->thld_found) || !rd(h, SUNXI_SMHC_THLD, &value)) return;
            if (value != h->thld_found) { sunxi_sdio_stop(h, SUNXI_SDIO_SETUP_ERROR); return; }
            h->thld_set = 0;
        }
        if (!barrier(h)) return;
        h->step = 2; return;
    default: {
        uint32_t clock, mask, dma, control=0;
        if (!rd(h, CLKCR, &clock) || !rd(h, IMASK, &mask) || !rd(h, IDIE, &dma) ||
            (h->events&&!rd(h,GCTRL,&control))) return;
        if (clock || mask || dma || (control&GLOBAL_IRQ)) { sunxi_sdio_stop(h, SUNXI_SDIO_SETUP_ERROR); return; }
        h->card_hz = 0; h->deadline = 0; h->state = SUNXI_SDIO_QUIESCED; return;
    }
    }
}
static void transfer_step(struct sunxi_sdio *h)
{
    uint32_t raw, status, word;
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
        if (h->result.response & errors) { sunxi_sdio_stop(h, SUNXI_SDIO_RESPONSE_ERROR); return; }
    }
    /* A request record retains these bits. Leaving an accounted CMD_DONE
     * asserted would wake the owner repeatedly while its FIFO is empty. */
    if(h->events&&!wr(h,RINT,raw&0xffffu))return;
    /* One-bit operation samples STATUS before every word. Four-bit operation
     * sizes each burst from one FIFO-level sample: the fill level for reads, or
     * one word when the level reads zero but FIFO-empty is clear, and the free
     * space for writes. Raw underrun/overflow remains a terminal error. */
    int write = (h->request.argument & START) != 0;
    unsigned budget = h->wide ? SUNXI_SDIO_FIFO_BUDGET_WIDE : SUNXI_SDIO_FIFO_BUDGET, moved = 0, empty = 0;
    uint64_t began = 0, ended;
    const int data = h->result.transferred < h->request.bytes;
    if (data && !sunxi_sdio_time(h, &began)) return;
    while (moved < budget && h->result.transferred < h->request.bytes) {
        if (!rd(h, STATUS, &status)) return;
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
                if (!wr(h, FIFO, word)) return;
            } else {
                if (!rd(h, FIFO, &word)) return;
                for (unsigned b = 0; b < 4; ++b) p[b] = (uint8_t)(word >> (8 * b));
            }
            h->result.transferred += 4;
        }
        moved += n;
    }
    if (data) {
        if (!sunxi_sdio_time(h, &ended)) return;
        h->counts.copy += ended - began; h->counts.words += moved; ++h->counts.polls;
        if (empty) ++h->counts.empty_ends;
        else if (moved == budget && h->result.transferred < h->request.bytes) ++h->counts.cap_ends;
    }
    if (!h->response_seen || (h->request.bytes &&
        (!(h->result.interrupts & DATA_OVER) || h->result.transferred != h->request.bytes))) return;
    if (!rd(h, STATUS, &status)) return;
    h->result.status = status;
    if ((h->request.command == 7 || (h->request.bytes && (h->request.argument & START))) && (status & (1u << 9))) return;
    /* Observe late controller errors before accepting a completed transfer. */
    if (!rd(h, RINT, &raw)) return;
    h->result.interrupts |= raw; h->sdio_pending |= (raw & SDIO_IRQ) != 0;
    if (raw & ERRORS) { controller_fault(h, raw); return; }
    if (!wr(h, RINT, h->result.interrupts & 0xffffu)) return;
    h->state = SUNXI_SDIO_DONE;
}
void sunxi_sdio_poll(struct sunxi_sdio *h)
{
    if (!h || h->entered || h->state == SUNXI_SDIO_FAULT || h->state == SUNXI_SDIO_UNPREPARED || h->state == SUNXI_SDIO_DONE ||
        h->state == SUNXI_SDIO_QUIESCED) return;
    h->entered = 1;
    enum sunxi_sdio_state state = h->state;
    uint8_t step = h->step, seen = h->response_seen;
    size_t moved = h->result.transferred;
    if (!time_limit(h)) goto out;
    switch (h->state) {
    case SUNXI_SDIO_PREPARING: prepare_step(h); break;
    case SUNXI_SDIO_WIDENING: widen_step(h); break;
    case SUNXI_SDIO_QUIESCING: quiesce_step(h); break;
    case SUNXI_SDIO_QUEUED: issue_step(h); break;
    case SUNXI_SDIO_ACTIVE: transfer_step(h); break;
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
    if (h->state == SUNXI_SDIO_DONE) h->state = SUNXI_SDIO_READY;
    return 1;
}
int sunxi_sdio_ack_irq(struct sunxi_sdio *h)
{
    uint32_t raw;
    if (!h || h->entered || h->state != SUNXI_SDIO_READY) return 0;
    h->entered = 1;
    int ok = time_limit(h) && wr(h, RINT, SDIO_IRQ) && rd(h, RINT, &raw) && time_limit(h);
    if (ok) h->sdio_pending = (raw & SDIO_IRQ) != 0;
    h->entered = 0; return ok;
}
int sunxi_sdio_event_prepare(struct sunxi_sdio *h,uint64_t *until)
{
    if(!h||!a733_span_excl(until,sizeof(*until))||
       a733_extents_overlap_prechecked((uintptr_t)h,sizeof(*h),(uintptr_t)until,sizeof(*until))||
       !h->events||h->entered||h->state==SUNXI_SDIO_FAULT)return -1;
    *until=h->deadline;
    if(h->state==SUNXI_SDIO_UNPREPARED||h->state==SUNXI_SDIO_QUIESCED)return 0;
    if(h->state==SUNXI_SDIO_DONE)return 1;
    uint64_t now;
    if(!sunxi_sdio_time(h,&now))return -1;
    if(h->deadline&&now>=h->deadline){sunxi_sdio_stop(h,SUNXI_SDIO_TIMEOUT);return -1;}
    if(h->state==SUNXI_SDIO_ACTIVE||h->state==SUNXI_SDIO_READY){
        uint32_t raw,mask=event_mask(h);
        if(!wr(h,IMASK,mask)||!barrier(h)||!rd(h,RINT,&raw))return -1;
        unsigned function=(raw&SDIO_IRQ)&&!h->sdio_pending;
        h->sdio_pending|=(raw&SDIO_IRQ)!=0;
        if(raw&mask)return 1;
        if(function)return 1;
        if(h->state==SUNXI_SDIO_READY)return 0;
        if(!h->response_seen||h->result.transferred<h->request.bytes||
            (h->request.bytes&&!(h->result.interrupts&DATA_OVER)))return 0;
        /* Completion can precede DAT0 release. No new CMD_DONE is promised. */
    }else if(h->state==SUNXI_SDIO_QUEUED){
        uint32_t status,control=0;
        if(!rd(h,STATUS,&status))return -1;
        if(!(status&((1u<<9)|(1u<<10)))){
            if(!h->request.bytes||!h->step)return 1;
            if(!rd(h,GCTRL,&control))return -1;
            if(!(control&2))return 1;
        }
    }else{
        uint32_t value;
        if(h->state==SUNXI_SDIO_PREPARING&&h->step==0)return 1;
        if(h->state==SUNXI_SDIO_PREPARING&&h->step==1){
            if(!rd(h,GCTRL,&value))return -1;
            if(!(value&7))return 1;
        }else if((h->state==SUNXI_SDIO_PREPARING&&h->step==2)||
                 (h->state==SUNXI_SDIO_WIDENING&&h->step==2)||
                 (h->state==SUNXI_SDIO_QUIESCING&&h->step>=2))return 1;
        else{
            if(!rd(h,CMD,&value))return -1;
            if(!(value&START)){
                if((h->state==SUNXI_SDIO_WIDENING||h->state==SUNXI_SDIO_QUIESCING)&&h->step==0){
                    if(!rd(h,STATUS,&value))return -1;
                    if(!(value&SUNXI_SMHC_STATUS_BUSY))return 1;
                }else return 1;
            }
        }
    }
    if(now>UINT64_MAX-50){sunxi_sdio_stop(h,SUNXI_SDIO_CLOCK_ERROR);return -1;}
    uint64_t observe=now+50;
    if(!*until||observe<*until)*until=observe;
    return 0;
}
