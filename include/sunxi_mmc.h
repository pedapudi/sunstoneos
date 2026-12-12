#ifndef SUNSTONE_SUNXI_MMC_H
#define SUNSTONE_SUNXI_MMC_H
#include <stddef.h>
#include <stdint.h>
#include "sunxi_smhc.h" /* struct sunxi_mmc_dma_descriptor */

#define SUNXI_MMC_BLOCK_BYTES 512u
/* SMHC_BCNT is 32 bits (A733 User Manual 11.3.8). Its byte count
 * constrains 512-byte transfers before the 32-bit SD CMD23 count does
 * (SD Physical Layer Simplified Specification 9.10, section 4.15). */
#define SUNXI_MMC_COMMAND_BLOCKS (UINT32_MAX / SUNXI_MMC_BLOCK_BYTES)
#define SUNXI_MMC_DMA_SEGMENT SUNXI_SMHC_DMA_SEGMENT
#define SUNXI_MMC_DMA_SLOTS(bytes) (((uint64_t)(bytes) + SUNXI_MMC_DMA_SEGMENT - 1) / SUNXI_MMC_DMA_SEGMENT + 1)

/* The last data descriptor points to a dedicated zero descriptor. */
static inline uint32_t sunxi_mmc_dma_blocks(size_t slots)
{
    if (slots < 2) return 0;
    size_t segments = slots - 1;
    if (segments >= SUNXI_MMC_DMA_SLOTS(UINT32_MAX) - 1)
        return SUNXI_MMC_COMMAND_BLOCKS;
    return (uint32_t)(segments * (SUNXI_MMC_DMA_SEGMENT / SUNXI_MMC_BLOCK_BYTES));
}

/* A block-granular write uses one descriptor per card block. */
static inline uint32_t sunxi_mmc_dma_write_blocks(size_t slots, uint16_t write_dma_segment)
{
    if (!write_dma_segment) return sunxi_mmc_dma_blocks(slots);
    if (write_dma_segment != SUNXI_MMC_BLOCK_BYTES || slots < 2) return 0;
    return slots - 1 > SUNXI_MMC_COMMAND_BLOCKS ? SUNXI_MMC_COMMAND_BLOCKS : (uint32_t)(slots - 1);
}

/* A configuration owns the whole chain area, including the zero descriptor. */
static inline int sunxi_mmc_dma_span(uintptr_t address, size_t slots)
{
    const uint64_t end = UINTPTR_MAX < (UINT64_C(1) << 34) ? UINTPTR_MAX : (UINT64_C(1) << 34);
    return slots >= 2 && address && !(address & 63u) && address < end &&
        slots <= (end - address) / sizeof(struct sunxi_mmc_dma_descriptor);
}
#define SUNXI_MMC_DMA_BEFORE 0u /* dma_sync: clean the buffer before the transfer. */
#define SUNXI_MMC_DMA_AFTER 1u  /* dma_sync: invalidate it after the transfer. */
/* SD Physical Layer Simplified Specification 9.10 sections 4.2.3, 4.6.2.1
 * and 4.6.2.2. The write constant is the largest SDXC busy gap. */
#define SUNXI_SD_INIT_US 1000000u
#define SUNXI_SD_INIT_POLL_US 1000u
#define SUNXI_SD_READ_ACCESS_US 100000u
#define SUNXI_SD_WRITE_BUSY_US 500000u
#define SUNXI_SD_BLOCK_OVERHEAD_CLOCKS 18u /* Start, CRC16 and end on each DAT line. */
/* FIFO words moved by one bounded poll: one 512-byte block. */
#define SUNXI_MMC_FIFO_WORDS 128u
/* Explicit physical slot selection; SDC1 belongs to the radio driver. */
enum sunxi_mmc_kind { SUNXI_MMC_SD = 1, SUNXI_MMC_EMMC = 2 };
enum sunxi_mmc_sd_profile { SUNXI_MMC_SD_LEGACY=0, SUNXI_MMC_SD_DEFAULT4=1,
    SUNXI_MMC_SD_HIGH_SPEED4=2, SUNXI_MMC_SD_UHS_SDR104=3 };
/* Outcome of the UHS-I profile (card.uhs_outcome). Every value other than
 * SDR104 leaves a working high-speed card: 3.3 V when the switch never began,
 * SDR25 at 1.8 V after it completed. */
