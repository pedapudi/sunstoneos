#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* MAP_32BIT */
#endif
#include "sdio_card.h"
#include "aic8800_sdio_codec.h"
#include "sunxi_smhc.h"
#include "a733_radio_platform_native.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
/* The DMA case needs memory below 16 GiB, which a hosted run maps; images that reuse this model freestanding skip it. */
#if __has_include(<sys/mman.h>)
#include <sys/mman.h>
#endif
#ifdef MAP_32BIT
#define SDIO_DMA_MODEL 1
#else
#define SDIO_DMA_MODEL 0
#endif

struct model {
    uint32_t regs[256], r1_status;
    uint8_t card[8][0x20000];
    uint8_t transmitted[511u * 512u]; /* the largest CMD53 write (SUNXI_SDIO_MAX_BYTES) */
    uint64_t now;
    unsigned accesses, words, ready_requests, command_count;
    unsigned bytes, position, status_reads, module_divisor, module_calls;
    int write, active, irq_level, allow_irq_ack, stall_fifo, hold_data_over;
    /* irq_edge: the latch (RINT bit 16) sets only when the card raises its interrupt, not while it holds it raised,
     * as the board's controller does (aic8800_sdio_transport.c RX_STATUS); irq_seen is the level at the last access. */
    int irq_edge, irq_seen;
    int no_cmd_done, hold_reset, r5_error, late_completion, fail_fifo, report_level, fail_module;
    /* Streaming read: the card pushes stream_words words into the 1,024-word FIFO per host tick; arrived counts the
     * bytes in so far. A full FIFO stops the card clock cleanly only between blocks with the read threshold at the
     * block size (THLD, manual 11.3.8.30); anywhere else the model fails the block's CRC (RINT bit 7). */
    int stream, crc; unsigned stream_words, arrived;
    /* Descriptor DMA: the IDMAC walks the list from DLBA once DMAC is 0x82 with GCTRL's DMA enable set and its CPU
     * FIFO bit clear, moving the whole transfer in one host tick, clearing each OWN bit, then raising data-over and, for
     * a read, IDST's receive bit (late_receive: one tick after data-over). idst_error sets IDST bit 2 instead. Cache
     * maintenance calls are logged: the phase, buffer and length of each, and where the transfer stood. */
    int dma, late_receive, idst_error, received_late; unsigned fifo_accesses, descriptors_used;
    unsigned syncs; struct { unsigned phase; uint8_t *buffer; size_t bytes; unsigned position; } sync[8];
    /* Waiting in place: the response reaches RINT only at the cmd_done_after-th RINT read after the command; STATUS
     * reports DAT0 held for busy_reads reads; clock_step advances the clock by one at every reading of it; rint_reads
     * counts RINT reads. */
    unsigned cmd_done_after, cmd_done_due, busy_reads, clock_step, rint_reads;
};
static struct model m;
static struct sunxi_sdio host;
static struct sdio_card card;
static volatile struct sunxi_mmc_dma_descriptor *dma_list;
#if SDIO_DMA_MODEL
/* The IDMAC reaches memory below 16 GiB through 32-bit words of address >> 2; the host model keeps its DMA memory
 * below 4 GiB. */
static void *low_alloc(size_t bytes)
{
    void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    assert(p != MAP_FAILED && (uintptr_t)p < (UINT64_C(1) << 32) - bytes);
    return p;
}
#endif

