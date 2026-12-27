#ifndef SUNSTONE_G2D_H
#define SUNSTONE_G2D_H
/* The first ss_g2d_open powers the 2D engine. One OS task handles register access
 * and serializes requests from all callers. Open, run and close block until the
 * owner replies with 1 on success or -1 on refusal or failure. */
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
#define SS_STATIC_ASSERT static_assert
extern "C" {
#else
#define SS_STATIC_ASSERT _Static_assert
#endif
/* Words read at open, before the owner writes anything (entry) and after the open (after). The index names the
 * register; G2D-local words are read only after the open, once the block is powered, clocked and out of reset. */
enum {
    SS_G2D_CCU_PLL_REF,        /* CCU 0x000 */
    SS_G2D_CCU_PERI0,          /* CCU 0x0a0, PLL_PERI0 control */
    SS_G2D_CCU_PERI0_GATES,    /* CCU 0x1908, PERI0 output gate configuration */
    SS_G2D_CCU_PERI0_STATUS,   /* CCU 0x1988, PERI0 output gate status */
    SS_G2D_CCU_G2D_CLK,        /* CCU 0x0a40, G2D module clock */
    SS_G2D_CCU_G2D_BGR,        /* CCU 0x0a44, G2D bus gate (bit 0) and reset (bit 16) */
    SS_G2D_CCU_DE_SYS_BGR,     /* CCU 0x0a74, DE_SYS reset (bit 16) */
    SS_G2D_CCU_AHB_GATES,      /* CCU 0x05c0, DE AHB master gate (bit 5) */
    SS_G2D_CCU_MBUS_GATES,     /* CCU 0x05e0, DESYS MBUS gate (bit 11) */
    SS_G2D_RCCU_PCK,           /* R_CCU 0x1ac, PCK600 bus clock (bit 0) */
    SS_G2D_PCK1_POLICY,        /* PCK600 domain 1 (DE_SYS) +0x0 */
    SS_G2D_PCK1_STATUS,        /* PCK600 domain 1 +0x8 */
    SS_G2D_PCK1_DELAY,         /* PCK600 domain 1 +0xc10 */
    SS_G2D_CCU_IOMMU0,         /* CCU 0x058c, IOMMU bank 0 gates and reset */
    SS_G2D_CCU_IOMMU1,         /* CCU 0x05b4, IOMMU bank 1 gates and reset */
    SS_G2D_RTC_OSC,            /* RTC 0x160, oscillator detection */
    SS_G2D_CCU_DE_CLK,         /* CCU 0x0a00, DE module clock (gate bit 31) */
    SS_G2D_CCU_DE_BGR,         /* CCU 0x0a04, DE bus gate (bit 0) */
    SS_G2D_CCU_DI_CLK,         /* CCU 0x0a20, DI module clock (gate bit 31) */
    SS_G2D_CCU_DI_BGR,         /* CCU 0x0a24, DI bus gate (bit 0) */
    SS_G2D_GICD_ENABLE,        /* GICD_ISENABLER2 (0x03400108): INTID 83 is bit 19 */
    SS_G2D_GICD_PENDING,       /* GICD_ISPENDR2 (0x03400208) */
    SS_G2D_GICD_ACTIVE,        /* GICD_ISACTIVER2 (0x03400308) */
    SS_G2D_PLATFORM_WORDS
};
enum {
    SS_G2D_TOP_SCLK_GATE,      /* G2D 0x00 */
    SS_G2D_TOP_HCLK_GATE,      /* G2D 0x04 */
    SS_G2D_TOP_AHB_RESET,      /* G2D 0x08 */
    SS_G2D_TOP_SCLK_DIV,       /* G2D 0x0c */
    SS_G2D_TOP_VERSION,        /* G2D 0x10: GSU, VSU, RTMX and ROT counts, IP version in bits 31:16 */
    SS_G2D_TOP_MCLK_GATE,      /* G2D 0x18 */
    SS_G2D_TOP_RCQ_IRQ,        /* G2D 0x20 */
    SS_G2D_TOP_RCQ_STATUS,     /* G2D 0x24 */
    SS_G2D_TOP_RCQ_CTRL,       /* G2D 0x28 */
    SS_G2D_MIXER_CTRL,         /* G2D 0x100 */
    SS_G2D_MIXER_IRQ,          /* G2D 0x104 */
    SS_G2D_LOCAL_WORDS
};
/* "G2DT": the record with the owner's transition record. Records from earlier images carry "G2DI" (0x49443247) and
 * the domain-1 status samples in place of the transition. */
#define SS_G2D_INFO_MAGIC UINT32_C(0x54443247)
/* The power-domain owner's record of the domain-1 transition that answered the open's row, copied from the row with
 * the answer (struct a733_power_transition in include/a733_power_domain_row.h; apps/os/g2d.c asserts the layout).
 * The PCK600 policy and status words before the request, the policy word written, the first, last pending and target
 * status words with the AND and OR of every status read, the read, spin-read and command counts, and the owner-clock
 * times (microseconds) of the command, the first read, the last pending read and the target read. commands is 0 when
 * the owner adopted an ON domain with no write. All zero when the row was never answered. */
struct ss_g2d_transition {
    uint32_t policy_before, status_before;
    uint32_t policy_written, first_word, pending_word, reached_word, all_and, all_or;
    uint32_t reads, spin_reads, commands;
    uint64_t command_at, first_at, pending_at, reached_at;
};
struct ss_g2d_info {
    uint32_t magic, bytes;
    uint32_t domain_entry;     /* PCK600 domain 1 at entry: 0 OFF, 8 ON (adopted with no write) */
    uint32_t module_hz;        /* the G2D module clock the open configured */
    uint32_t entry[SS_G2D_PLATFORM_WORDS], after[SS_G2D_PLATFORM_WORDS];
    uint32_t local[SS_G2D_LOCAL_WORDS];
    uint64_t requested_ticks;  /* system counter when the owner took the open request */
    uint64_t domain_on_ticks;  /* when the power-domain owner answered the row ON */
    uint64_t opened_ticks;     /* when the open finished */
    /* The power owner's clock (microseconds): the row request and the row's ON answer. */
    uint64_t row_request_us, row_on_us;
    /* Bit 8 of the domain-1 policy (bit 0 here) and status (bit 1) words at entry and after the open (bits 8 and 9).
     * Recorded only; nothing refuses on it. */
    uint32_t pck_bit8;
    /* 1 when os_g2d_start marked the supply settled. */
    uint32_t settled_supply;
    /* The power owner's supply verification (its clock, microseconds): the time verification may start (the provider
     * start plus A733_POWER_SUPPLY_SETTLE_US, or the provider start when the settle is skipped), and the first wake of
     * the first time the open found DCDC2 verified, an upper bound on the verification time because the power owner
     * keeps no time of its own. */
    uint64_t verify_at_us, verified_seen_us;
    struct ss_g2d_transition transition;
};
SS_STATIC_ASSERT(sizeof(struct ss_g2d_info) == 392 && offsetof(struct ss_g2d_info, transition) == 312,
               "apps/g2d-check/host.py decodes this layout");
/* After close: the module clock, bus gate and reset, DE_SYS reset and domain words, read back after the sequence. */
struct ss_g2d_closed {
    uint32_t g2d_clk, g2d_bgr, de_sys_bgr, pck1_status;
    /* DE and DI gates read before the DE_SYS reset: bit 0 CCU 0xa00 bit 31, bit 1 0xa04 bit 0, bit 2 0xa20 bit 31,
     * bit 3 0xa24 bit 0. Any set bit leaves the DE_SYS reset deasserted. */
    uint32_t de_di_open, reserved;
    uint64_t closed_ticks;
};
/* A surface: width by height pixels starting offset bytes into memory the application took with ss_memory_acquire
 * (sunstone_app.h); base is the address that call returned. Rows are stride bytes apart. The output's memory must be
 * writable. Each surface must fit in its allocation, including all stride bytes of the final row.
 * format is one of the eight 32-bit RGB orders (0 ARGB8888 to 7 BGRX8888, the vendor's codes), 4 bytes a pixel, or a
 * YUV format, a source of SS_G2D_CONVERT only. SS_G2D_FORMAT_NV16 has one byte of luma a pixel at offset, and a
 * second plane of interleaved chroma pairs, one pair for two pixels, chroma_stride bytes a row, at chroma_offset in
 * the same memory. The packed formats (SS_G2D_FORMAT_YUYV to SS_G2D_FORMAT_VYUY) have one plane of 2 bytes a pixel,
 * each 4 bytes holding two pixels' luma and their chroma pair. chroma_offset and chroma_stride are zero for an RGB or
 * packed surface. Offsets and strides are multiples of 4. */
struct ss_g2d_surface {
    uint64_t base;
    uint32_t format, reserved0;
    uint64_t offset;
    uint32_t width, height, stride, reserved;
    uint64_t chroma_offset;
    uint32_t chroma_stride, reserved1;
};
/* The vendor's YUV422UVC_V1U1V0U0 (sunxi-g2d.h): a luma plane and a plane of chroma pairs. The vendor names the bytes
 * of a 32-bit word from the most significant, as in ARGB8888, whose bytes are B, G, R, A in memory; read that way the
 * chroma plane holds U0, V0, U1, V1 in memory, the NV16 order. Board stage 7 measures the order
 * (docs/g2d-os.md#camera-frame-conversion). */
#define SS_G2D_FORMAT_NV16 UINT32_C(0x24)
/* NV12 has even width and height. Its interleaved Cb, Cr plane uses the same
 * byte order as NV16 with one row per two luma rows. Both planes must fit
 * disjointly in one allocation. For packed HEVC output set both strides to
 * width and chroma_offset to offset + width * height. */
#define SS_G2D_FORMAT_NV12 UINT32_C(0x28)
/* Planar 4:2:0 with even width and height. Y starts at offset. Cb starts at chroma_offset after Y.
 * Cr immediately follows Cb. Both chroma planes have height/2 rows of width/2 bytes at chroma_stride.
 * For packed active JPEG output set stride = width, chroma_offset = offset + width * height and
 * chroma_stride = width / 2. The four-byte pitch rule then requires a multiple of eight pixels per row. */
#define SS_G2D_FORMAT_YU12 UINT32_C(0x2a)
/* The packed 4:2:2 formats of USB cameras, named by their bytes in memory: the vendor's IYUV422_V0Y1U0Y0 to
 * IYUV422_Y1U0Y0V0 (sunxi-g2d.h), read from the most significant byte as above. Board stage 10 measures the order
 * (docs/g2d-os.md#packed-conversion-stage). */
#define SS_G2D_FORMAT_YUYV UINT32_C(0x20)
#define SS_G2D_FORMAT_UYVY UINT32_C(0x21)
#define SS_G2D_FORMAT_YVYU UINT32_C(0x22)
#define SS_G2D_FORMAT_VYUY UINT32_C(0x23)
enum { SS_G2D_FILL = 1, SS_G2D_BLIT = 2, SS_G2D_ROTATE = 3, SS_G2D_CONVERT = 4 };
enum { SS_G2D_FLIP_H = 1, SS_G2D_FLIP_V = 2 };
/* The colour space of a YUV source: ITU-R BT.601 or BT.709, with luma in 16..235 (limited) or 0..255 (full). The
 * RGB output is always full range, 0..255. */
enum { SS_G2D_CSC_BT601_LIMITED = 1, SS_G2D_CSC_BT601_FULL = 2, SS_G2D_CSC_BT709_LIMITED = 3,
       SS_G2D_CSC_BT709_FULL = 4 };
/* One operation. The rest of the output is unchanged. From submission until
 * completion or fault drain, the application must leave the source bytes and
 * every 64-byte cache line intersecting the output rectangle unwritten.
 * Fill and blit rectangles can span up to 2048 pixels per axis on larger surfaces.
 * - Fill writes color (ARGB, 32 bits) to the w by h rectangle at dx, dy of an ARGB8888 output; source, sx and sy are
 *   zero.
 * - Blit copies the w by h rectangle at sx, sy of the source to dx, dy of the output, converting from the source's
 *   format to the output's. Each surface has its own width, height and stride. The rectangles may share
 *   an allocation. Results are undefined if they overlap. color is zero.
 *   A source pixel whose alpha byte is 0 is written as 0x00000000. Use a blit where alpha is coverage. What a
 *   conversion writes to an X byte (formats 4 to 7) is not yet established on the board.
 * - Rotate copies the w by h rectangle at sx, sy of the source to dx, dy of the output through the rotate module
 *   (docs/g2d-os.md#rotate-module). Rotate clockwise by degrees (0, 90, 180 or 270), then apply flip in the
 *   output rectangle. SS_G2D_FLIP_H reverses columns and SS_G2D_FLIP_V reverses rows. For a 90-degree turn
 *   with SS_G2D_FLIP_H, source pixel (x, y) maps to (y, x) relative to the rectangle origins.
 *   The source and output share a format but each has its own width, height and stride.
 *   The rectangle can span up to 4096 pixels per axis. The output size is h by w for 90 and 270 degrees. The output stride
 *   is a multiple of 8 bytes. color is zero, and the result is undefined where the two rectangles share memory.
 *   Every pixel is copied exactly, its alpha byte included: a rotate at 0 degrees is the exact copy, for camera
 *   frames and packed sensor data.
 * - Convert reads the w by h rectangle at sx, sy of a YUV source, converts it from the colour space csc
 *   (SS_G2D_CSC_*) to the output's RGB order, and scales it to the ow by oh rectangle at dx, dy of the output
 *   (docs/g2d-os.md#camera-frame-conversion). Each axis allows up to 7680 input and 2048 output pixels
 *   with an output/input ratio from 1/16 to 32. sx is even. A packed source's w is even and at most 2048,
 *   and its downscale ratio must be below 16 in both directions. NV12 and YU12 also require even sy.
 *   The output must be disjoint from each source plane and from the full YU12 span.
 *   color, degrees and flip are zero.
 * degrees and flip are zero for a fill and a blit; ow, oh and csc are zero for every operation but a convert. */
struct ss_g2d_job {
    uint32_t op, color;
    struct ss_g2d_surface source, output;
    uint32_t sx, sy, dx, dy, w, h, degrees, flip;
    uint32_t ow, oh, csc, reserved;
};
#define SS_G2D_DONE_MAGIC UINT32_C(0x44443247) /* "G2DD" */
/* The record of one operation. Times are system-counter ticks. */
struct ss_g2d_done {
    uint32_t magic, bytes;
    uint32_t rcq_status;       /* G2D 0x24 read by the interrupt handler before it acknowledged task end */
    uint32_t reset_word;       /* G2D 0x08 read by the handler before its mixer reset pulse */
    uint32_t status_after;     /* G2D 0x24 read by the owner after the handler */
    uint32_t irq_count;        /* G2D interrupts taken since the open */
    uint32_t iommu_scan;       /* 1: no IOMMU fault for master 10 after the operation */
    uint32_t output_iova;      /* device address of the output surface's first byte */
    uint32_t iommu_attached;   /* 1: this operation attached master 10 (the open's first operation) */
    /* At the first attach, before any write, also when it refused: ENABLE, INT_STATUS, L1 and L2 status of bank 0 then
     * bank 1, and the micro bypass of USB (master 0) and G2D (master 10). */
    uint32_t iommu_bank_words[8];
    uint32_t iommu_bypass[2];
    uint32_t iommu_fault[10];      /* master 10's fault record (a733_iommu_owner_fault order) */
    /* The IOMMU owner's first failure (step, register offset, value read back), its last refusal (1 clock lease, 2
     * entry state), and interrupts taken with no operation armed. */
    uint32_t iommu_fault_step, iommu_fault_word, iommu_fault_read, iommu_refused, stray_interrupts;
    /* Read by the owner after the handler: G2D 0x28 (RCQ update) and 0x100 (mixer control). */
    uint32_t update_after, mixer_after;
    /* After this operation's attach, IOMMU bank 0 and bank 1 prefetch words (0x0390002c, 0x0391002c); 0 when this
     * operation made no attach, all ones when the read was refused. */
    uint32_t iommu_prefetch[2];
    uint32_t source_iova;      /* device address of the source surface's first byte; 0 for a fill */
    /* G2D 0x24 read by the owner before the launch, after it acknowledged task end. Bit 2 (cfg_finish) is sticky: it
     * reads set after a job and a write of one does not clear it. */
    uint32_t status_launch;
    uint64_t submit_ticks, launch_ticks, irq_ticks, done_ticks;
    uint64_t attach_us;            /* time the IOMMU attach took, 0 when no attach was made */
    uint64_t surface_physical, directory_physical;
    /* A rotate: ROT_CTL (G2D + 0x28000) read back before the start bit, and read by the owner after the handler;
     * ROT_INT read by the handler before it acknowledged the finish, and by the owner after; ROT_TIMEOUT after the
     * operation (recorded only). All 0 for a fill or a blit. */
    uint32_t rot_ctl, rot_ctl_after, rot_int, rot_int_after, rot_timeout;
    /* Finishes of the block the operation did not start (the mixer during a rotate, the rotator during a fill or a
     * blit): each is masked at its block and counted (include/a733_g2d_irq.h); the first one's status word. */
    uint32_t stray_finishes, stray_word, reserved;
};
SS_STATIC_ASSERT(sizeof(struct ss_g2d_done) == 248 && offsetof(struct ss_g2d_done, submit_ticks) == 160,
               "apps/g2d-check/host.py decodes this layout");
/* Run one operation on the open engine and wait for its completion interrupt; done receives the record. */
int ss_g2d_run(const struct ss_g2d_job *job, struct ss_g2d_done *done);
/* Absolute system-counter microseconds. Zero asks for no deadline of the job's own: the job runs until it completes or a stop ends the OS run (the run has
 * no time bound). */
int ss_g2d_run_until(const struct ss_g2d_job *,struct ss_g2d_done *,uint64_t deadline_us);
/* Power, clock and reset the engine (the vendor's g2d_open order) and read its identity. */
int ss_g2d_open(struct ss_g2d_info *info);
int ss_g2d_open_until(struct ss_g2d_info *,uint64_t deadline_us);
/* Gate and reset the engine (the vendor's g2d_release order). The DE_SYS reset is asserted only when the DE and DI
 * gates read closed. The power domain stays on. */
int ss_g2d_close(struct ss_g2d_closed *closed);
/* Return 1 with the fault step and value, 0 if none, or -1 without the service. */
int ss_g2d_fault(uint32_t *step, uint32_t *value);
#ifdef __cplusplus
}
#endif
#endif