enum sunxi_mmc_uhs_outcome { SUNXI_MMC_UHS_NONE, SUNXI_MMC_UHS_SDR104,
    SUNXI_MMC_UHS_HOST, SUNXI_MMC_UHS_DECLINED, SUNXI_MMC_UHS_NO_SDR104,
    SUNXI_MMC_UHS_NO_WINDOW,
    SUNXI_MMC_UHS_LIMITED,     /* A ceiling below SDR104 (sunxi_mmc_set_ceiling, sunxi_mmc_sdr25_only): the faster modes were never tried */
    SUNXI_MMC_UHS_SDR50 };     /* SDR50 at 100 MHz with a tuning window: the card lacks SDR104 or its sweep found no window */
/* Why the mode changed from the one in force (card.mode_log). */
enum sunxi_mmc_mode_reason { SUNXI_MMC_MODE_NONE, SUNXI_MMC_MODE_NO_WINDOW, SUNXI_MMC_MODE_CARD_LACKS, SUNXI_MMC_MODE_CEILING,
    SUNXI_MMC_MODE_ERRORS, SUNXI_MMC_MODE_RETUNE_FAILED, SUNXI_MMC_MODE_RETUNE };
/* from and to are card.timing values. A step taken after a failed request keeps what the core saw at the fault: its error code (sunxi_mmc_error), the protocol step
 * it was in and the low 16 bits of the controller's raw interrupt status, so a session that steps down and completes still says why. Zero for a step with no fault. */
struct sunxi_mmc_mode_event { uint8_t from, to, reason, signal_1v8, error, protocol; uint16_t interrupts; uint16_t blocks; uint8_t descriptor, idst, piece; /* where a write fault stopped: 512-byte blocks the card side had taken (SMHC_TBC0), the descriptor reached, the IDMAC error bits (4 bits, sd_note.h) and the piece's size class (0: 1 sector, 1: 2 to 32, 2: 33 to 255, 3: 256) */ };
#define SUNXI_MMC_MODE_LOG 6u
/* The sample phase (SMHC_NTSR data and command phase fields, 0: 90 degrees, 1: 180 degrees) of the new timing mode that a tuned card's data write runs in; the tuned old mode
 * and the read sweep's delay return afterwards. 0 is the board kernel's v5p3x row for 104 and 208 MHz. */
#define SUNXI_MMC_WRITE_NTSR_PHASE 0u
/* sd_signal operations and QUERY capability bits. */
#define SUNXI_MMC_SIGNAL_QUERY 0u
#define SUNXI_MMC_SIGNAL_SET 1u
#define SUNXI_MMC_SIGNAL_POLL 2u
#define SUNXI_MMC_SIGNAL_1V8 1u  /* Bank switch to 1.8 V is admitted. */
#define SUNXI_MMC_SIGNAL_300M 2u /* A stable 300 MHz module parent exists. */
#define SUNXI_MMC_SIGNAL_SDR104_200 4u /* Platform admits 400 MHz module with SDR104 at 1.8 V. */
#define SUNXI_MMC_SIGNAL_CAPS (SUNXI_MMC_SIGNAL_1V8 | SUNXI_MMC_SIGNAL_300M | SUNXI_MMC_SIGNAL_SDR104_200)
/* sd_module divisor flag: divide the 300 MHz parent instead of 400 MHz. */
#define SUNXI_MMC_MODULE_300M 0x100u
#define SUNXI_MMC_DIVISOR_SDR104_200 1u /* PERI0_400M / 1, then a fixed divide by two for the card. */
/* sd_module divisor 0x200 (UHS-I profile): the identification clock again, the 24 MHz oscillator divided by 30, for a restart. */
#define SUNXI_MMC_MODULE_IDENT 0x200u
#define SUNXI_MMC_TUNING_REPEATS 20u
#define SUNXI_MMC_TUNING_COMMAND_US 10000u
#define SUNXI_MMC_TUNING_RESET_TRIES 13u /* Initial reset and twelve retries. */
#define SUNXI_MMC_TUNING_DELAYS 64u /* SAMP_DL_SW steps, manual 11.3.8.37. */
enum sunxi_mmc_state { SUNXI_MMC_COLD, SUNXI_MMC_IDENTIFY,
    SUNXI_MMC_READY, SUNXI_MMC_READING, SUNXI_MMC_DONE, SUNXI_MMC_FAULT,
    SUNXI_MMC_WRITING };