static int now_cb(void *context, uint64_t *out)
{
    struct model *x = context; ++x->accesses; x->now += x->clock_step; *out = x->now; return 1;
}
static int barrier_cb(void *context) { ++((struct model *)context)->accesses; return 1; }
#if SDIO_DMA_MODEL
static int dma_sync_cb(void *context, uint8_t *buffer, size_t bytes, unsigned phase)
{
    struct model *x = context; ++x->accesses;
    assert(x->dma && !((uintptr_t)buffer & 63u) && x->syncs < 8);
    x->sync[x->syncs].phase = phase; x->sync[x->syncs].buffer = buffer; x->sync[x->syncs].bytes = bytes;
    x->sync[x->syncs++].position = x->position;
    return 1;
}
#endif
static int module_cb(void *context, unsigned divisor)
{
    struct model *x = context; ++x->accesses; ++x->module_calls;
    assert(!(x->regs[0x04 / 4] & (1u << 16)) && !(x->regs[0x18 / 4] & (1u << 31))); /* Card clock stopped. */
    x->module_divisor = divisor; return !x->fail_module;
}
/* The radio's register filter admits every offset the controller core uses (SDC1 at 0x04021000). */
/* The card's interrupt reaches RINT bit 16 before any access that follows it, an acknowledgement included. */
static void irq_latch(struct model *x)
{
    if (x->irq_level && !(x->irq_edge && x->irq_seen)) x->regs[0x38 / 4] |= 1u << 16;
    x->irq_seen = x->irq_level;
}
static int read_cb(void *context, uint32_t offset, uint32_t *out)
{
    struct model *x = context; ++x->accesses; assert(offset < 0x400 && !(offset & 3));
    assert(a733_radio_platform_native_address(UINT32_C(0x04021000) + offset, 0));
    if (offset == 0 && !x->hold_reset) x->regs[0] &= ~7u;
    if (offset == 0x80) { *out = x->regs[offset / 4] | 0x200u; return 1; } /* reserved bits 10:8 read 0x200 on the board */
    if (offset == 0x38) {
        irq_latch(x); ++x->rint_reads;
        if (x->cmd_done_due && !--x->cmd_done_due) x->regs[0x38 / 4] |= 4;
    }
    if (offset == 0x3c && x->stream) {
        ++x->status_reads;
        unsigned level = (x->arrived - x->position) / 4;
        *out = (level ? 0 : 4u) | (level == SUNXI_SMHC_FIFO_DEPTH ? 8u : 0) | (uint32_t)level << 17;
        return 1;
    }
    if (offset == 0x3c) {
        ++x->status_reads;
        *out = x->active && !x->write && (x->stall_fifo || x->position == x->bytes) ? 4u : 0;
        if (x->active && x->write && x->stall_fifo) *out |= 8u;
        /* Optional fill level: all remaining read words are already buffered. */
        if (x->report_level && x->active && !x->write && !x->stall_fifo)
            *out |= ((x->bytes - x->position) / 4) << 17;
        if (x->busy_reads) { --x->busy_reads; *out |= 1u << 9; }
        return 1;
    }
    if (offset == 0x200) {
        ++x->fifo_accesses;
        if (x->fail_fifo && x->position == 4) return 0;
        assert(x->active && !x->write && !x->stall_fifo && x->position + 4 <= x->bytes);
        assert(!x->stream || x->position + 4 <= x->arrived);
        *out = 0;
        for (unsigned i = 0; i < 4; ++i) *out |= (uint32_t)(uint8_t)(x->position + i) << (8 * i);
        x->position += 4; ++x->words;
        if (x->position == x->bytes && !x->hold_data_over) x->regs[0x38 / 4] |= 8;
        return 1;
    }
    *out = x->regs[offset / 4]; return 1;
}
static int write_cb(void *context, uint32_t offset, uint32_t value)
{
    struct model *x = context; ++x->accesses; assert(offset < 0x400 && !(offset & 3));
    assert(a733_radio_platform_native_address(UINT32_C(0x04021000) + offset, 1));
    assert(offset != 0x78); /* eMMC reset must not be toggled for this radio. */
    if (offset == 0x38) {
        irq_latch(x);
        if (value & (1u << 16)) assert(x->allow_irq_ack);
        x->regs[offset / 4] &= ~value;
        if (x->late_completion && value != 0xffffu && (value & 4)) x->now += 1000;
        return 1;
    }
    if (offset == 0x88) { x->regs[offset / 4] &= ~value; return 1; } /* IDST: write one to clear */
    if (offset == 0x80) { x->regs[offset / 4] = value & ~1u; return 1; } /* the soft reset clears itself */
    if (offset == 0x200) {
        ++x->fifo_accesses;
        assert(x->active && x->write && !x->stall_fifo && x->position + 4 <= x->bytes);
        for (unsigned i = 0; i < 4; ++i) x->transmitted[x->position + i] = (uint8_t)(value >> (8 * i));
        x->position += 4; ++x->words;
        if (x->position == x->bytes && !x->hold_data_over) x->regs[0x38 / 4] |= 8;
        return 1;
    }
    x->regs[offset / 4] = value;
    if (offset != 0x18) return 1;
    if (value & (1u << 21)) { x->regs[offset / 4] &= ~(1u << 31); return 1; }
    assert(!(value & (1u << 12))); /* No automatic CMD12 on counted CMD53. */
    x->regs[offset / 4] &= ~(1u << 31); /* The controller has loaded the command. */
    unsigned command = value & 63;
    uint32_t arg = x->regs[0x1c / 4];
    assert(command == 3 || command == 5 || command == 7 || command == 52 || command == 53);
    ++x->command_count; x->active = command == 53;
    x->regs[0x20 / 4] = 0;
    if (x->cmd_done_after) x->cmd_done_due = x->cmd_done_after;
    else if (!x->no_cmd_done) x->regs[0x38 / 4] |= 4;
    if (command == 5) {
        assert(!(value & (1u << 8))); /* R4 deliberately has no response CRC. */
        x->regs[0x20 / 4] = (2u << 28) | 0x00ff8000u;
        if (arg && ++x->ready_requests > 1) x->regs[0x20 / 4] |= 1u << 31;
    } else {
        assert(value & (1u << 8));
        if (command == 3) x->regs[0x20 / 4] = 0x12340000;
        else if (command == 7) { assert(arg == 0x12340000); x->regs[0x20 / 4] = x->r1_status; }
        else if (command == 52) {
            unsigned fn = (arg >> 28) & 7, addr = (arg >> 9) & 0x1ffff;
            if (arg >> 31) x->card[fn][addr] = (uint8_t)arg;
            x->regs[0x20 / 4] = x->card[fn][addr];
        } else {
            assert(((arg >> 28) & 7) == 1);
            x->bytes = x->regs[0x14 / 4]; x->position = 0; x->write = (arg >> 31) != 0;
            assert(!x->write || x->bytes <= sizeof(x->transmitted));
            if (x->dma) {
                /* The IDMAC is started before the command, on a cleaned write buffer or an invalidated read buffer (the board kernel's set_dat before exe_cmd). */
                assert(x->regs[0x80 / 4] == 0x82u && (x->regs[0] & (1u << 5)) && !(x->regs[0] & (1u << 31)));
                assert(x->regs[0x84 / 4] == (uint32_t)((uintptr_t)dma_list >> 2) && x->regs[0x40 / 4] == 0x200700f8u);
                assert(x->syncs && x->sync[x->syncs - 1].phase == (x->write ? SUNXI_SDIO_DMA_BEFORE : SUNXI_SDIO_DMA_BEFORE_READ) &&
                       x->sync[x->syncs - 1].bytes == x->bytes &&
                       (uint32_t)((uintptr_t)x->sync[x->syncs - 1].buffer >> 2) == dma_list[0].buffer);
            }
        }
        if (x->r5_error && (command == 52 || command == 53)) x->regs[0x20 / 4] |= 1u << 8;
    }
    return 1;
}
/* The module's CIS as the board reads it (runs 1793739986203659373 and later): function 0 and 1 c8a1:0082, function 2
 * c8a1:0182, class 7 on function 1 and 2, and a function-extension enable timeout of 0 on function 1. identity is the
 * device ID, 0 for none (the function inherits function 0's). */
