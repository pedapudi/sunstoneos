#ifndef SUNSTONE_A733_CARD_DDR_DECISION_H
#define SUNSTONE_A733_CARD_DDR_DECISION_H

/* Card DRAM restore decision mailbox (0x00086000..0x00086007) and pre-OS boot
 * timeline mailbox (0x00086080..0x0008609f) in shared SRAM.
 *
 * Decision mailbox: written once by boot0's card restore hook
 * (boot/a733/card-ddr-entry.S and boot/a733/card-ddr-main.c) on every card boot
 * that continues past init_DRAM (both restored boots and pre-admission
 * fallbacks to full training). Preserved across boot0's TOC1 load, RMR_EL3 warm
 * reset and stage 2 (none of which touch 0x86000..0x8609f or clear SYSCTRL
 * 0x03000008 bit 1), then read once by the OS at EL3 before secondary cores,
 * EL1 or the NPU run (apps/os/dram-restore.c).
 *
 * Decision layout:
 *   0x00086000  magic     A733_CARD_DDR_MAGIC (0x43445231, "CDR1")
 *   0x00086004  decision  outcome[31:24] | step[23:16] | detail[15:0]
 *
 * Boot timeline SRAM layout (0x00086080..0x0008609f, above card_boot's zeroed
 * 0x86000..0x8607f scratch mailbox and outside boot0 BSS 0x82dd0..0x83c28 and
 * stack 0x8b000..0x8d000):
 *   0x00086080  magic            A733_BOOT_TIMELINE_MAGIC (0x42544c31, "BTL1")
 *   0x00086084  valid            bitmask of A733_BOOT_TL_GATE/DRAM_ENTER/DRAM_READY
 *   0x00086088  gate_ticks       64-bit CNTPCT at FEL gate cold path
 *   0x00086090  dram_enter_ticks 64-bit CNTPCT at boot0 init_DRAM hook entry
 *   0x00086098  dram_ready_ticks 64-bit CNTPCT when DRAM is ready (restored or trained)
 *
 * Stage 2 timestamps and SD metrics live in a733_stage2_report (0x47008200):
 * start_counter (word 8), end_counter (word 9), SD timing/clock/reads/bytes
 * (reserved1[16..19], words 40..43), and header/read/hash counters
 * (reserved1[24..26], words 48..50).
 *
 * Distinct from FEL ddr-entry.S ("ADDR" at 0x86000) and from stock boot0 (which
 * never writes "CDR1" or "BTL1"). Does not touch any RTC word owned by the FEL
 * gate or breadcrumbs (include/a733_card_fel_gate.h, include/sunstone_crumb.h). */
#define A733_CARD_DDR_MAILBOX_ADDR 0x00086000
#define A733_CARD_DDR_MAGIC        0x43445231 /* "CDR1" */

#define A733_BOOT_TIMELINE_ADDR    0x00086080
#define A733_BOOT_TIMELINE_BYTES   32
#define A733_BOOT_TIMELINE_MAGIC   0x42544c31 /* "BTL1" */
#define A733_BOOT_TL_GATE          1
#define A733_BOOT_TL_DRAM_ENTER    2
#define A733_BOOT_TL_DRAM_READY    4

#define A733_STAGE2_REPORT_ADDR    0x47008200
#define A733_STAGE2_STATUS_ENTERED 6

/* Outcome (bits 31:24). */
#define A733_CARD_DDR_OUTCOME_RESTORED 1
#define A733_CARD_DDR_OUTCOME_DECLINED 2