enum sunxi_mmc_error { SUNXI_MMC_OK, SUNXI_MMC_IO, SUNXI_MMC_TIME,
    SUNXI_MMC_TIMEOUT, SUNXI_MMC_ADMISSION, SUNXI_MMC_VARIANT,
    SUNXI_MMC_CONTROLLER, SUNXI_MMC_CARD, SUNXI_MMC_UNSUPPORTED,
    /* The CMD11 sequence failed after the card accepted it. The SD physical
     * layer requires a card power cycle; this board can only remove power
     * from the whole board. */
    SUNXI_MMC_SIGNAL };
struct sunxi_mmc_ops {
    /* Every callback is bounded, serialized and non-reentrant. Return exactly
     * 1 for success. Failed writes may have taken effect. Offsets are relative
     * to SDC0 (SD) or SDC2/SDC3 (eMMC), selected by the platform binding.
     */
    int (*read32)(void *, uint32_t, uint32_t *);
    int (*write32)(void *, uint32_t, uint32_t);
    int (*barrier)(void *);
    int (*now_us)(void *, uint64_t *);
    /* Admit native 1-bit legacy mode with cold card authority, or the first
     * read-only SD CMD0 initialization policy documented in storage-read-application.
     * The latter requires native 3.3 V signaling and no failed native SD lifetime.
     * Both require exclusive controller/card ownership, reviewed recovery, settled rails and pins, accessible reset
     * release and measured module rate. The command queue must be disabled and drained. No outstanding DMA or
     * command may exist. Remaining controller controls must have known reset
     * defaults, including disabled encryption and extended-command modes.
     * SD presence must come from its board card-detect pin. eMMC presence and
     * population require independent evidence; a timeout is not absence.
     * Retain every lease, including after errors. token is caller-owned opaque
     * storage; callbacks must authenticate the configured owner and aperture.
     */
    int (*admit)(void *, uintptr_t token, enum sunxi_mmc_kind, uint32_t module_hz);
    /* Revalidate retained ownership and physical presence before every poll.
     * This must not access an inaccessible/unpowered controller. A failure
     * freezes the core and retains ownership; it does not release any lease.
     */
    int (*retained)(void *, uintptr_t token);
    /* SD-only negotiated profile: called with card output stopped and UPDATE
     * completed. Provider owns stable PERI0_400M and changes only the selected
     * module to 400MHz/divisor (N=1), preserving other writers. The UHS-I
     * profile may also pass divisor 2, or 1 for an admitted 200 MHz card
     * clock. SUNXI_MMC_MODULE_300M|1 selects the 300 MHz parent. Exactly 1
     * completes the change. Uncertain hardware state is terminal. */
    int (*sd_module)(void *,uintptr_t token,unsigned divisor);
    /* Move 1..SUNXI_MMC_FIFO_WORDS words through the FIFO register in order.
     * The core sizes each burst from one STATUS sample: reads take at most the
     * reported fill level, writes at most the free space. Admission happens
     * once per burst. A failed write burst may have transferred any prefix. */
    int (*read_fifo)(void *,uint32_t *words,unsigned count);
    int (*write_fifo)(void *,const uint32_t *words,unsigned count);
    /* UHS-I profile only; NULL otherwise. QUERY stores the capability bits
     * and changes nothing. SET, called once with the card clock stopped after
     * the CMD11 response, selects 1.8 V for the card's pin bank. POLL stores 1
     * once the bank reports 1.8 V and 0 while it is still changing. Exactly 1
     * means the operation itself succeeded; uncertainty is terminal. */
    int (*sd_signal)(void *,uintptr_t token,unsigned operation,unsigned *state);
    /* DMA reads only; NULL otherwise. Cache maintenance of an identity-mapped
     * read buffer: SUNXI_MMC_DMA_BEFORE cleans it to the point of coherency,
     * SUNXI_MMC_DMA_AFTER invalidates it. Exactly 1 succeeds. */
    int (*dma_sync)(void *,uint8_t *buffer,size_t bytes,unsigned phase);
};
struct sunxi_mmc_config {
    struct sunxi_mmc_ops ops;
    void *context;
    uintptr_t token;
    enum sunxi_mmc_kind kind;
    uint32_t module_hz; /* Even 200000..800000; SDR card clock = module / 2. */
    uint32_t voltage_mask; /* Admitted 3.2–3.4 V OCR bits: nonzero subset 0x00300000. */
    enum sunxi_mmc_sd_profile sd_profile; /* SD only; zero preserves initial profile. */
    /* NULL: reads use programmed I/O. Otherwise dma_slots entries of
     * identity-mapped, non-cacheable memory, 64-byte aligned and below 16 GiB,
     * that only this core writes. Every sector read uses IDMAC. */
    volatile struct sunxi_mmc_dma_descriptor *dma;
    size_t dma_slots;
    /* Private capacity for the immutable snapshot of a PIO write. NULL with
     * zero bytes disables PIO writes. The span belongs to the core lifetime. */
    uint8_t *pio_snapshot;
    size_t pio_snapshot_bytes;
    /* Zero keeps the full descriptor span. A 512-byte write segment exposes
     * byte progress during a multi-block command. */
    uint16_t write_dma_segment;
};
struct sunxi_mmc_card {
    uint32_t cid[4], csd[4]; /* Card bit 127 is word 0 bit 31. */
    uint32_t ocr;
    uint64_t sectors; /* Count of 512-byte blocks; 2^32 is representable. */
    uint16_t rca;
    uint8_t sector_addressed, ext_revision;
    uint8_t scr[8],switch_status[64]; /* Raw wire byte order, SD profiles only. */
    uint32_t bus_width, timing, module_hz, card_hz, module_divisor;
    /* Configured rates are floor(parent/divisor) and floor(parent/(2*divisor)),
     * where parent is 400 MHz, or 300 MHz with SUNXI_MMC_MODULE_300M; these
     * decode register configuration and do not measure frequency. timing is
     * the CMD6 access mode: 0 default, 1 high speed or SDR25, 3 SDR104. */
    uint8_t signal_1v8, uhs_outcome, uhs_caps, sample_delay, tuning_start, tuning_width;
    uint8_t tuning_200_attempted, tuning_200_start, tuning_200_width;
    uint8_t reentered; /* identified at 1.8 V with no CMD11 (sunxi_mmc_reenter) */
    /* The bus speed mode steps taken after the first selection, each with its reason (timing 0 default or SDR12, 1 high speed or SDR25, 2 SDR50,
     * 3 SDR104); mode_steps counts all, the first SUNXI_MMC_MODE_LOG are kept. The ceiling in force is the highest timing still allowed. */
    uint8_t mode_steps, ceiling, group1_support;   /* ceiling: the highest timing still allowed, copied from the core at READY */
    struct sunxi_mmc_mode_event mode_log[SUNXI_MMC_MODE_LOG];
    uint64_t tuning_map; /* Bit d set: every CMD19 at sample delay d matched. */
};
/* One symbol per data line per clock in this SD SDR path. Each block
 * includes a start bit, 16 CRC bits and an end bit on every line (SD 9.10,
 * section 4.6.1). */