static void cis(unsigned function, unsigned identity)
{
    unsigned address = 0x1000 + function * 0x100;
    for (unsigned i = 0; i < 3; ++i) m.card[0][function * 256 + 9 + i] = (uint8_t)(address >> (8 * i));
    m.card[0][function * 256] = 7;
    uint8_t *p = m.card[0] + address;
    if (identity) {
        *p++ = 0x20; *p++ = 4; *p++ = 0xa1; *p++ = 0xc8; *p++ = (uint8_t)identity; *p++ = (uint8_t)(identity >> 8);
    }
    *p++ = 0; /* NULL tuple. */
    *p++ = 0x80; *p++ = 2; *p++ = 0x67; *p++ = 0x89;
    *p++ = 0x22;
    if (function) {
        *p++ = 42; p[0] = 1; p[12] = 0; p[13] = 2; p[28] = function == 1 ? 0 : 50; p += 42;
    } else {
        *p++ = 4; *p++ = 0; *p++ = 0; *p++ = 2; *p++ = 0x32;
    }
    *p = 0xff;
}
static void reset_model_dma(int dma);
static void reset_model(void) { reset_model_dma(0); }
static void reset_model_dma(int dma)
{
    /* Destroy the entire simulated device between independent cases. */
    memset(&host, 0, sizeof(host)); memset(&card, 0, sizeof(card));
    memset(&m, 0, sizeof(m));
    m.now = 100; m.regs[0x300 / 4] = 0x03050530;
    m.regs[0x5c / 4] = 0x81710000;
    cis(0, 0x0082); cis(1, 0); cis(2, 0x0182);
    m.card[0][0] = 0x43; m.card[0][1] = 3; m.card[0][8] = 2;
    struct sunxi_sdio_config cfg = { .ops = {read_cb, write_cb, barrier_cb, now_cb, module_cb},
        .context = &m, .module_hz = 750000 };
#if SDIO_DMA_MODEL
    if (dma) {
        if (!dma_list) dma_list = low_alloc(SUNXI_SDIO_DMA_DESCRIPTORS * sizeof(*dma_list));
        cfg.dma = dma_list;
        assert(!sunxi_sdio_init(&host, &cfg)); /* DMA needs the cache maintenance */
        cfg.ops.dma_sync = dma_sync_cb; cfg.dma = dma_list + 1;
        assert(!sunxi_sdio_init(&host, &cfg)); /* a list off the 64-byte line */
        cfg.dma = dma_list; m.dma = 1;
    }
#else
    assert(!dma);
#endif
    assert(sunxi_sdio_init(&host, &cfg));
}
static void card_step(void)
{
    if (!m.stream || !m.active || m.write || m.crc) return;
    unsigned block = m.regs[0x10 / 4];
    uint32_t threshold = m.regs[0x100 / 4];
    int gated = (threshold & 1u) && ((threshold >> 16) & 0xfffu) == block;
    for (unsigned i = 0; i < m.stream_words && m.arrived < m.bytes; ++i) {
        unsigned level = (m.arrived - m.position) / 4;
        if (gated && m.arrived % block == 0 && SUNXI_SMHC_FIFO_DEPTH - level < block / 4) break;
        if (level == SUNXI_SMHC_FIFO_DEPTH) { m.regs[0x38 / 4] |= 1u << 7; m.crc = 1; break; }
        m.arrived += 4;
    }
}
/* The IDMAC: the whole transfer in one tick once it is started and the command is out. */
static void idmac_step(void)
{
    if (!m.dma || !m.active || m.position == m.bytes || m.regs[0x80 / 4] != 0x82u || m.no_cmd_done) return;
    if (m.idst_error) { m.regs[0x88 / 4] |= 1u << 2; return; }
    volatile struct sunxi_mmc_dma_descriptor *d = (volatile struct sunxi_mmc_dma_descriptor *)(uintptr_t)
        ((uint64_t)m.regs[0x84 / 4] << 2);
    for (unsigned i = 0;; ++i) {
        assert(d->config & SUNXI_SMHC_DES_OWN && d->config & SUNXI_SMHC_DES_CH);
        assert(!i == !!(d->config & SUNXI_SMHC_DES_FD));
        uint8_t *b = (uint8_t *)(uintptr_t)((uint64_t)d->buffer << 2);
        assert(d->size && d->size <= 4096 && m.position + d->size <= m.bytes);
        for (unsigned k = 0; k < d->size; ++k, ++m.position)
            if (m.write) m.transmitted[m.position] = b[k]; else b[k] = (uint8_t)m.position;
        unsigned last = (d->config & SUNXI_SMHC_DES_LD) != 0;
        assert(last == !(d->config & SUNXI_SMHC_DES_DIC));
        d->config &= ~SUNXI_SMHC_DES_OWN; ++m.descriptors_used;
        if (last) break;
        d = (volatile struct sunxi_mmc_dma_descriptor *)(uintptr_t)((uint64_t)d->next << 2);
    }
    assert(m.position == m.bytes);
    if (!m.hold_data_over) m.regs[0x38 / 4] |= 8;
    if (!m.write) { if (m.late_receive) m.received_late = 1; else m.regs[0x88 / 4] |= 2; }
}
static void tick_host(void)
{
    if (m.received_late) { m.received_late = 0; m.regs[0x88 / 4] |= 2; }
    idmac_step();
    card_step();
    ++m.now; unsigned before = m.words;
    sunxi_sdio_poll(&host);
    assert(m.words - before <= (host.wide ? SUNXI_SDIO_FIFO_BUDGET_WIDE : SUNXI_SDIO_FIFO_BUDGET));
}
static void prepare(void)
{
    assert(sunxi_sdio_prepare(&host, m.now + 100));
    for (unsigned i = 0; i < 20 && host.state == SUNXI_SDIO_PREPARING; ++i) tick_host();
    assert(host.state == SUNXI_SDIO_READY && host.card_hz == 375000);
    assert(m.regs[0x0c / 4] == 0 && m.regs[0x04 / 4] == 1u << 16);
    assert(!(m.regs[0x5c / 4] & (1u << 31)));
}
static void start_card(void)
{
    struct sdio_card_config cfg = { .supported_ocr = 0x00ff8000, .command_timeout = 100,
                                    .ready_poll_interval = 10 };
    assert(sdio_card_init(&card, &host, &cfg)); assert(sdio_card_start(&card, m.now + 5000));
}
static void enumerate(void)
{
    start_card();
    for (unsigned i = 0; i < 2000 && card.state == SDIO_CARD_ENUMERATING; ++i) { ++m.now; sdio_card_poll(&card); }
    assert(card.state == SDIO_CARD_READY && host.state == SUNXI_SDIO_READY);
    assert(card.function_count == 2 && card.rca == 0x1234 && m.ready_requests == 2);
    for (unsigned i = 0; i <= 2; ++i) {
        assert(card.functions[i].manufacturer == 0xc8a1 && card.functions[i].device == (i == 2 ? 0x0182 : 0x0082));
        assert(card.functions[i].max_block_bytes == 512);
    }
    /* Function 1 declares no enable timeout (0): the default of one second applies, as for SDIO 1.00 in Linux
     * (sdio_cis.c:204); function 2 declares 500 ms. */
    assert(card.functions[1].enable_timeout_ms == 1000 && card.functions[2].enable_timeout_ms == 500 && card.skipped_tuples == 3);
}
static void complete_after(struct sunxi_sdio_request *request)
{
    for (unsigned i = 0; i < 90 && host.state != SUNXI_SDIO_DONE && host.state != SUNXI_SDIO_FAULT; ++i) tick_host();
    assert(host.state == SUNXI_SDIO_DONE);
    struct sunxi_sdio_result result;
    assert(sunxi_sdio_take_result(&host, &result));
    assert(!result.error && result.transferred == request->bytes);
}
static void complete(struct sunxi_sdio_request *request)
{
    assert(sunxi_sdio_submit(&host, request, m.now + 100));
    complete_after(request);
}
static void success(void)
{
    reset_model(); prepare(); enumerate();
    struct sunxi_sdio_request request;
    assert(sdio_card_cmd52(&card, 1, 0x40, 1, 1, 0x7a, &request)); complete(&request);
    assert(host.result.response == 0x7a && m.card[1][0x40] == 0x7a);
    uint8_t bytes[1026]; memset(bytes, 0x56, sizeof(bytes));
    assert(aic8800_sdio_encode_identity_read(AIC8800_IDENTITY_CHIP, bytes + 1, 20) == AIC8800_CODEC_OK);
    assert(sdio_card_cmd53(&card, 1, 0x10, 1, 0, 0, bytes + 1, 20, &request));
    assert(request.argument == 0x90002014); complete(&request);
    assert(memcmp(m.transmitted, bytes + 1, 20) == 0);
    assert(sdio_card_cmd53(&card, 1, 0x0f, 0, 0, 0, bytes + 1, 512, &request));
    assert((request.argument & 511) == 0); complete(&request);
    for (unsigned i = 0; i < 512; ++i) assert(bytes[i + 1] == (uint8_t)i);
    assert(bytes[0] == 0x56 && bytes[513] == 0x56);
    assert(sdio_card_cmd53(&card, 1, 0x10, 1, 0, 512, bytes + 1, 1024, &request));
    assert(request.argument == 0x98002002);
    m.irq_level = 1; complete(&request); assert(host.sdio_pending);
    m.allow_irq_ack = 1;
    assert(sunxi_sdio_ack_irq(&host) && host.sdio_pending);
    m.irq_level = 0; assert(sunxi_sdio_ack_irq(&host) && !host.sdio_pending);
    /* The largest radio receive aggregate, 112 blocks, is one counted CMD53. */
    static uint8_t large[512 * 512];
    assert(sdio_card_cmd53(&card, 1, 0x0f, 0, 0, 512, large, 112 * 512, &request));
    assert(request.argument == 0x18001e70 && sunxi_sdio_submit(&host, &request, m.now + 1000));
    for (unsigned i = 0; i < 1000 && host.state != SUNXI_SDIO_DONE && host.state != SUNXI_SDIO_FAULT; ++i) tick_host();
    struct sunxi_sdio_result result;
    assert(host.state == SUNXI_SDIO_DONE && sunxi_sdio_take_result(&host, &result));
    assert(!result.error && result.transferred == 112 * 512 && m.command_count);
    for (unsigned i = 0; i < 112 * 512; ++i) assert(large[i] == (uint8_t)i);
    unsigned before = m.accesses;
    struct sunxi_sdio_request snapshot = request;
    assert(!sdio_card_cmd53(&card, 1, 0x0f, 0, 0, 512, large, sizeof(large), &request));
    assert(!sdio_card_cmd53(&card, 1, 0x1ffff, 0, 1, 0, bytes, 4, &request));
    assert(!sdio_card_cmd53(&card, 1, 0x10, 0, 0, 0, bytes, 3, &request));
    assert(!sdio_card_cmd52(&card, 1, 0x20, 0, 1, 0, &request));
    assert(memcmp(&snapshot, &request, sizeof(request)) == 0 && before == m.accesses);
}
static void retained(void)
{
    assert(host.state == SUNXI_SDIO_FAULT);
    unsigned before = m.accesses;
    struct sunxi_sdio_result result;
    assert(sunxi_sdio_take_result(&host, &result) && result.error);
    sunxi_sdio_poll(&host); assert(!sunxi_sdio_ack_irq(&host));
    uint64_t now; assert(!sunxi_sdio_time(&host, &now));
    assert(m.accesses == before && host.state == SUNXI_SDIO_FAULT);
}
static void faults(void)
{
    reset_model(); m.regs[0x300 / 4] = 0x040000;
    assert(sunxi_sdio_prepare(&host, m.now + 100)); tick_host();
    assert(host.result.error == SUNXI_SDIO_VARIANT_ERROR); retained();
    reset_model(); m.hold_reset = 1;
    assert(sunxi_sdio_prepare(&host, m.now + 3));
    tick_host(); tick_host(); tick_host(); assert(host.result.error == SUNXI_SDIO_TIMEOUT); retained();
    reset_model(); prepare(); --m.now; sunxi_sdio_poll(&host);
    assert(host.result.error == SUNXI_SDIO_CLOCK_ERROR); retained();

    reset_model(); prepare();
    struct sunxi_sdio_request request = { .command = 52 };
    m.r5_error = 1; assert(sunxi_sdio_submit(&host, &request, m.now + 100)); tick_host(); tick_host();
    assert(host.result.error == SUNXI_SDIO_RESPONSE_ERROR); retained();

    reset_model(); prepare();
    uint8_t data[64]; memset(data, 0xa5, sizeof(data));
    request = (struct sunxi_sdio_request){ .command = 53, .argument = 0x10001e40,
                                         .data = data, .bytes = sizeof(data) };
    m.hold_data_over = 1;
    assert(sunxi_sdio_submit(&host, &request, m.now + 8));
    for (unsigned i = 0; i < 8; ++i) tick_host();
    assert(host.result.transferred == 64 && host.result.error == SUNXI_SDIO_TIMEOUT);
    assert(host.request.data == data); retained(); /* FIFO progress alone is not completion. */

    reset_model(); prepare(); m.no_cmd_done = 1;
    assert(sunxi_sdio_submit(&host, &request, m.now + 8));
    for (unsigned i = 0; i < 8; ++i) tick_host();
    assert(host.result.transferred == 64 && (host.result.interrupts & 8));
    assert(host.result.error == SUNXI_SDIO_TIMEOUT); retained();

    /* A controller error bit (RINT bit 9, data timeout) while the read's FIFO is empty: the result keeps the raw
     * interrupt bits and the status register read with them. */
    reset_model(); prepare(); m.stall_fifo = 1; memset(data, 0, sizeof(data));
    request = (struct sunxi_sdio_request){ .command = 53, .argument = 0x10001e40, .data = data, .bytes = sizeof(data) };
    assert(sunxi_sdio_submit(&host, &request, m.now + 100));
    tick_host(); tick_host(); m.regs[0x38 / 4] |= 1u << 9; tick_host();
    assert(host.result.error == SUNXI_SDIO_CONTROLLER_ERROR && (host.result.interrupts & (1u << 9)) &&
           host.result.status == 4u); retained();

    reset_model(); prepare(); m.late_completion = 1;
    request = (struct sunxi_sdio_request){ .command = 52 };
    assert(sunxi_sdio_submit(&host, &request, m.now + 100)); tick_host(); tick_host();
    assert(host.result.error == SUNXI_SDIO_TIMEOUT); retained();

    reset_model(); prepare(); m.card[0][9] = 0; m.card[0][10] = 0; m.card[0][11] = 2;
    start_card();
    for (unsigned i = 0; i < 100 && card.state == SDIO_CARD_ENUMERATING; ++i) { ++m.now; sdio_card_poll(&card); }
    assert(card.state == SDIO_CARD_FAULT && card.functions[0].cis_address == 0x20000);
    assert(host.result.error == SUNXI_SDIO_CARD_ERROR); retained();
}
static void select_and_io_fault(void)
{
    reset_model(); prepare();
    struct sunxi_sdio_request request = { .command = 7, .argument = 0x12340000 };
    m.r1_status = (4u << 9) | (1u << 8) | (1u << 14) | (1u << 3);
    complete(&request); /* Informational and source-unspecified status bits. */
    m.r1_status = 1u << 22; /* ILLEGAL_COMMAND remains an error. */
    assert(sunxi_sdio_submit(&host, &request, m.now + 100)); tick_host(); tick_host();
    assert(host.result.error == SUNXI_SDIO_RESPONSE_ERROR); retained();
    reset_model(); prepare(); m.fail_fifo = 1;
    uint8_t bytes[8]; memset(bytes, 0x5a, sizeof(bytes));
    request = (struct sunxi_sdio_request){ .command = 53, .argument = 0x10001e08,
        .bytes = sizeof(bytes), .data = bytes };
    assert(sunxi_sdio_submit(&host, &request, m.now + 100));
    tick_host(); tick_host(); tick_host();
    assert(host.result.error == SUNXI_SDIO_IO_ERROR && host.result.transferred == 4);
    assert(bytes[0] == 0 && bytes[3] == 3 && bytes[4] == 0x5a);
    assert(host.request.data == bytes); retained();
}
/* Four-bit default speed after the owner's CCCR write; level-sized bursts. */
static void widen(void)
{
    reset_model(); prepare(); enumerate();
    assert(!sunxi_sdio_widen(&host, 7, m.now + 100) && !sunxi_sdio_widen(&host, 33, m.now + 100));
    assert(sunxi_sdio_widen(&host, 8, m.now + 100) && !sunxi_sdio_widen(&host, 8, m.now + 100));
    for (unsigned i = 0; i < 20 && host.state == SUNXI_SDIO_WIDENING; ++i) tick_host();
    assert(host.state == SUNXI_SDIO_READY && host.wide && host.card_hz == 25000000 && !host.deadline);
    assert(m.module_calls == 1 && m.module_divisor == 8 && m.regs[0x0c / 4] == 1);
    /* Old timing mode keeps the tm4 default-speed delays from preparation. */
    assert(m.regs[0x04 / 4] == 1u << 16 && ((m.regs[0x140 / 4] >> 16) & 3) == 3);
    assert(m.regs[0x144 / 4] == 1u << 7 && !(m.regs[0x5c / 4] & 0x80000000u));
    assert(!sunxi_sdio_widen(&host, 8, m.now + 100));
    uint8_t bytes[1024]; struct sunxi_sdio_request request;
    assert(sdio_card_cmd53(&card, 1, 0x0f, 0, 0, 512, bytes, sizeof(bytes), &request));
    m.report_level = 1; unsigned reads = m.status_reads;
    assert(sunxi_sdio_submit(&host, &request, m.now + 100));
    while (host.state == SUNXI_SDIO_QUEUED) tick_host(); /* FIFO reset, then issue. */
    reads = m.status_reads; tick_host(); /* Response plus the whole read: one level-sized 256-word burst. */
    assert(m.words == 256 && m.status_reads - reads == 1);
    complete_after(&request);
    for (unsigned i = 0; i < sizeof(bytes); ++i) assert(bytes[i] == (uint8_t)i);
    /* An uncertain module change is terminal and retains the stopped controller. */
    reset_model(); prepare(); m.fail_module = 1;
    assert(sunxi_sdio_widen(&host, 8, m.now + 100));
    for (unsigned i = 0; i < 4 && host.state == SUNXI_SDIO_WIDENING; ++i) tick_host();
    assert(host.result.error == SUNXI_SDIO_IO_ERROR && !host.wide && host.card_hz == 375000); retained();
    /* A sample delay that no longer matches preparation fails readback. */
    reset_model(); prepare(); m.regs[0x144 / 4] = 0;
    assert(sunxi_sdio_widen(&host, 8, m.now + 100));
    for (unsigned i = 0; i < 20 && host.state == SUNXI_SDIO_WIDENING; ++i) tick_host();
    assert(host.result.error == SUNXI_SDIO_SETUP_ERROR && !host.wide); retained();
}
/* A 12-block read the card sends at 512 words per tick while the owner is away for three ticks: the FIFO fills. With the read
 * threshold at the block size the card waits between blocks and the read completes; the threshold register keeps its
 * other bits and quiesce restores the value found. */
