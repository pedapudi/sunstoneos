#ifndef SUNSTONE_A733_CARD_DDR_DECISION_H
#define SUNSTONE_A733_CARD_DDR_DECISION_H

/* Card DRAM restore decision mailbox in shared SRAM (0x00086000..0x00086007).
 *
 * Written once by boot0's card restore hook (boot/a733/card-ddr-entry.S and
 * boot/a733/card-ddr-main.c) on every card boot that continues past init_DRAM
 * (both restored boots and pre-admission fallbacks to full training). Preserved
 * across boot0's TOC1 load, RMR_EL3 warm reset and stage 2 (none of which touch
 * 0x86000 or clear SYSCTRL 0x03000008 bit 1), then read once by the OS at EL3
 * before secondary cores, EL1 or the NPU run (apps/os/dram-restore.c).
 *
 * Layout:
 *   0x00086000  magic     A733_CARD_DDR_MAGIC (0x43445231, "CDR1")
 *   0x00086004  decision  outcome[31:24] | step[23:16] | detail[15:0]
 *
 * Distinct from FEL ddr-entry.S ("ADDR" at 0x86000) and from stock boot0 (which
 * never writes "CDR1"). Does not touch any RTC word owned by the FEL gate or
 * breadcrumbs (include/a733_card_fel_gate.h, include/sunstone_crumb.h). */
#define A733_CARD_DDR_MAILBOX_ADDR 0x00086000
#define A733_CARD_DDR_MAGIC        0x43445231 /* "CDR1" */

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

/* SD0 metadata details (STEP_SD0). */
#define A733_CARD_DDR_SD0_INIT_FLAG  1 /* [0x83c14] != 1 */
#define A733_CARD_DDR_SD0_DEV_PTR    2 /* [0x83648] != 0x838f8 */
#define A733_CARD_DDR_SD0_HOST_PTR   3 /* [0x838f8+0x20] != 0x83858 */
#define A733_CARD_DDR_SD0_REG_BASE   4 /* [0x83858+0x00] != 0x04020000 */
#define A733_CARD_DDR_SD0_FIFO_ADDR  5 /* [0x83858+0x14] != 0x04020200 */
#define A733_CARD_DDR_SD0_SEND_CMD   6 /* [0x838f8+0xa8] != 0x5b32d */
#define A733_CARD_DDR_SD0_BLOCK_LEN  7 /* [0x838f8+0x90] != 512 */
#define A733_CARD_DDR_SD0_BMAX_ZERO  8 /* [0x838f8+0xe8] == 0 */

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

static inline uint32_t a733_card_ddr_decision(uint32_t outcome, uint32_t step, uint32_t detail)
{
    return (outcome << 24) | ((step & 0xffu) << 16) | (detail & 0xffffu);
}

static inline uint32_t a733_card_ddr_outcome(uint32_t word) { return (word >> 24) & 0xffu; }
static inline uint32_t a733_card_ddr_step(uint32_t word) { return (word >> 16) & 0xffu; }
static inline uint32_t a733_card_ddr_detail(uint32_t word) { return word & 0xffffu; }

