#ifndef SUNSTONE_SUNXI_SDIO_H
#define SUNSTONE_SUNXI_SDIO_H
#include <stddef.h>
#include <stdint.h>
#include "sunxi_smhc.h"

/* The largest CMD53: 511 counted blocks of 512 bytes, as the pinned Linux SDIO
 * helper issues it when the host request limits allow. */
#define SUNXI_SDIO_MAX_BYTES (511u * 512u)
#define SUNXI_SDIO_FIFO_BUDGET 16u
/* Four bits: a poll drains what the FIFO holds, up to its depth (1,024 words, SUNXI_SMHC_FIFO_DEPTH), sizing each
 * burst from one FIFO-level sample. A smaller per-poll budget protected nothing: owners repeat polls without yielding
 * while they advance, so it bounded no core time and only added a poll's overhead per 512 bytes. The owner's pass
 * budget bounds how long it holds its core, and the radio owner runs on core 0, outside the real-time bar. */
#define SUNXI_SDIO_FIFO_BUDGET_WIDE 1024u
/* Descriptor DMA (IDMAC): the largest CMD53 in 4 KiB descriptors, plus the zeroed slot the last one points at. */
#define SUNXI_SDIO_DMA_DESCRIPTORS ((SUNXI_SDIO_MAX_BYTES + SUNXI_SMHC_DMA_SEGMENT - 1u) / SUNXI_SMHC_DMA_SEGMENT + 1u)
#define SUNXI_SDIO_DMA_BEFORE 0u /* dma_sync: clean the buffer to the point of coherency before the transfer. */
#define SUNXI_SDIO_DMA_AFTER 1u  /* dma_sync: invalidate it after a read. */

enum sunxi_sdio_state { SUNXI_SDIO_UNPREPARED, SUNXI_SDIO_PREPARING,
    SUNXI_SDIO_READY, SUNXI_SDIO_QUEUED, SUNXI_SDIO_ACTIVE,
    SUNXI_SDIO_DONE, SUNXI_SDIO_FAULT, SUNXI_SDIO_WIDENING,
    SUNXI_SDIO_QUIESCING, SUNXI_SDIO_QUIESCED };
enum sunxi_sdio_error { SUNXI_SDIO_NO_ERROR, SUNXI_SDIO_IO_ERROR,
    SUNXI_SDIO_TIMEOUT, SUNXI_SDIO_CLOCK_ERROR, SUNXI_SDIO_VARIANT_ERROR,
    SUNXI_SDIO_SETUP_ERROR, SUNXI_SDIO_CONTROLLER_ERROR,
    SUNXI_SDIO_RESPONSE_ERROR, SUNXI_SDIO_CARD_ERROR };