static inline uint64_t sunxi_mmc_wire_us(uint32_t clock, uint32_t width, uint32_t blocks, uint32_t bytes_per_block)
{
    if (!clock || !width) return 0;
    uint64_t cycles = (UINT64_C(8) * bytes_per_block / width + SUNXI_SD_BLOCK_OVERHEAD_CLOCKS) * blocks;
    return (cycles * UINT64_C(1000000) + clock - 1) / clock;
}
struct sunxi_mmc_result {
    enum sunxi_mmc_error error;
    uint32_t interrupts, status, response, stop_response;
    size_t received; /* Diagnostic only unless state is DONE and error is OK. */
    size_t submitted; /* FIFO bytes attempted; never evidence of media contents. */
    uint32_t transferred_bytes; /* Lower bound on write payload that left the FIFO. */
    uint32_t confirmed_blocks; /* CMD13 reported READY+TRAN after these writes. */
    unsigned write_started; /* Sticky before attempting the first CMD24 write. */
    /* Read timing, in clock-callback microseconds from the read's start, each
     * the first poll that observed the event: command written, nonzero card
     * byte count (DMA reads only), completion; the cache clean and invalidate
     * durations (DMA reads only); and the number of polls. */
    uint32_t command_us, first_byte_us, done_us, clean_us, invalidate_us, polls;
    uint32_t dma_status; /* Last IDST read of a DMA read. */
    /* Where a DMA write stopped, read when the controller reported an error in the data phase: SMHC_TBC0 (0x48, bytes between card and FIFO) and SMHC_TBC1 (0x4c, bytes
     * between memory and FIFO), and the index of the descriptor the IDMAC had reached (the current host descriptor address, vendor sunxi-mmc.h REG_CHDA 0x90, against
     * the list base; 62 when unreadable, 63 when outside the list). */
    uint32_t tbc0, tbc1, rint_late; uint16_t fault_line; uint8_t desc_index, where_valid, busy_timeouts; /* rint_late: RINTSTS read again when the fault was raised (all 32 bits); fault_line: the source line of the check that raised the fault (sunxi_mmc.c); busy_timeouts: write-busy timeouts of the controller (RINTSTS bit 18) that a DMA write cleared and waited out */
};
struct sunxi_mmc_write_request {
    uintptr_t policy_token;
    uint64_t first_sector;
    uint32_t blocks;
    const uint8_t *source;
    size_t bytes;
    uint64_t deadline_us;
};
struct sunxi_mmc_write_identity {
    uintptr_t core, session;
    enum sunxi_mmc_kind kind;
    struct sunxi_mmc_card card;
};
struct sunxi_mmc_write_authority {
    void *context;
    /* Exactly 1 authorizes this exact immutable request for this actual card
     * session. Bounded, non-reentrant; temporary arguments must not be retained
     * or changed. The provider must own the range and enforce qualified recovery,
     * durable backup and physical write-protect policy. The concrete storage update service binds this policy to actual backup reads,
     * immutable range ownership and trusted host artifacts. An arbitrary callback
     * is not evidence of that authority. */
    int (*admit)(void *,const struct sunxi_mmc_write_identity *,
                 const struct sunxi_mmc_write_request *);
};
struct sunxi_mmc {
    struct sunxi_mmc_config config;
    struct sunxi_mmc_card card;
    struct sunxi_mmc_result result;
    enum sunxi_mmc_state state;
    uint64_t last_us, deadline_us, retry_us;
    uint32_t version, response[4], command, argument, seen;
    uint8_t ext_csd[512];
    uint8_t *data, *borrowed;
    size_t data_bytes, position, borrowed_bytes;
    uint16_t setup, protocol;
    uint8_t command_step, response_seen, entered, initialized, admitted;
    uint8_t read_tail; /* Open-ended CMD18 ending at the last sector. */
    uint8_t dma_read; /* The current read uses IDMAC. */
    uint64_t read_start_us, sd_ocr_since;
    struct sunxi_mmc_write_request write_request;
    struct sunxi_mmc_write_identity write_identity;
    struct sunxi_mmc_write_authority write_authority;
    unsigned writing;
    uint8_t dma_write; /* The write in progress is a CMD25 descriptor-DMA write. */
    uint8_t wait;      /* enum sunxi_mmc_wait of the last poll that did not finish */
    uint32_t (*irq_taken)(void *);   /* see sunxi_mmc_set_irq */
    void *irq_context;
    uint32_t wait_us;
    unsigned sd_ios;
    /* UHS-I switch and tuning progress. */
    uint64_t signal_us, attempt_us;
    unsigned sd_sig, tune_delay, tune_repeat, tune_recover, tune_forced, tune_hung;
    uint8_t write_delay_set, s18r, signal_window, tuning, tune_failed, tune_attempt, after_clock, observe_s18, reenter, sdr25_only, uhs_func, ceil1, restart, restarted;
    uint8_t tuning_block[64];
};
/* Zero storage before its first use. Single task owner; no concurrent ISR or
 * callback access. Config, context and callback-owned storage must not overlap
 * the core or read buffer, and must outlive all retained leases. Initialization
 * is pure and permanent. No disposal, hotplug recovery, erase, partition
 * switching or generic command escape exists. External recovery owns faults.
 */