static void fifo_threshold(void)
{
    reset_model(); prepare(); enumerate();
    assert(sunxi_sdio_widen(&host, 8, m.now + 100));
    for (unsigned i = 0; i < 20 && host.state == SUNXI_SDIO_WIDENING; ++i) tick_host();
    assert(host.state == SUNXI_SDIO_READY);
    m.regs[0x100 / 4] = 4u; /* the write threshold enable, as found */
    static uint8_t bytes[12 * 512]; struct sunxi_sdio_request request;
    assert(sdio_card_cmd53(&card, 1, 0x0f, 0, 0, 512, bytes, sizeof(bytes), &request));
    m.stream = 1; m.stream_words = 512;
    const struct sunxi_sdio_counts before = host.counts;
    assert(sunxi_sdio_submit(&host, &request, m.now + 1000));
    for (unsigned i = 0; i < 200 && host.state != SUNXI_SDIO_DONE && host.state != SUNXI_SDIO_FAULT; ++i) {
        /* A poll drains the whole FIFO, so the card fills it only while the owner is away: here for three ticks. */
        if (i == 2) for (unsigned away = 0; away < 3; ++away) { card_step(); ++m.now; }
        tick_host();
    }
    if (host.state != SUNXI_SDIO_DONE)
        printf("fifo threshold: state %d error %d rint %#x moved %zu peak %u\n", (int)host.state, (int)host.result.error,
               host.result.interrupts, host.result.transferred, host.peak_level);
    assert(host.state == SUNXI_SDIO_DONE && !m.crc && host.result.transferred == sizeof(bytes));
    assert(m.regs[0x100 / 4] == ((512u << 16) | 4u | 1u));
    assert(host.peak_level > SUNXI_SMHC_FIFO_DEPTH - 128u && host.peak_level <= SUNXI_SMHC_FIFO_DEPTH);
    assert(host.largest_read_blocks == 12);
    /* The counts: one 12-block read, every word moved once, and each poll with data ended at the word budget, at an
     * empty FIFO or, once, at the read's end. Only a poll that finds the FIFO full moves the whole budget. */
    const struct sunxi_sdio_counts *c = &host.counts;
    assert(c->reads - before.reads == 1 && c->read_blocks - before.read_blocks == 12);
    assert(c->words - before.words == sizeof(bytes) / 4);
    assert(c->polls - before.polls == c->cap_ends - before.cap_ends + c->empty_ends - before.empty_ends + 1);
    struct sunxi_sdio_result result; assert(sunxi_sdio_take_result(&host, &result));
    for (unsigned i = 0; i < sizeof(bytes); ++i) assert(bytes[i] == (uint8_t)i);
    assert(sunxi_sdio_quiesce(&host, m.now + 100));
    for (unsigned i = 0; i < 6 && host.state == SUNXI_SDIO_QUIESCING; ++i) tick_host();
    assert(host.state == SUNXI_SDIO_QUIESCED && m.regs[0x100 / 4] == 4u);
}
/* Controller shutdown: card clock stopped and interrupts masked, each read back. */
static void quiesce(void)
{
    reset_model(); prepare(); enumerate();
    assert(m.regs[0x04 / 4] == 1u << 16);
    assert(!sunxi_sdio_quiesce(&host, m.now) && sunxi_sdio_quiesce(&host, m.now + 100) && !sunxi_sdio_quiesce(&host, m.now + 100));
    struct sunxi_sdio_request request = { .command = 52, .argument = 0 };
    assert(!sunxi_sdio_submit(&host, &request, m.now + 100)); /* No request while shutting down. */
    for (unsigned i = 0; i < 6 && host.state == SUNXI_SDIO_QUIESCING; ++i) tick_host();
    assert(host.state == SUNXI_SDIO_QUIESCED && !host.deadline && host.card_hz == 0);
    assert(m.regs[0x04 / 4] == 0 && m.regs[0x30 / 4] == 0 && m.regs[0x8c / 4] == 0);
    unsigned accesses = m.accesses; tick_host(); assert(m.accesses == accesses); /* Poll does nothing more. */
    assert(!sunxi_sdio_submit(&host, &request, m.now + 100) && !sunxi_sdio_widen(&host, 8, m.now + 100));
    /* A command still loading stops the shutdown from clearing the clock. */
    reset_model(); prepare(); enumerate(); m.regs[0x18 / 4] |= 1u << 31; /* A command still loading. */
    assert(sunxi_sdio_quiesce(&host, m.now + 100));
    for (unsigned i = 0; i < 4; ++i) tick_host();
    assert(host.state == SUNXI_SDIO_QUIESCING && m.regs[0x04 / 4] == 1u << 16);
}
/* Descriptor DMA, as the board kernel moves all SMHC data: no FIFO word passes through the CPU. A block write and the
 * largest radio receive aggregate (112 blocks, 14 descriptors) move through the chain; the buffer is cleaned before the
 * IDMAC starts and a read's buffer is invalidated only after its data is in place. With events, a read that has seen
 * data-over waits for the IDMAC's receive interrupt. Refusals, an IDMAC error and shutdown follow. */