/* Step where a pre-admission decline occurred (bits 23:16; 0 when restored). */
#define A733_CARD_DDR_STEP_NONE       0
#define A733_CARD_DDR_STEP_POLICY     1 /* detail: 1=os_fault, 2=retrain_consumed, 3=disabled */
#define A733_CARD_DDR_STEP_SELECTOR   2 /* detail: vendor_selector() & 0xff (expected 0 = SD0) */
#define A733_CARD_DDR_STEP_SD0        3 /* detail: 1..8 = failing boot0 SD0 metadata check */
#define A733_CARD_DDR_STEP_CAPACITY   4 /* detail: 1=sctlr_mci, 2=cntfrq, 3=lba_overflow, 4=too_small */
#define A733_CARD_DDR_STEP_HELPER_CRC 5 /* detail: 3 = both helper copies A and B failed CRC */
#define A733_CARD_DDR_STEP_RECORD     6 /* detail: (err_b << 8) | err_a (per-copy refusal code) */

/* Policy-gate details (STEP_POLICY). */
#define A733_CARD_DDR_POLICY_OS_FAULT 1
#define A733_CARD_DDR_POLICY_RETRAIN  2
#define A733_CARD_DDR_POLICY_DISABLED 3

/* SD0 metadata details (STEP_SD0): card_sd0_check counts up from INIT_FLAG:
 *   1 = [0x83c14] != 1 (init flag)      5 = [0x83858+0x14] != 0x04020200 (FIFO)
 *   2 = [0x83648] != 0x838f8 (dev ptr)  6 = [0x838f8+0xa8] != 0x5b32d (send_cmd)
 *   3 = [0x838f8+0x20] != 0x83858       7 = [0x838f8+0x90] != 512 (block len)
 *   4 = [0x83858+0x00] != 0x04020000    8 = [0x838f8+0xe8] == 0 (b_max zero) */
#define A733_CARD_DDR_SD0_INIT_FLAG 1

/* CPU/capacity details (STEP_CAPACITY). */
#define A733_CARD_DDR_CAP_SCTLR     1 /* SCTLR & 0x1005 != 0 */
#define A733_CARD_DDR_CAP_CNTFRQ    2 /* CNTFRQ != 0 && CNTFRQ != 24000000 */
#define A733_CARD_DDR_CAP_OVERFLOW  3 /* max(unit_a, unit_b) + 128 wraps u32 */
#define A733_CARD_DDR_CAP_TOO_SMALL 4 /* [0x838f8+0xec] < max(unit_a, unit_b) + 128 */

/* Record-select per-copy refusal codes (STEP_RECORD):
 * 1..16 match boot/a733/ddr-restore.c (1=geometry, 2=header_crc, 3=payload_crc,
 * 4=chip, 5=boot0, 6=strap, 16=temp); 17..19 are pre-admit header rejections. */
#define A733_CARD_DDR_REC_MAGIC    17 /* blank or non-AS73DTRN header */
#define A733_CARD_DDR_REC_GEN_ZERO 18 /* generation == 0 */
#define A733_CARD_DDR_REC_LENGTH   19 /* payload length == 0 or > 0x6000 - 128 */

#ifndef __ASSEMBLER__
#include <stddef.h>
#include <stdint.h>

#define A733_STAGE2_REPORT_MAGIC   UINT64_C(0x4153373353544732) /* "AS73STG2" */

#define A733_BOOT_TL_STAGE2_START   (1u << 3)
#define A733_BOOT_TL_STAGE2_HEADER  (1u << 4)
#define A733_BOOT_TL_STAGE2_READ    (1u << 5)
#define A733_BOOT_TL_STAGE2_HASH    (1u << 6)
#define A733_BOOT_TL_STAGE2_HANDOFF (1u << 7)
#define A733_BOOT_TL_OS_START       (1u << 8)
#define A733_BOOT_TL_OS_READY       (1u << 9)
#define A733_BOOT_TL_STAGE2_SD      (1u << 10)

struct a733_boot_timeline {
    uint32_t valid;
    uint32_t sd_timing;
    uint64_t gate_ticks;
    uint64_t dram_enter_ticks;
    uint64_t dram_ready_ticks;
    uint64_t stage2_start_ticks;
    uint64_t stage2_header_ticks;
    uint64_t stage2_read_ticks;
    uint64_t stage2_hash_ticks;
    uint64_t stage2_handoff_ticks;
    uint64_t os_start_ticks;
    uint64_t os_ready_ticks;
    uint64_t stage2_read_bytes;
    uint64_t sd_clock_hz;
};