int sunxi_mmc_init(struct sunxi_mmc *, const struct sunxi_mmc_config *);
int sunxi_mmc_open(struct sunxi_mmc *, uint64_t absolute_deadline_us);
/* After init and before open, for an SD core that is not in the UHS-I profile: every ACMD41 carries S18R and the card's answer is
 * kept (card.ocr bit 24 is S18A), but CMD11 is never sent, so the card stays at 3.3 V signalling. A read-only capability
 * observation. Returns 0 for eMMC, for the UHS-I profile and for a core already opened. */
int sunxi_mmc_observe_s18(struct sunxi_mmc *);
/* After init and before open, UHS-I profile only. The platform has already put the bank at 1.8 V and the card still signals 1.8 V
 * from an earlier lifetime: ACMD41 carries S18R, the answer is not required, CMD11 is never sent (the card would not answer it), and
 * the card is taken as signalling 1.8 V (card.signal_1v8, card.reentered). Returns 0 outside the UHS-I profile or after open. */
int sunxi_mmc_reenter(struct sunxi_mmc *);
/* After init and before open, UHS-I profile only: after identification at 1.8 V run SDR25 at 50 MHz and never try SDR104 or tuning
 * (card.uhs_outcome is SUNXI_MMC_UHS_LIMITED). The CMD6 response of the switch still reports every function group's support bits. */