#if SDIO_DMA_MODEL
static void wide_dma(void)
{
    reset_model_dma(1); prepare(); enumerate();
    assert(sunxi_sdio_widen(&host, 8, m.now + 100));
    for (unsigned i = 0; i < 20 && host.state == SUNXI_SDIO_WIDENING; ++i) tick_host();
    assert(host.state == SUNXI_SDIO_READY);
}
static void dma(void)
{
    const size_t large = 112 * 512;
    uint8_t *buffer = low_alloc(large + 64);
    struct sunxi_sdio_request request;
    wide_dma();
    assert(m.regs[0x40 / 4] == 0x200700f8u);
    for (unsigned i = 0; i < 1024; ++i) buffer[i] = (uint8_t)(i * 7u + 3u);
    assert(sdio_card_cmd53(&card, 1, 0x10, 1, 0, 512, buffer, 1024, &request));
    complete(&request);
    for (unsigned i = 0; i < 1024; ++i) assert(m.transmitted[i] == (uint8_t)(i * 7u + 3u));
    assert(m.syncs == 1 && m.sync[0].phase == SUNXI_SDIO_DMA_BEFORE && m.sync[0].buffer == buffer && m.sync[0].bytes == 1024);
    assert(m.descriptors_used == 1 && !m.fifo_accesses && host.result.dma_status == 0);
    memset(buffer, 0x5a, large + 64);
    assert(sdio_card_cmd53(&card, 1, 0x0f, 0, 0, 512, buffer, large, &request));
    unsigned words = (unsigned)host.counts.words;
    complete(&request);
    for (unsigned i = 0; i < large; ++i) assert(buffer[i] == (uint8_t)i);
    assert(buffer[large] == 0x5a && m.descriptors_used == 1 + 14 && !m.fifo_accesses);
    assert(m.syncs == 3 && m.sync[1].phase == SUNXI_SDIO_DMA_BEFORE_READ && m.sync[1].bytes == large &&
           m.sync[2].phase == SUNXI_SDIO_DMA_AFTER && m.sync[2].position == large && m.sync[2].bytes == large);
    assert(host.counts.words - words == large / 4 && !(m.regs[0x88 / 4] & 2)); /* the receive bit acknowledged */
    for (unsigned i = 0; i < 14; ++i) {
        assert(dma_list[i].size == 4096 && dma_list[i].buffer == (uint32_t)(((uintptr_t)buffer + i * 4096u) >> 2));
        assert(dma_list[i].next == (uint32_t)((uintptr_t)&dma_list[i + 1] >> 2));
    }
    assert(!dma_list[14].config && !dma_list[14].next);
    /* A byte-mode read of 20 bytes is one descriptor of 20 bytes. */
    assert(sdio_card_cmd53(&card, 1, 0x0f, 0, 0, 0, buffer, 20, &request));
    complete(&request);
    assert(dma_list[0].size == 20 && buffer[19] == 19 && buffer[20] == 20 % 256);
    /* Refused without access: a buffer off its 64-byte line, and one over the descriptor list. */
    unsigned accesses = m.accesses;
    assert(sdio_card_cmd53(&card, 1, 0x0f, 0, 0, 0, buffer + 4, 20, &request));
    assert(!sunxi_sdio_submit(&host, &request, m.now + 100));
    request.data = (uint8_t *)dma_list; assert(!sunxi_sdio_submit(&host, &request, m.now + 100));
    assert(m.accesses == accesses && host.state == SUNXI_SDIO_READY);

    /* Events: data-over arrives with the receive bit a tick later. The owner sleeps on IDIE's receive interrupt. */
    reset_model_dma(1); assert(sunxi_sdio_bind_events(&host)); prepare(); enumerate();
    assert(sunxi_sdio_widen(&host, 8, m.now + 100));
    uint64_t until;
    for (unsigned i = 0; i < 20 && host.state == SUNXI_SDIO_WIDENING; ++i) tick_host();
    assert(host.state == SUNXI_SDIO_READY);
    m.late_receive = 1;
    assert(sdio_card_cmd53(&card, 1, 0x0f, 0, 0, 512, buffer, 2048, &request));
    assert(sunxi_sdio_submit(&host, &request, m.now + 100));
    while (host.state == SUNXI_SDIO_QUEUED) tick_host();
    assert(host.state == SUNXI_SDIO_ACTIVE && m.regs[0x8c / 4] == 2u);
    assert(!(m.regs[0x30 / 4] & ((1u << 4) | (1u << 5)))); /* no FIFO request interrupts */
    tick_host(); /* the IDMAC moves the data; the poll accounts the response and data-over, not yet the receive bit */
    assert(host.state == SUNXI_SDIO_ACTIVE && (host.result.interrupts & 8) && !host.dma_received);
    assert(sunxi_sdio_event_prepare(&host, &until) == 0 && until == host.deadline);
    m.regs[0x88 / 4] |= 2; m.received_late = 0;
    assert(sunxi_sdio_event_prepare(&host, &until) == 1);
    complete_after(&request);
    for (unsigned i = 0; i < 2048; ++i) assert(buffer[i] == (uint8_t)i);
    assert(!m.regs[0x88 / 4]);

    /* An IDMAC error ends the request with its status. */
    wide_dma(); m.idst_error = 1;
    assert(sdio_card_cmd53(&card, 1, 0x0f, 0, 0, 512, buffer, 1024, &request));
    assert(sunxi_sdio_submit(&host, &request, m.now + 100));
    for (unsigned i = 0; i < 10 && host.state != SUNXI_SDIO_FAULT; ++i) tick_host();
    assert(host.result.error == SUNXI_SDIO_CONTROLLER_ERROR && (host.result.dma_status & 4) && !host.result.transferred);
    retained();

    /* Shutdown resets the IDMAC and turns DMA off, each read back (DMAC's reserved bits read 0x200). */
    wide_dma();
    assert(sunxi_sdio_quiesce(&host, m.now + 100));
    for (unsigned i = 0; i < 6 && host.state == SUNXI_SDIO_QUIESCING; ++i) tick_host();
    assert(host.state == SUNXI_SDIO_QUIESCED && !(m.regs[0x80 / 4] & SUNXI_SMHC_DMAC_DEFINED) && !(m.regs[0] & (1u << 5)));
}
#endif
/* Waiting in place (sunxi_sdio.c fast_clock). At 25 MHz a request without data takes 351 card clocks at most, 14 us,
 * more than a wake, so its response ends it in a later poll. At 200 MHz (1.8 us) the poll that issues it reads RINT until
 * the response and ends it; a data write's DAT0 busy after data-over is waited for in the same poll; and a controller
 * that never answers still stops at the request's deadline. A data transfer never unmasks the response: its owner
 * wakes once, at data-over or an error. */
