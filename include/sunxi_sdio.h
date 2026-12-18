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
#define SUNXI_SDIO_DMA_BEFORE 0u /* dma_sync: clean the buffer to the point of coherency before a write. */
#define SUNXI_SDIO_DMA_AFTER 1u  /* dma_sync: invalidate it after a read. */
/* dma_sync before a read: invalidate the buffer. The device overwrites it, so a dirty line is stale and writing it back
 * costs memory bandwidth for nothing; invalidating also stops a later eviction from overwriting the device's data. The
 * buffer's lines belong to it alone, and the CPU holds nothing in them it still needs. */
#define SUNXI_SDIO_DMA_BEFORE_READ 2u

enum sunxi_sdio_state { SUNXI_SDIO_UNPREPARED, SUNXI_SDIO_PREPARING,
    SUNXI_SDIO_READY, SUNXI_SDIO_QUEUED, SUNXI_SDIO_ACTIVE,
    SUNXI_SDIO_DONE, SUNXI_SDIO_FAULT, SUNXI_SDIO_WIDENING,
    SUNXI_SDIO_QUIESCING, SUNXI_SDIO_QUIESCED, SUNXI_SDIO_RETIMING };
/* The bus timing after widening (sunxi_sdio_retime). DEFAULT_SPEED: the old timing mode (NTSR bit 31 clear) with the
 * delays from prepare, as widening leaves it. HIGH_SPEED: the new timing mode with data and command sample phase 1
 * (NTSR 0x80000110), the vendor's 52 MHz row (sunxi-mmc-v5p3x.c mmc_clk_52M), as the microSD core runs high speed.
 * TUNED: SDR104, as the microSD core runs it (docs/sd-card.md section 4): reads and commands in the old timing mode
 * with phases 0 and the sample delay that tuning chose (SAMP_DL 0x80 | delay); each CMD53 write in the new timing
 * mode with phases 0 and SAMP_DL 0x80, restored when the write ends, because the old mode does not see the card's CRC
 * status token at 100 and 150 MHz on the microSD. Every timing keeps both outputs at 180 degrees. */
enum sunxi_sdio_timing { SUNXI_SDIO_DEFAULT_SPEED, SUNXI_SDIO_HIGH_SPEED, SUNXI_SDIO_TUNED };
enum sunxi_sdio_error { SUNXI_SDIO_NO_ERROR, SUNXI_SDIO_IO_ERROR,
    SUNXI_SDIO_TIMEOUT, SUNXI_SDIO_CLOCK_ERROR, SUNXI_SDIO_VARIANT_ERROR,
    SUNXI_SDIO_SETUP_ERROR, SUNXI_SDIO_CONTROLLER_ERROR,
    SUNXI_SDIO_RESPONSE_ERROR, SUNXI_SDIO_CARD_ERROR };