#define A733_BOOT_TL_SD_MODE_COUNT 4u
#define A733_BOOT_TL_SD_MODE_NAMES "ds", "hs", "sdr50", "sdr104"

static inline const char *a733_boot_timeline_sd_mode(uint32_t timing)
{
    static const char *const names[A733_BOOT_TL_SD_MODE_COUNT] = { A733_BOOT_TL_SD_MODE_NAMES };
    return timing < A733_BOOT_TL_SD_MODE_COUNT ? names[timing] : "unknown";
}

static inline size_t a733_boot_tl_put_str(char *out, size_t cap, size_t n, const char *s)
{
    while (*s && n + 1u < cap) out[n++] = *s++;
    return n;
}

static inline size_t a733_boot_tl_put_u64(char *out, size_t cap, size_t n, uint64_t v)
{
    char d[20];
    unsigned k = 0;
    do d[k++] = (char)('0' + v % 10u); while (v /= 10u);
    while (k && n + 1u < cap) out[n++] = d[--k];
    return n;
}

static inline size_t a733_boot_tl_put_sec(char *out, size_t cap, size_t n,
                                          int present, uint64_t ticks, uint64_t hz)
{
    if (!present || !hz) return a733_boot_tl_put_str(out, cap, n, "absent");
    uint64_t whole = ticks / hz;
    uint64_t rem = ticks % hz;
    uint64_t ms = (rem * 1000u + hz / 2u) / hz;
    if (ms >= 1000u) { ++whole; ms -= 1000u; }
    n = a733_boot_tl_put_u64(out, cap, n, whole);
    if (n + 1u < cap) out[n++] = '.';
    if (n + 1u < cap) out[n++] = (char)('0' + (ms / 100u) % 10u);
    if (n + 1u < cap) out[n++] = (char)('0' + (ms / 10u) % 10u);
    if (n + 1u < cap) out[n++] = (char)('0' + ms % 10u);
    return n;
}