static void fast(void)
{
    struct sunxi_sdio_request request; struct sunxi_sdio_result result;
    reset_model(); assert(sunxi_sdio_bind_events(&host)); prepare(); enumerate();
    assert(sunxi_sdio_widen(&host, 8, m.now + 100));
    for (unsigned i = 0; i < 20 && host.state == SUNXI_SDIO_WIDENING; ++i) tick_host();
    assert(host.state == SUNXI_SDIO_READY && host.card_hz == 25000000u);
    m.card[1][4] = 0x5a; m.cmd_done_after = 3;
    assert(sdio_card_cmd52(&card, 1, 4, 0, 0, 0, &request) && sunxi_sdio_submit(&host, &request, m.now + 100));
    tick_host(); assert(host.state == SUNXI_SDIO_ACTIVE && (m.regs[0x30 / 4] & 4u));
    for (unsigned i = 0; i < 4 && host.state == SUNXI_SDIO_ACTIVE; ++i) tick_host();
    assert(host.state == SUNXI_SDIO_DONE && sunxi_sdio_take_result(&host, &result) && result.response == 0x5a);

    assert(sunxi_sdio_retime(&host, SUNXI_SDIO_TUNED, 1, 400000000u, m.now + 100));
    for (unsigned i = 0; i < 20 && host.state == SUNXI_SDIO_RETIMING; ++i) tick_host();
    assert(host.state == SUNXI_SDIO_READY && host.card_hz == 200000000u);
    unsigned reads = m.rint_reads;
    assert(sdio_card_cmd52(&card, 1, 4, 0, 0, 0, &request) && sunxi_sdio_submit(&host, &request, m.now + 100));
    tick_host(); /* the response comes at the third RINT read after the command */
    assert(host.state == SUNXI_SDIO_DONE && m.rint_reads - reads >= 3u);
    assert(sunxi_sdio_take_result(&host, &result) && result.response == 0x5a && !result.error);
    m.cmd_done_after = 0;

    /* A write: the response stays masked; data-over ends it, with DAT0 held for three STATUS reads after it. */
    uint8_t bytes[512]; memset(bytes, 0x3c, sizeof(bytes));
    assert(sdio_card_cmd53(&card, 1, 0x10, 1, 0, 512, bytes, sizeof(bytes), &request));
    assert(sunxi_sdio_submit(&host, &request, m.now + 100));
    tick_host();
    assert(host.state == SUNXI_SDIO_ACTIVE && !(m.regs[0x30 / 4] & 4u) && (m.regs[0x30 / 4] & 8u) &&
           (m.regs[0x30 / 4] & SUNXI_SMHC_ERRORS) == SUNXI_SMHC_ERRORS);
    /* The response is latched in RINT, but masked: the owner sleeps on until data-over. */
    uint64_t until; assert((m.regs[0x38 / 4] & 4u) && sunxi_sdio_event_prepare(&host, &until) == 0 &&
                           !(m.regs[0x30 / 4] & 4u));
    for (unsigned i = 0; i < 4 && !(m.regs[0x38 / 4] & 8u); ++i) tick_host();
    /* Data-over is raised, DAT0 still held: the poll that sees data-over waits for its release. */
    assert(host.state == SUNXI_SDIO_ACTIVE && (m.regs[0x38 / 4] & 8u));
    m.busy_reads = 3; tick_host();
    assert(host.state == SUNXI_SDIO_DONE && !m.busy_reads && sunxi_sdio_take_result(&host, &result) &&
           result.transferred == sizeof(bytes) && m.transmitted[511] == 0x3c);

    /* No response and no response timeout: the wait ends at the deadline, the clock read once per 16 RINT reads. */
    m.no_cmd_done = 1; m.clock_step = 1;
    assert(sdio_card_cmd52(&card, 1, 4, 0, 0, 0, &request) && sunxi_sdio_submit(&host, &request, m.now + 20));
    reads = m.rint_reads; tick_host();
    assert(host.state == SUNXI_SDIO_FAULT && host.result.error == SUNXI_SDIO_TIMEOUT);
    assert(m.rint_reads - reads >= 16u * 10u);
    m.no_cmd_done = 0; m.clock_step = 0;
}
static void cis_shape(void)
{
    const uint8_t payloads[][3] = {{0x22, 0, 0}, {0x22, 1, 1}, {0x22, 1, 4}};
    for (unsigned n = 0; n < sizeof(payloads) / sizeof(payloads[0]); ++n) {
        reset_model(); prepare(); memcpy(m.card[0] + 0x1000, payloads[n], 3);
        start_card();
        for (unsigned i = 0; i < 100 && card.state == SDIO_CARD_ENUMERATING; ++i) {
            ++m.now; sdio_card_poll(&card);
        }
        assert(card.state == SDIO_CARD_FAULT && card.function == 0);
        assert(host.result.error == SUNXI_SDIO_CARD_ERROR); retained();
    }
}
static void reinit_refusal(void)
{
    reset_model(); prepare(); start_card();
    ++m.now; sdio_card_poll(&card);
    assert(card.pending && host.state == SUNXI_SDIO_QUEUED);
    tick_host(); assert(host.state == SUNXI_SDIO_ACTIVE);
    struct sunxi_sdio_config hc = host.config;
    struct sdio_card_config cc = card.config;
    for (unsigned fault = 0; fault < 2; ++fault) {
        struct sunxi_sdio hs = host;
        struct sdio_card cs = card;
        struct model ms = m;
        assert(!sunxi_sdio_init(&host, &hc));
        assert(!sdio_card_init(&card, &host, &cc));
        assert(memcmp(&hs, &host, sizeof(host)) == 0);
        assert(memcmp(&cs, &card, sizeof(card)) == 0);
        assert(memcmp(&ms, &m, sizeof(m)) == 0);
        if (!fault) {
            sunxi_sdio_stop(&host, SUNXI_SDIO_IO_ERROR);
            ++m.now; sdio_card_poll(&card);
            assert(host.state == SUNXI_SDIO_FAULT && card.state == SDIO_CARD_FAULT);
        }
    }
}
int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "reinit") == 0) {
        reinit_refusal(); puts("SDIO model: active and fault reinitialization refused without mutation or I/O");
    } else if (argc == 2 && strcmp(argv[1], "select-io") == 0) {
        select_and_io_fault(); puts("SDIO model: CMD7 status and partial FIFO I/O failure passed");
    } else if (argc == 2 && strcmp(argv[1], "quiesce") == 0) {
        quiesce(); puts("SDIO model: controller shutdown passed");
    } else if (argc == 2 && strcmp(argv[1], "widen") == 0) {
        widen(); puts("SDIO model: four-bit widening, level-sized bursts and module failure passed");
#if SDIO_DMA_MODEL
    } else if (argc == 2 && strcmp(argv[1], "dma") == 0) {
        dma(); puts("SDIO model: descriptor DMA transfers, cache phases, receive-interrupt wait, refusals, IDMAC error and shutdown passed");
#endif
    } else if (argc == 2 && strcmp(argv[1], "fast") == 0) {
        fast(); puts("SDIO model: in-place waits at a fast clock, one wake per data transfer and the deadline bound passed");
    } else if (argc == 2 && strcmp(argv[1], "cis-shape") == 0) {
        cis_shape(); puts("SDIO model: malformed function-extension tuple shapes rejected");
    } else {
        assert(argc == 1);
        success(); faults(); select_and_io_fault(); cis_shape(); reinit_refusal(); widen(); fifo_threshold(); quiesce(); fast();
#if SDIO_DMA_MODEL
        dma();
#endif
        puts("SDIO model: enumeration, identity transfer, byte/block PIO and DMA, IRQ ownership, four-bit widening, in-place waits and retained faults passed");
    }
    return 0;
}