struct sunxi_sdio_ops {
    /* Offsets are relative to an exclusively owned, accessible SDC1 aperture.
     * Callbacks return 1 on success, 0 on failure. Writes may have taken effect
     * before failure. Callbacks must be bounded and must not reenter the core.
     */
    int (*read32)(void *, uint32_t offset, uint32_t *);
    int (*write32)(void *, uint32_t offset, uint32_t);
    int (*barrier)(void *);
    int (*now)(void *, uint64_t *);
    /* Optional; required only by sunxi_sdio_widen. Select the PERI0 400 MHz
     * parent and this linear module divisor while the card clock is stopped. */
    int (*module)(void *, unsigned divisor);
    /* Optional; required with config.dma. Cache maintenance of an identity-mapped CMD53 buffer, 64-byte aligned, over
     * its length rounded up to 64 bytes: SUNXI_SDIO_DMA_BEFORE cleans it, SUNXI_SDIO_DMA_AFTER invalidates it. */
    int (*dma_sync)(void *, uint8_t *buffer, size_t bytes, unsigned phase);
};
struct sunxi_sdio_config {
    struct sunxi_sdio_ops ops;
    void *context;
    /* The platform must establish and retain this measured/admitted module
     * rate, clocks/gates, reset release, PG/PM pin ownership, voltage and radio
     * power settling before prepare. 0 < module_hz <= 800000; SDR output /2.
     * No CCU, pin, regulator, eMMC reset, or DMA ownership is acquired here.
     */
    uint32_t module_hz;
    /* NULL: CMD53 data moves through the CPU FIFO (programmed I/O). Otherwise every CMD53 uses the controller's
     * descriptor DMA, as the board kernel moves all SMHC data (sunxi-mmc.c sunxi_mmc_set_dat): SUNXI_SDIO_DMA_DESCRIPTORS
     * entries of identity-mapped, non-cacheable memory, 64-byte aligned, below 16 GiB, that only this core writes. */
    volatile struct sunxi_mmc_dma_descriptor *dma;
};
struct sunxi_sdio_request {
    uint32_t argument;
    uint8_t command; /* Only CMD3, CMD5, CMD7, CMD52, CMD53. */
    uint16_t block_bytes; /* CMD53 block mode only; 4..512, multiple of 4. */
    /* CMD53: borrowed exclusively through completion/fault. With DMA it is 64-byte aligned and below 16 GiB, and the
     * caller owns its length rounded up to 64 bytes, which the cache maintenance covers. */
    uint8_t *data;
    size_t bytes; /* 4..SUNXI_SDIO_MAX_BYTES, whole words; programmed-I/O buffers may be unaligned. */
};
struct sunxi_sdio_result {
    enum sunxi_sdio_error error;
    uint32_t response, interrupts, status;
    size_t transferred;
    uint32_t dma_status; /* With DMA: the IDMAC status (IDST) last read for this request. */
};
struct sunxi_sdio {
    struct sunxi_sdio_config config;
    struct sunxi_sdio_request request;
    struct sunxi_sdio_result result;
    enum sunxi_sdio_state state;
    uint64_t last_now, deadline;
    uint64_t submitted; /* The clock's last reading when the current request was accepted (sunxi_sdio_submit). */
    uint64_t progress; /* Owner-only count of polls that changed state or moved FIFO words. */
    uint32_t version, card_hz;
    uint8_t step, response_seen, sdio_pending, entered, initialized, wide, divisor;
    uint8_t high_speed; /* sunxi_sdio_high_speed has run: new timing mode at the high-speed card clock */
    uint8_t dma_received; /* The current DMA read's last descriptor has closed (IDST receive interrupt seen). */
    uint8_t events,event_live;
    /* The card-read threshold register (THLD) as found, restored by quiesce once a read has set it. */
    uint32_t thld_found;
    uint8_t thld_set;
    /* The fullest FIFO any STATUS read saw, in words, and the longest read issued, in 512-byte blocks rounded up. */
    uint16_t peak_level, largest_read_blocks;
    /* Owner-only running counts for measuring the data path, in ops.now units where they are times. copy: CPU time
     * spent moving data: the FIFO loops (status samples and word moves), or with DMA the cache maintenance; words: words
     * moved, by the CPU or by the DMA; polls: polls that had data left to move;
     * cap_ends and empty_ends: of those, the polls that stopped at the per-poll word budget and at an empty (read) or
     * full (write) FIFO; the rest finished their data. reads and read_blocks: CMD53 reads issued and their blocks. */
    struct sunxi_sdio_counts { uint64_t copy, words, polls, cap_ends, empty_ends, reads, read_blocks; } counts;
};

/* Single serialized owner; no API is safe for concurrent task/ISR use.
 * Context and callback-owned storage must outlive the core and must not overlap
 * it or request buffers. Pure initialization copies config and rejects overlap
 * before writing host state. Storage must be zero-initialized before its first
 * use. Successful init sets a permanent guard; every later init is refused.
 * No disposal API exists. Never clear or reuse storage while a request, fault,
 * callback context, or hardware access remains owned. */
int sunxi_sdio_init(struct sunxi_sdio *, const struct sunxi_sdio_config *);
/* Pure binding before prepare. The platform has already configured a level
 * interrupt and retains its handler, owner and GIC state through shutdown.
 * The ISR masks that SPI and notifies the owner; it never calls this core. */