static inline size_t a733_boot_timeline_format(char *out, size_t cap,
                                               const struct a733_boot_timeline *tl,
                                               uint64_t counter_hz)
{
    if (!out || !cap) return 0;
    const uint32_t v = tl ? tl->valid : 0u;
    size_t n = a733_boot_tl_put_str(out, cap, 0, "boot timeline gate=");
    n = a733_boot_tl_put_sec(out, cap, n, (v & A733_BOOT_TL_GATE) != 0, tl ? tl->gate_ticks : 0, counter_hz);
    n = a733_boot_tl_put_str(out, cap, n, " dram=");
    if ((v & (A733_BOOT_TL_DRAM_ENTER | A733_BOOT_TL_DRAM_READY)) == 0) {
        n = a733_boot_tl_put_str(out, cap, n, "absent");
    } else {
        n = a733_boot_tl_put_sec(out, cap, n, (v & A733_BOOT_TL_DRAM_ENTER) != 0, tl->dram_enter_ticks, counter_hz);
        n = a733_boot_tl_put_str(out, cap, n, "..");
        n = a733_boot_tl_put_sec(out, cap, n, (v & A733_BOOT_TL_DRAM_READY) != 0, tl->dram_ready_ticks, counter_hz);
    }
    n = a733_boot_tl_put_str(out, cap, n, " stage2=");
    n = a733_boot_tl_put_sec(out, cap, n, (v & A733_BOOT_TL_STAGE2_START) != 0, tl ? tl->stage2_start_ticks : 0, counter_hz);
    n = a733_boot_tl_put_str(out, cap, n, " header=");
    n = a733_boot_tl_put_sec(out, cap, n, (v & A733_BOOT_TL_STAGE2_HEADER) != 0, tl ? tl->stage2_header_ticks : 0, counter_hz);
    n = a733_boot_tl_put_str(out, cap, n, " read=");
    n = a733_boot_tl_put_sec(out, cap, n, (v & A733_BOOT_TL_STAGE2_READ) != 0, tl ? tl->stage2_read_ticks : 0, counter_hz);
    n = a733_boot_tl_put_str(out, cap, n, " hash=");
    n = a733_boot_tl_put_sec(out, cap, n, (v & A733_BOOT_TL_STAGE2_HASH) != 0, tl ? tl->stage2_hash_ticks : 0, counter_hz);
    n = a733_boot_tl_put_str(out, cap, n, " handoff=");
    n = a733_boot_tl_put_sec(out, cap, n, (v & A733_BOOT_TL_STAGE2_HANDOFF) != 0, tl ? tl->stage2_handoff_ticks : 0, counter_hz);
    n = a733_boot_tl_put_str(out, cap, n, " os=");
    n = a733_boot_tl_put_sec(out, cap, n, (v & A733_BOOT_TL_OS_START) != 0, tl ? tl->os_start_ticks : 0, counter_hz);
    n = a733_boot_tl_put_str(out, cap, n, " ready=");
    n = a733_boot_tl_put_sec(out, cap, n, (v & A733_BOOT_TL_OS_READY) != 0, tl ? tl->os_ready_ticks : 0, counter_hz);
    n = a733_boot_tl_put_str(out, cap, n, " read_bytes=");
    if ((v & A733_BOOT_TL_STAGE2_SD) != 0)
        n = a733_boot_tl_put_u64(out, cap, n, tl->stage2_read_bytes);
    else
        n = a733_boot_tl_put_str(out, cap, n, "absent");
    n = a733_boot_tl_put_str(out, cap, n, " sd=");
    if ((v & A733_BOOT_TL_STAGE2_SD) != 0 && tl->sd_clock_hz) {
        n = a733_boot_tl_put_str(out, cap, n, a733_boot_timeline_sd_mode(tl->sd_timing));
        n = a733_boot_tl_put_str(out, cap, n, "@");
        if (tl->sd_clock_hz % 1000000u == 0) {
            n = a733_boot_tl_put_u64(out, cap, n, tl->sd_clock_hz / 1000000u);
            n = a733_boot_tl_put_str(out, cap, n, "MHz");
        } else if (tl->sd_clock_hz % 1000u == 0) {
            n = a733_boot_tl_put_u64(out, cap, n, tl->sd_clock_hz / 1000u);
            n = a733_boot_tl_put_str(out, cap, n, "kHz");
        } else {
            n = a733_boot_tl_put_u64(out, cap, n, tl->sd_clock_hz);
            n = a733_boot_tl_put_str(out, cap, n, "Hz");
        }
    } else {
        n = a733_boot_tl_put_str(out, cap, n, "absent");
    }
    out[n] = '\0';
    return n;
}

#define A733_CARD_DDR_STEP_COUNT 7u
#define A733_CARD_DDR_STEP_NAMES \
    "none", "policy_gate", "selector", "sd0_state", "capacity", "helper_crc", "record_select"

static inline uint32_t a733_card_ddr_decision(uint32_t outcome, uint32_t step, uint32_t detail)
{
    return (outcome << 24) | ((step & 0xffu) << 16) | (detail & 0xffffu);
}

static inline uint32_t a733_card_ddr_outcome(uint32_t word) { return (word >> 24) & 0xffu; }
static inline uint32_t a733_card_ddr_step(uint32_t word) { return (word >> 16) & 0xffu; }
static inline uint32_t a733_card_ddr_detail(uint32_t word) { return word & 0xffffu; }

static inline const char *a733_card_ddr_step_name(uint32_t step)
{
    static const char *const names[A733_CARD_DDR_STEP_COUNT] = { A733_CARD_DDR_STEP_NAMES };
    return step < A733_CARD_DDR_STEP_COUNT ? names[step] : "unknown";
}

#endif
#endif