int sunxi_mmc_sdr25_only(struct sunxi_mmc *);
/* A card identified at 3.3 V that already signals 1.8 V, from an earlier lifetime that switched it (measured on 3-3: a 3.3 V host reads such a card at high speed,
 * S18A clear, with SDR50 and SDR104 in the CMD6 group 1 support field; docs/sd-card.md). The owner then closes and opens again with the bank moved to
 * 1.8 V first. A card without UHS-I reports functions 2 to 4 as 0 at 3.3 V, so S18A clear alone is not enough. */
static inline int sunxi_mmc_card_found_at_1v8(const struct sunxi_mmc_card *c)
{ return c && !c->signal_1v8 && !(c->ocr >> 24 & 1u) && (c->switch_status[13] & 0x0cu); }
/* After init and before open, UHS-I profile: the highest bus speed mode identification may select (a card.timing value: 3 SDR104, 2 SDR50,
 * 1 SDR25 or high speed, 0 SDR12 or default speed). The default is 3. A card at 3.3 V is limited to 1 whatever the ceiling. */
int sunxi_mmc_set_ceiling(struct sunxi_mmc *, unsigned timing);
/* UHS-I profile, an SD card that is idle (READY) or whose last read failed with a controller, card or timeout error: forget the identification and
 * identify again under a new ceiling (SDR104 3, SDR50 2, SDR25 1, SDR12 0; a card at 3.3 V is limited to 1 or, with 0, to default speed). A card at 1.8 V
 * is re-entered at 1.8 V with no CMD11 and the bank is not touched, so the ladder of such a card stays at 1.8 V. The step is recorded in card.mode_log with
 * the reason. The controller is reset, the card clock stopped, the module returned to the identification clock and the cold setup run again by the
 * following polls; the state is IDENTIFY until READY. Returns 0 for any other state, for a write in progress or a deadline in the past. */
int sunxi_mmc_restart(struct sunxi_mmc *, unsigned ceiling, enum sunxi_mmc_mode_reason why, uint64_t absolute_deadline_us);
/* A failed read or write the restart can recover: the error is a controller, card or timeout error. A write is retried by its owner with the same sectors and
 * the same data, inside the bounds that admitted it; the card is reset by the identification, so a half-programmed block is abandoned. */
/* Report an observed elapsed transfer attempt without calling a provider or
 * relinquishing the buffer. The platform may call this from a callback that
 * refused further access at the attempt deadline. */
int sunxi_mmc_expire_transfer(struct sunxi_mmc *, uint64_t now_us);
int sunxi_mmc_recoverable(const struct sunxi_mmc *);
/* The IDMAC status error bits (2 fatal bus error, 4 descriptor unavailable, 5 card error summary, 9 abnormal summary) as four bits, and a write's size class. */
static inline uint8_t sunxi_mmc_idst4(uint32_t idst)
{ return (uint8_t)((idst >> 2 & 1u) | (idst >> 4 & 1u) << 1 | (idst >> 5 & 1u) << 2 | (idst >> 9 & 1u) << 3); }
static inline uint8_t sunxi_mmc_piece_class(uint32_t blocks) { return blocks <= 1u ? 0u : blocks <= 32u ? 1u : blocks < 256u ? 2u : 3u; }
/* Entire range and byte/sector command argument are validated before MMIO.
 * Borrowed storage must remain exclusive through DONE or terminal FAULT.
 */