int sunxi_sdio_bind_events(struct sunxi_sdio *);
/* Owner-only preparation for sleep after draining software progress. Programs
 * only currently useful controller sources, then samples them again. Returns
 * 1 for work already ready, 0 for an event/deadline wait, -1 on retained fault.
 * *until is the core's absolute timeout, or a 50 us observation for controller
 * reset, clock update and DAT0 busy conditions that have no completion IRQ.
 * Caller arms the GIC only after this check and preserves a raced ISR hint. */
int sunxi_sdio_event_prepare(struct sunxi_sdio *, uint64_t *until);
/* Pure admission; absolute deadlines use ops.now units. No automatic retries. */
int sunxi_sdio_prepare(struct sunxi_sdio *, uint64_t deadline);
int sunxi_sdio_submit(struct sunxi_sdio *, const struct sunxi_sdio_request *, uint64_t deadline);
/* READY only, once, after the owner has set the card's CCCR bus width to four
 * bits. Poll stops the card clock, has ops.module select PERI0 400 MHz divided
 * by 8..32, sets four-bit width, then restarts the clock: card clock is
 * 400 MHz / (2 x divisor), at most 25 MHz. The controller stays in the old
 * timing mode with the drive/sample delays from prepare, which the pinned tm4
 * table also gives for 25 MHz default speed. READY follows readback of clock,
 * width, delays and timing mode. Failure is terminal like any request;
 * the card keeps its four-bit setting and no automatic one-bit fallback exists. */
int sunxi_sdio_widen(struct sunxi_sdio *, unsigned divisor, uint64_t deadline);
/* READY, four-bit, once, after the owner has set the card's CCCR high-speed enable (EHS, address 0x13 bit 1). Poll
 * stops the card clock as widening does, has ops.module select PERI0 400 MHz divided by 4..7, and restarts the clock
 * in the new timing mode with data and command sample phase 1 (NTSR bits 31, 9:8 and 5:4 as 0x80000110) and both outputs at 180 degrees:
 * the vendor's 52 MHz row (sunxi-mmc-v5p3x.c mmc_clk_52M), as the microSD core runs high speed (docs/sd-card.md).
 * The card clock is 400 MHz / (2 x divisor), at most 50 MHz, the SDIO high-speed limit. READY follows readback. */
int sunxi_sdio_high_speed(struct sunxi_sdio *, unsigned divisor, uint64_t deadline);
/* One bounded step. Pending controller conditions return immediately. */
void sunxi_sdio_poll(struct sunxi_sdio *);
/* DONE becomes READY. FAULT is copied but remains terminal with request retained.
 * Output must not overlap host or borrowed request data. */
int sunxi_sdio_take_result(struct sunxi_sdio *, struct sunxi_sdio_result *);
/* Polling preserves the SDIO raw interrupt bit. The sole owner acknowledges it
 * in READY immediately before reading the function's interrupt cause, so a
 * cause raised after that read stays latched; a bit set again by the readback
 * remains pending. This is not a GIC interrupt binding. */
int sunxi_sdio_ack_irq(struct sunxi_sdio *);
/* Shared monotonic observation for the card worker; no backend calls in FAULT. */
int sunxi_sdio_time(struct sunxi_sdio *, uint64_t *);
/* Stop admission without further hardware access. Retain the active request,
 * partial read bytes and first error. External recovery owns eventual disposal. */
void sunxi_sdio_stop(struct sunxi_sdio *, enum sunxi_sdio_error);
/* Shutdown of an idle controller. Only in READY, with no command pending and the
 * card not busy: polls stop the card clock (CLKCR zero and its update command,
 * read back), clear the interrupt mask and DMA interrupt enable (read back), and
 * end in QUIESCED, where poll does nothing and no request is accepted. The module
 * and bus clocks, reset and pins belong to the platform. A refused or failed
 * step is an ordinary retained fault. */
int sunxi_sdio_quiesce(struct sunxi_sdio *, uint64_t deadline);
#endif