/* Exact reason sunxi_sdio_event_prepare() returned -1 (0 when the last call succeeded). */
enum sunxi_sdio_prepare_fail { SUNXI_SDIO_PREPARE_OK, SUNXI_SDIO_PREPARE_ARGS,
    SUNXI_SDIO_PREPARE_NO_EVENTS, SUNXI_SDIO_PREPARE_ENTERED, SUNXI_SDIO_PREPARE_FAULT,
    SUNXI_SDIO_PREPARE_TIME, SUNXI_SDIO_PREPARE_DEADLINE, SUNXI_SDIO_PREPARE_MMIO,
    SUNXI_SDIO_PREPARE_OVERFLOW };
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
     * its length rounded up to 64 bytes: SUNXI_SDIO_DMA_BEFORE cleans it for a write, SUNXI_SDIO_DMA_BEFORE_READ and SUNXI_SDIO_DMA_AFTER invalidate it for a read. */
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
    /* Move this CMD53's data through the FIFO by the CPU even when the controller is configured for DMA. Only such a
     * request may address function 0, whose common area the platform's bus checks read and write. */
    uint8_t pio;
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
    /* Raised at the entry of every controller call (sunxi_sdio_poll, sunxi_sdio_ack_irq, sunxi_sdio_event_prepare), so
     * that a platform can tell the accesses of one call from those of the next. */
    uint32_t calls;
    /* sunxi_sdio_trial: while set, a request that ends in a controller or response error, or is still open
     * SUNXI_SDIO_TRIAL_US after it was accepted, ends in DONE with the error in its result instead of a fault, and
     * dirty is set: the controller may be mid-transfer, and only sunxi_sdio_retime, which begins with a controller
     * reset, is accepted until it has run. */
    uint8_t trial, dirty;
    /* The timing in effect (enum sunxi_sdio_timing), and for TUNED the sample delay tuning chose. */
    uint8_t timing, sample_delay;
    /* The last tuning sweep: tune_map bit d set when all SUNXI_SDIO_TUNE_REPEATS tuning blocks read at sample delay d
     * matched; tune_start and tune_width, the first longest run of passing delays. */
    uint64_t tune_map;
    uint8_t tune_start, tune_width;
    /* Progress of a retime or sweep: the module change it still owes, whether it is sweeping, the delay and repeat
     * under test, the time the current CMD19 was issued, and the pending timing, module divisor and module rate. */
    uint8_t module_change, tuning, tune_delay, tune_repeat, next_timing;
    uint32_t next_module_hz;
    uint64_t attempt_at;
    uint8_t dma_received; /* The current DMA read's last descriptor has closed (IDST receive interrupt seen). */
    uint8_t events,event_live,prepare_fail;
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
/* READY or dirty, four-bit. Change the bus timing, as the board kernel's tuning recovers its controller
 * (sunxi_mmc_clk_gating_reset, then sunxi_mmc_oclk_en): poll resets the controller (GCTRL soft, FIFO and DMA reset)
 * without waiting for a command or the card, restores the controller set prepare made, stops the card clock, has
 * ops.module change the module clock when divisor is nonzero (the platform chooses the parent; module_hz is the
 * rate it gives), writes the timing registers, and restarts the clock in four-bit mode, every clock update with DAT0
 * masked. The card clock is module_hz / 2: at most 25 MHz for DEFAULT_SPEED, 50 MHz for HIGH_SPEED and 208 MHz for
 * TUNED. TUNED starts at sample delay 0 until sunxi_sdio_tune. READY follows readback; dirty is cleared. The owner
 * sets the card's CCCR bus speed itself: before a faster timing, after a slower one. */
int sunxi_sdio_retime(struct sunxi_sdio *, unsigned timing, unsigned divisor, uint32_t module_hz, uint64_t deadline);
/* READY in TUNED. The board kernel's sweep (sunxi_mmc_execute_tuning): for each sample delay 0..63, the retime
 * reset and restore at that delay, then CMD19 until SUNXI_SDIO_TUNE_REPEATS tuning blocks (the SD specification's
 * 64-byte four-bit pattern) read back equal, through the FIFO; a controller error, a mismatch or a CMD19 open for
 * SUNXI_SDIO_TUNE_ATTEMPT_US fails the delay. Then the first longest run of passing delays gives tune_start and
 * tune_width; with a run of at least SUNXI_SDIO_TUNE_WINDOW delays the sample delay becomes its middle, otherwise 0.
 * A last reset and restore at that delay ends in READY. The owner judges tune_width. */
#define SUNXI_SDIO_TUNE_REPEATS 20u  /* MMC_TUNING_RETRY_TIMES */
#define SUNXI_SDIO_TUNE_WINDOW 12u   /* sample_win_th */
#define SUNXI_SDIO_TUNE_ATTEMPT_US 10000u
int sunxi_sdio_tune(struct sunxi_sdio *, uint64_t deadline);
/* READY only: start (1) or end (0) the trial described at sunxi_sdio.trial. Ending requires a clean controller. */
#define SUNXI_SDIO_TRIAL_US 10000u
int sunxi_sdio_trial(struct sunxi_sdio *, unsigned on);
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