/* PIO is bounded by the hardware byte count and card range. DMA also
 * requires a 64-byte aligned buffer and enough registered descriptors. */
int sunxi_mmc_read(struct sunxi_mmc *, uint64_t first_sector, uint32_t blocks,
                   uint8_t *buffer, size_t bytes, uint64_t absolute_deadline_us);
/* Low-level, default-denied write primitive, below boot/update policy. A missing
 * authority refuses without callbacks or MMIO. Accepted input is copied into a
 * registered private snapshot. The original source stays borrowed until
 * successful take; a fault retains it and every lease. Source and callback-owned
 * storage must stay exclusive and disjoint from the core. Request and authority
 * descriptors are copied; the caller may reuse those descriptors after return.
 * Writes use CMD24 separately for each sector in the active user area. No atomic
 * multi-sector, power-loss durability, rollback or readback claim is made.
 * Default native platform APIs and register filters remain read-only; the
 * separate concrete storage service may bind an authenticated writer. */
int sunxi_mmc_write(struct sunxi_mmc *,const struct sunxi_mmc_write_request *,
                    const struct sunxi_mmc_write_authority *);
/* ACMD13: the 64-byte SD Status into buffer (SD cards only, READY state). Complete with poll and
 * take like a read; result.received is 64. Present in the read-only build. */
#define SUNXI_MMC_SD_STATUS_BYTES 64u
int sunxi_mmc_sd_status(struct sunxi_mmc *, uint8_t *buffer, uint64_t absolute_deadline_us);
/* The allocation unit in sectors from an SD Status block (0: undefined); uhs_mode selects UHS_AU_SIZE. */
uint32_t sunxi_mmc_au_sectors(const uint8_t status[SUNXI_MMC_SD_STATUS_BYTES], int uhs_mode);
/* CMD25 through registered descriptor DMA. The source is borrowed, 64-byte aligned,
 * below 16 GiB, and stays exclusive and cache-clean until successful take. Write-capable builds only. */
int sunxi_mmc_write_dma(struct sunxi_mmc *,const struct sunxi_mmc_write_request *,
                        const struct sunxi_mmc_write_authority *);
/* Optional interrupt completion for descriptor-DMA transfers; without it the core polls the raw status. The image's SMHC
 * interrupt handler reads the masked status, acknowledges those raw bits (the board kernel's order, sunxi_mmc_irq: IDST and
 * MISTA read, then RINTR written back) and accumulates them. taken() returns and clears the accumulated bits. The core ORs
 * them into the raw status it reads, so a bit the handler acknowledged is never lost, and it arms the interrupt mask for
 * each DMA command as the board kernel's sunxi_mmc_exe_cmd does. Call once, in the READY state, before the first command. */
int sunxi_mmc_set_irq(struct sunxi_mmc *, uint32_t (*taken)(void *), void *context);
/* What a caller that got "not finished" from poll should wait for. NONE: poll again at once (a bounded register
 * condition of a few microseconds). IRQ: the controller interrupt will fire when the command completes or fails; wake
 * on it, with the deadline as the bound. TIMER: DAT0 busy or a retry spacing, which no interrupt reports on this
 * controller (the board kernel polls card busy too); sleep for *delay_us on a one-shot timer. */
enum sunxi_mmc_wait { SUNXI_MMC_WAIT_NONE, SUNXI_MMC_WAIT_IRQ, SUNXI_MMC_WAIT_TIMER };
enum sunxi_mmc_wait sunxi_mmc_wait_hint(const struct sunxi_mmc *, uint32_t *delay_us);
void sunxi_mmc_poll(struct sunxi_mmc *);
/* DONE returns to READY and returns the complete buffer to its owner. FAULT
 * copies diagnostics but keeps its buffer and all platform leases retained.
 * out must not overlap the core or borrowed buffer. */
int sunxi_mmc_take(struct sunxi_mmc *, struct sunxi_mmc_result *out);
/* Pure CSD/EXT_CSD capacity decoder. Output is unchanged on refusal; inputs and
 * output must not overlap. EXT_CSD is required only for eMMC. */
int sunxi_mmc_capacity(enum sunxi_mmc_kind, const uint32_t csd[4], uint32_t ocr,
                       const uint8_t ext_csd[512], uint64_t *sectors);
#endif
