#ifndef VENC_CHECK_RECORD_H
#define VENC_CHECK_RECORD_H
/* The board record of the video encoder service (docs/designs/video-encode.md, "Board stages"). Only an image built
 * with SUNSTONE_VIDEO_ENCODE_MEASURE (the venc-check image) fills it; it is not part of the class interface
 * (include/sunstone_video_encode.h). apps/venc-check/host.py decodes it. */
#include <stdint.h>
#include "a733_power_domain_row.h"
#include "a733_video_unit.h"
/* Words the owner reads under the register lock: at open before any write (entry), after the cold start (started) and
 * after the close (closed). */
enum {
    VENC_CHECK_CCU_PLL_REF,    /* CCU 0x000 */
    VENC_CHECK_RTC_OSC,        /* RTC 0x160, oscillator detection */
    VENC_CHECK_CCU_AHB,        /* CCU 0x500 */
    VENC_CHECK_CCU_NSI,        /* CCU 0x580 */
    VENC_CHECK_CCU_MBUS,       /* CCU 0x588 */
    VENC_CHECK_CCU_PLL_VE1,    /* CCU 0x240, PLL_VE1 control */
    VENC_CHECK_CCU_PLL_VE1_P0, /* CCU 0x248, pattern 0 */
    VENC_CHECK_CCU_PLL_VE1_P1, /* CCU 0x24c, pattern 1 */
    VENC_CHECK_CCU_GATES,      /* CCU 0x1918, PLL_VE output gate configuration */
    VENC_CHECK_CCU_STATUS,     /* CCU 0x1998, PLL_VE output gate status */
    VENC_CHECK_CCU_MODULE,     /* CCU 0xa80, encoder module clock */
    VENC_CHECK_CCU_BGR,        /* CCU 0xa8c, encoder reset (bit 16) and bus gate (bit 0) */
    VENC_CHECK_CCU_AHB_GATES,  /* CCU 0x5c0, VE_ENC AHB master gate (bit 1) */
    VENC_CHECK_CCU_MBUS_GATES, /* CCU 0x5e0, VE MBUS master gate (bit 12) */
    VENC_CHECK_CCU_MCLK_GATES, /* CCU 0x5e4, VE MBUS clock gate (bit 1) */
    VENC_CHECK_RCCU_PCK,       /* R_CCU 0x1ac */
    VENC_CHECK_PCK_POLICY,     /* PCK600 domain 3 policy, 0x07063000 */
    VENC_CHECK_PCK_STATUS,     /* PCK600 domain 3 status, 0x07063008 */
    VENC_CHECK_GICD_ENABLE,    /* GICD_ISENABLER2 (0x03400108): INTID 80 is bit 16 */
    VENC_CHECK_GICD_PENDING,   /* GICD_ISPENDR2 */
    VENC_CHECK_GICD_ACTIVE,    /* GICD_ISACTIVER2 */
    VENC_CHECK_WORDS
};
#define VENC_CHECK_INFO_MAGIC UINT32_C(0x49434556) /* "VECI" */
/* The encoder writes of one picture: the executor's resets, enables, 24 programming words, 128 quantiser words, the
 * status clear, the trigger and the acknowledgment. */
#define VENC_CHECK_LOG 192u
struct venc_check_encode {
    /* The executor's state and index when the encode ended, the status word at completion (0xb1c), the bit count
     * (0xb90), the compressed size, and the encoder writes made. */
    uint32_t state, index, status, bits, jpeg_bytes, writes;
    uint32_t width, height, input_bytes, output_bytes;
    /* Device address and mapped bytes of the input and output buffers. */
    uint32_t iova[2], mapped[2];
    /* INTID 80: interrupts taken, those taken with no encode armed, whether the armed one was seen; the guard
     * result (0 every poisoned byte intact); os_iommu_scan of master 3 (1 none, 0 a fault) and its fault words; the
     * GIC enable, pending and active words after the encode. */
    uint32_t irq_count, stray, seen, guard, scan, reserved;
    uint32_t iommu_fault[10];
    uint32_t gic[3], reserved2;
    /* System counter ticks (24 MHz): the request, the line enabled, the trigger write, the interrupt, the
     * acknowledgment and bit count read, the output written. */
    uint64_t begin_ticks, armed_ticks, trigger_ticks, irq_ticks, finish_ticks, done_ticks;
    /* Where the time before the trigger goes: ticks of the range cache operations, and the executor's programming (the
     * resets, enables, 24 words and 128 quantiser words up to the trigger state). */
    uint64_t maintenance_ticks, program_ticks;
    uint8_t output_sha256[32];
    /* Each encoder write: offset, then the value. */
    uint32_t log[VENC_CHECK_LOG][2];
};
struct venc_check_record {
    uint32_t magic, bytes;
    uint32_t entry[VENC_CHECK_WORDS], started[VENC_CHECK_WORDS], closed[VENC_CHECK_WORDS];
    struct a733_video_cold_record cold;
    uint32_t feature, identity_high, identity_low, version_high, version_low, cold_phase, failed;
    uint32_t row_state, authority, measured, fault_closed;
    uint32_t fault_step, fault_value, refused_address, refused_word;
    uint64_t row_request_us, row_seen_us, owner_started_us, owner_verified_us;
    uint64_t requested_ticks, started_ticks, closed_ticks;
    struct a733_power_transition transition;
    struct venc_check_encode encode;
};
int venc_check_record(struct venc_check_record *out);
#endif