/* Format a short human-readable reason for the decision word (never overflows cap). */
static inline void a733_card_ddr_reason(uint32_t word, char *out, size_t cap)
{
    if (!cap) return;
    size_t pos = 0;
    const uint32_t outcome = a733_card_ddr_outcome(word);
    const uint32_t step = a733_card_ddr_step(word);
    const uint32_t detail = a733_card_ddr_detail(word);

    #define A733_CDR_PUT(str) do { \
        for (const char *p_ = (str); *p_ && pos + 1 < cap; ++p_) out[pos++] = *p_; \
    } while (0)
    #define A733_CDR_HEX(val, nibbles) do { \
        static const char hd_[] = "0123456789abcdef"; \
        for (unsigned sh_ = (nibbles); sh_-- && pos + 1 < cap; ) \
            out[pos++] = hd_[((val) >> (sh_ * 4u)) & 0xfu]; \
    } while (0)
    #define A733_CDR_REC(code) do { \
        switch (code) { \
        case 1u:  A733_CDR_PUT("geometry"); break; \
        case 2u:  A733_CDR_PUT("header_crc"); break; \
        case 3u:  A733_CDR_PUT("payload_crc"); break; \
        case 4u:  A733_CDR_PUT("chip"); break; \
        case 5u:  A733_CDR_PUT("boot0"); break; \
        case 6u:  A733_CDR_PUT("strap"); break; \
        case 16u: A733_CDR_PUT("temp"); break; \
        case A733_CARD_DDR_REC_MAGIC:    A733_CDR_PUT("blank"); break; \
        case A733_CARD_DDR_REC_GEN_ZERO: A733_CDR_PUT("gen0"); break; \
        case A733_CARD_DDR_REC_LENGTH:   A733_CDR_PUT("length"); break; \
        default: A733_CDR_PUT("0x"); A733_CDR_HEX(code, 2); break; \
        } \
    } while (0)

    if (!word) {
        A733_CDR_PUT("absent");
    } else if (outcome == A733_CARD_DDR_OUTCOME_RESTORED) {
        if (detail == 1u) A733_CDR_PUT("copy=A");
        else if (detail == 2u) A733_CDR_PUT("copy=B");
        else { A733_CDR_PUT("copy=0x"); A733_CDR_HEX(detail, 4); }
    } else if (outcome == A733_CARD_DDR_OUTCOME_DECLINED) {
        switch (step) {
        case A733_CARD_DDR_STEP_POLICY:
            if (detail == A733_CARD_DDR_POLICY_OS_FAULT) A733_CDR_PUT("os_fault");
            else if (detail == A733_CARD_DDR_POLICY_RETRAIN) A733_CDR_PUT("retrain");
            else if (detail == A733_CARD_DDR_POLICY_DISABLED) A733_CDR_PUT("disabled");
            else { A733_CDR_PUT("0x"); A733_CDR_HEX(detail, 4); }
            break;
        case A733_CARD_DDR_STEP_SELECTOR:
            A733_CDR_PUT("sel=0x"); A733_CDR_HEX(detail & 0xffu, 2);
            break;
        case A733_CARD_DDR_STEP_SD0:
            switch (detail) {
            case A733_CARD_DDR_SD0_INIT_FLAG: A733_CDR_PUT("init_flag"); break;
            case A733_CARD_DDR_SD0_DEV_PTR:   A733_CDR_PUT("dev_ptr"); break;
            case A733_CARD_DDR_SD0_HOST_PTR:  A733_CDR_PUT("host_ptr"); break;
            case A733_CARD_DDR_SD0_REG_BASE:  A733_CDR_PUT("reg_base"); break;
            case A733_CARD_DDR_SD0_FIFO_ADDR: A733_CDR_PUT("fifo_addr"); break;
            case A733_CARD_DDR_SD0_SEND_CMD:  A733_CDR_PUT("send_cmd"); break;
            case A733_CARD_DDR_SD0_BLOCK_LEN: A733_CDR_PUT("block_len"); break;
            case A733_CARD_DDR_SD0_BMAX_ZERO: A733_CDR_PUT("bmax_zero"); break;
            default: A733_CDR_PUT("0x"); A733_CDR_HEX(detail, 4); break;
            }
            break;
        case A733_CARD_DDR_STEP_CAPACITY:
            switch (detail) {
            case A733_CARD_DDR_CAP_SCTLR:     A733_CDR_PUT("sctlr"); break;
            case A733_CARD_DDR_CAP_CNTFRQ:    A733_CDR_PUT("cntfrq"); break;
            case A733_CARD_DDR_CAP_OVERFLOW:  A733_CDR_PUT("lba_overflow"); break;
            case A733_CARD_DDR_CAP_TOO_SMALL: A733_CDR_PUT("too_small"); break;
            default: A733_CDR_PUT("0x"); A733_CDR_HEX(detail, 4); break;
            }
            break;
        case A733_CARD_DDR_STEP_HELPER_CRC:
            A733_CDR_PUT("both_crc");
            break;
        case A733_CARD_DDR_STEP_RECORD:
            A733_CDR_PUT("a="); A733_CDR_REC(detail & 0xffu);
            A733_CDR_PUT(",b="); A733_CDR_REC((detail >> 8) & 0xffu);
            break;
        default:
            A733_CDR_PUT("0x"); A733_CDR_HEX(word, 8);
            break;
        }
    } else {
        A733_CDR_PUT("0x"); A733_CDR_HEX(word, 8);
    }

    #undef A733_CDR_REC
    #undef A733_CDR_HEX
    #undef A733_CDR_PUT
    out[pos] = '\0';
}

#endif
#endif
