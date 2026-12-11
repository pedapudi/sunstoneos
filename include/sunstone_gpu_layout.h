/* SPDX-License-Identifier: MIT */
#ifndef SUNSTONE_GPU_LAYOUT_H
#define SUNSTONE_GPU_LAYOUT_H
/* General GPU compute operand layout and conversion SDK helpers for
 * SunstoneOS on the PowerVR BXM-4-64 MC1 (BVNC 36.56.104.183).
 *
 * Design summary (docs/designs/gpu-compute-layout.md):
 * - Converts source operands (FP32, int16, int8) once at load or registration
 *   time into native GPU lanes: 32-bit float (F32), 32-bit signed integer
 *   (I32), or packed IEEE-754 binary16 pairs (F16_PACKED, two halfs per
 *   32-bit word).
 * - Pre-tiles weights and activations to the shaders' register-block and
 *   64-byte SLC cache-line geometry, padding rows, columns, reduction depth,
 *   and spatial halos once so shader inner loops have no bounds checks, no
 *   byte/halfword unpacking, and constant pointer advances.
 * - Freestanding C11 with caller-provided buffers (no heap allocation).
 *   Safe on the host (x86-64) and inside SunstoneOS EL0 applications (AArch64).
 */
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
#define SS_GPU_STATIC_ASSERT static_assert
extern "C" {
#else
#define SS_GPU_STATIC_ASSERT _Static_assert
#endif

/* BXM-4-64 MC1 (36.56.104.183) hardware-derived tiling constants:
 * - 1 cluster, 16 ALU pipelines, 2 FP32 FMAD phases/pipeline at 1008 MHz
 *   (32.256 GMAC/s FP32 peak, 64.512 GMAC/s FP16 peak, 16.128 GMAC/s INT32
 *   phase-0 peak), 512-bit (64-byte) SLC cache line, 16.32 GB/s DRAM peak.
 * - 32-lane hardware task = 8x4 workgroup; each lane holds a 4x4 output
 *   micro-tile (16 independent accumulators for dual-issue pairing and
 *   8-group recurrence spacing).
 * - One 4x4 32-bit micro-panel or 4x8 FP16 micro-panel is exactly 64 bytes
 *   (one 16-word nir_dma_ld_pco(16, ...) burst = one SLC cache line). */
enum {
    SS_GPU_WG_X = 8u,
    SS_GPU_WG_Y = 4u,
    SS_GPU_WG_LANES = 32u,

    SS_GPU_LANE_TILE_M = 4u,
    SS_GPU_LANE_TILE_N = 4u,
    SS_GPU_WG_TILE_M = SS_GPU_WG_Y * SS_GPU_LANE_TILE_M, /* 16 rows */
    SS_GPU_WG_TILE_N = SS_GPU_WG_X * SS_GPU_LANE_TILE_N, /* 32 cols */

    /* Direct pre-tiled ld.16 micro-panel depth and unrolled inner-loop K block. */
    SS_GPU_PANEL_K_32 = 4u,    /* 4x4 words = 64 B per panel (F32 / I32) */
    SS_GPU_PANEL_K_16 = 8u,    /* 8x4 halfs = 64 B per panel (F16_PACKED) */
    SS_GPU_BLOCK_K = 16u,      /* 4 panels (32-bit) or 2 panels (FP16) per loop step */
    SS_GPU_PANEL_BYTES = 64u,

    /* Cooperative local-memory GEMM tiles (256-384 common-store words). */
    SS_GPU_LMEM_TILE_M = 16u,
    SS_GPU_LMEM_TILE_N = 32u,
    SS_GPU_LMEM_TILE_K = 8u,
    SS_GPU_LMEM_32_TILE_M = 32u,
    SS_GPU_LMEM_32_TILE_N = 32u,
    SS_GPU_LMEM_32_F32_BLOCK_K = 8u,  /* K=8 cooperative stage (512 local words) */
    SS_GPU_LMEM_32_F16_BLOCK_K = 16u, /* K=16 cooperative stage (512 local words) */

    /* Direct Conv2D channel blocking. */
    SS_GPU_CONV_CIN_BLOCK_32 = 4u,
    SS_GPU_CONV_CIN_BLOCK_16 = 8u,
    SS_GPU_CONV_LMEM_CIN_BLOCK_32 = 8u,  /* K=8 cooperative 32-bit stage (16x32x8) */
    SS_GPU_CONV_LMEM_CIN_BLOCK_16 = 8u,  /* K=8 cooperative FP16 stage (16x32x8) */

    /* Elementwise and reduction alignment (lanes * vector width). */
    SS_GPU_ELEMWISE_LANES_STEP_32 = 256u, /* 32 lanes * 8 F32/I32 elements */
    SS_GPU_ELEMWISE_LANES_STEP_16 = 512u, /* 32 lanes * 16 FP16 elements */
    SS_GPU_REDUCE_CHUNK = 128u,           /* 32 lanes * 4 elements per step */

    /* Exact accumulation chunk bounds (K elements before wide reduction). */
    SS_GPU_I16_I8_EXACT_CHUNK_K = 496u,   /* 31 * 16: 496 * 32768 * 128 < 2^31 */
    SS_GPU_I8_I8_F32_CHUNK_K = 1024u,     /* 64 * 16: 1024 * 128 * 128 = 2^24 */
};

/* Target GPU operand layout format. */
enum ss_gpu_layout_format {
    SS_GPU_LAYOUT_F32 = 0,               /* Direct pre-tiled 32-bit float (ld.16 panels) */
    SS_GPU_LAYOUT_I32 = 1,               /* Direct pre-tiled 32-bit signed int (ld.16 panels) */
    SS_GPU_LAYOUT_F16_PACKED = 2,        /* Direct pre-tiled packed binary16 pairs (ld.16) */
    SS_GPU_LAYOUT_LMEM_F32 = 3,          /* Cooperative local-memory 16x32x8 FP32 tiles */
    SS_GPU_LAYOUT_LMEM_32X32_F32 = 4,    /* Cooperative local-memory 32x32 (4x8/lane) FP32 */
    SS_GPU_LAYOUT_LMEM_32X32_F16_PACKED = 5, /* Cooperative local-memory 32x32 packed FP16 */
    SS_GPU_LAYOUT_LMEM_16X32_F16_PACKED = 6, /* Cooperative local-memory 16x32 packed FP16 / exact i8 */
    SS_GPU_LAYOUT_LMEM_16X32_I32 = 7,    /* Cooperative local-memory 16x32 exact int32 */
};

/* Source operand element type accepted by conversion helpers. */
enum ss_gpu_src_type {
    SS_GPU_SRC_F32 = 0,
    SS_GPU_SRC_I16 = 1,
    SS_GPU_SRC_I8 = 2,
    SS_GPU_SRC_I32 = 3,
};

/* Reduction operator for padding identity fill. */
enum ss_gpu_reduce_op {
    SS_GPU_REDUCE_SUM = 0,
    SS_GPU_REDUCE_MAX = 1,
};

/* Status codes returned by all layout planning and packing functions. */
enum ss_gpu_layout_status {
    SS_GPU_LAYOUT_OK = 0,
    SS_GPU_LAYOUT_INVALID = -1,
    SS_GPU_LAYOUT_TOO_SMALL = -2,
    SS_GPU_LAYOUT_OVERFLOW = -3,
};

/* -------------------------------------------------------------------------
 * IEEE-754 binary16 software conversions (round-to-nearest-even, freestanding).
 * ------------------------------------------------------------------------- */
uint16_t ss_gpu_f32_to_f16(float value);
float ss_gpu_f16_to_f32(uint16_t bits);
uint32_t ss_gpu_pack_f16x2(float lo, float hi);

/* -------------------------------------------------------------------------
 * GEMM: C[M, N] = A[M, K] * B^T[K, N] (or B[K, N])
 *
 * Pre-tiled ld.16 layout (F32 and I32):
 *   A_tiled: [m_blk = M_pad/4][k_blk = K_pad/4][k_sub = 0..3][m_sub = 0..3]
 *   B_tiled: [n_blk = N_pad/4][k_blk = K_pad/4][k_sub = 0..3][n_sub = 0..3]
 *   M_pad = align(M, 16), N_pad = align(N, 32), K_pad = align(K, 16).
 *   Each (blk, k_blk) panel is 16 words = 64 bytes = 1 SLC cache line.
 *
 * Pre-tiled ld.16 / ld.4 layout (F16_PACKED):
 *   A_tiled: [m_blk = M_pad/4][k_blk = K_pad/8][k_sub = 0..7][m_pair = 0..1]
 *   B_tiled: [n_blk = N_pad/4][k_blk = K_pad/8][k_sub = 0..7][n_pair = 0..1]
 *   Each uint32 word holds two adjacent M (or N) half-floats at the same k:
 *   low 16 bits = even row/col, high 16 bits = odd row/col.
 *   Each (blk, k_blk) panel is 16 words = 64 bytes = 1 SLC cache line.
 *   Also supports exact int8 x int8 -> int64 (all int8 values are exact in
 *   binary16; fastest measured FP16 and exact-int8 GEMM format).
 *
 * Cooperative local-memory layouts (coalesced ld.4, zero ld.16):
 *   LMEM_F32 / LMEM_16X32_I32 (16x32 WG, 4x4/lane, 384 local words):
 *     A_lmem: [m_wg = M_pad/16][kt8 = K_pad/8][k_sub = 0..7][m_sub = 0..15]
 *     B_lmem: [n_wg = N_pad/32][kt8 = K_pad/8][k_sub = 0..7][n_sub = 0..31]
 *   LMEM_32X32_F32 (32x32 WG, 4x8/lane, 256 local words, K_pad = align(K, 16)):
 *     A_lmem: [m_wg = M_pad/32][kt4 = K_pad/4][k_sub = 0..3][m_sub = 0..31]
 *     B_lmem: [n_wg = N_pad/32][kt4 = K_pad/4][k_sub = 0..3][n_sub = 0..31]
 *   LMEM_32X32_F16_PACKED (32x32 WG, 4x8/lane, 256 local words, K_pad = align(K, 32)):
 *     A_lmem: [m_wg = M_pad/32][kt8 = K_pad/8][k_pair = 0..3][m_grp = 0..7][4 uint32]
 *     B_lmem: [n_wg = N_pad/32][kt8 = K_pad/8][k_sub = 0..7][n_grp8 = 0..3][4 uint32]
 *   LMEM_16X32_F16_PACKED (16x32 WG, 4x4/lane, 384 local words, K_pad = align(K, 16)):
 *     A_lmem: [m_wg = M_pad/16][kt16 = K_pad/16][k_pair = 0..7][m_grp = 0..3][4 uint32]
 *     B_lmem: [n_wg = N_pad/32][kt16 = K_pad/16][k_pair = 0..7][n_grp = 0..7][4 uint32]
 *     Also exact for int8 x int8 -> int64 (all int8 values are exact in binary16).
 * ------------------------------------------------------------------------- */

/* Wire-format argument tail placed after bindings 1..2 (A_tiled, B_tiled)
 * in struct gpu_queue_job.arguments for all GEMM shaders. */
struct ss_gpu_gemm_args {
    uint32_t m;
    uint32_t n;
    uint32_t k_blocks;         /* K_pad / 16 (ld.16) or K_pad / 8 (LMEM_F32) */
    uint32_t out_stride_bytes; /* byte stride between consecutive output rows */
};
SS_GPU_STATIC_ASSERT(sizeof(struct ss_gpu_gemm_args) == 16, "gemm args size");

struct ss_gpu_gemm_layout {
    uint32_t m, n, k;
    uint32_t m_pad, n_pad, k_pad;
    uint32_t k_blocks;
    uint32_t groups_x, groups_y;
    uint32_t out_elem_bytes;
    uint32_t out_stride_bytes;
    enum ss_gpu_layout_format format;
    size_t a_bytes;
    size_t b_bytes;
    size_t out_bytes;
    struct ss_gpu_gemm_args args;
};

/* Plan GEMM buffers, padding, workgroup grid, and shader arguments.
 * exact_i64_output: nonzero for 8-byte int64 output (exact I32 or exact I8-in-F32
 * kernels), zero for 4-byte float output. */
int ss_gpu_gemm_plan(uint32_t m, uint32_t n, uint32_t k,
                     enum ss_gpu_layout_format format,
                     int exact_i64_output,
                     struct ss_gpu_gemm_layout *out);

/* Convert and pre-tile row-major activation matrix A[M, K] into dst.
 * src_row_stride_elems must be >= K (pass K for packed row-major).
 * scale is applied before F32/F16 conversion (pass 1.0f for unscaled; ignored for I32). */
int ss_gpu_gemm_pack_a(const struct ss_gpu_gemm_layout *plan,
                       enum ss_gpu_src_type src_type,
                       const void *src,
                       uint32_t src_row_stride_elems,
                       float scale,
                       void *dst,
                       size_t dst_bytes);

/* Convert and pre-tile weight matrix B into dst.
 * If b_transposed_nk != 0, src is B[N, K] with row stride src_stride_elems >= K.
 * If b_transposed_nk == 0, src is B[K, N] with row stride src_stride_elems >= N. */
int ss_gpu_gemm_pack_b(const struct ss_gpu_gemm_layout *plan,
                       enum ss_gpu_src_type src_type,
                       const void *src,
                       uint32_t src_stride_elems,
                       int b_transposed_nk,
                       float scale,
                       void *dst,
                       size_t dst_bytes);

/* -------------------------------------------------------------------------
 * Convolution (2D and 1D):
 *   Input  X: NHWC layout [H_in, W_in, C_in]
 *   Filter W: OHWI layout [C_out, K_h, K_w, C_in]
 *   Output Y: NHWC layout [H_out, W_out, C_out]
 *
 * Direct tiled layout (zero halo checks, constant strides):
 *   X_direct: padded [H_pad, W_pad, C_in_pad] in native F32, I32, or packed F16
 *     (for F16_PACKED, adjacent C_in pairs are packed per uint32).
 *   W_direct: [C_out_pad/4][K_h][K_w][C_in_pad/B][B_cin][4_cout] where
 *     B = 4 (F32/I32, 64 B per 4x4 panel) or B = 8 (F16_PACKED, 64 B per 8x4 panel).
 *
 * Fused im2col-to-GEMM layout:
 *   Lowers X directly into GEMM A_tiled (M = H_out*W_out, K = Kh*Kw*Cin) and
 *   W into GEMM B_tiled (N = C_out, K = Kh*Kw*Cin) for dispatch on GEMM kernels.
 * ------------------------------------------------------------------------- */

struct ss_gpu_conv2d_desc {
    uint32_t h_in, w_in, c_in, c_out;
    uint32_t kh, kw;
    uint32_t stride_h, stride_w;
    uint32_t pad_h, pad_w;
    uint32_t dil_h, dil_w;
};

/* Helper for 1D convolution (L_in x C_in -> L_out x C_out) as H=1 Conv2D. */
static inline struct ss_gpu_conv2d_desc ss_gpu_conv1d_desc(
    uint32_t l_in, uint32_t c_in, uint32_t c_out,
    uint32_t kw, uint32_t stride, uint32_t pad, uint32_t dilation)
{
    struct ss_gpu_conv2d_desc d = {
        .h_in = 1u, .w_in = l_in, .c_in = c_in, .c_out = c_out,
        .kh = 1u, .kw = kw,
        .stride_h = 1u, .stride_w = stride,
        .pad_h = 0u, .pad_w = pad,
        .dil_h = 1u, .dil_w = dilation,
    };
    return d;
}

/* Wire-format argument tail placed after bindings 1..2 (X_direct, W_direct)
 * in struct gpu_queue_job.arguments for direct Conv2D shaders. */
struct ss_gpu_conv2d_args {
    uint32_t h_out, w_out, c_out, out_stride_bytes;
    uint32_t kh, kw, c_in_blocks, x_row_bytes;
    uint32_t x_col_bytes, stride_h_bytes, stride_w_bytes, dil_h_bytes;
    uint32_t dil_w_bytes, w_tap_bytes, w_nblk_bytes, reserved;
};
SS_GPU_STATIC_ASSERT(sizeof(struct ss_gpu_conv2d_args) == 64, "conv2d args size");

struct ss_gpu_conv2d_layout {
    struct ss_gpu_conv2d_desc desc;
    enum ss_gpu_layout_format format;
    uint32_t h_out, w_out, m_out;
    uint32_t h_pad, w_pad, c_in_pad, c_out_pad;
    uint32_t c_in_blocks;
    uint32_t groups_x, groups_y;
    uint32_t out_elem_bytes;
    uint32_t out_stride_bytes;
    size_t input_direct_bytes;
    size_t filter_direct_bytes;
    size_t out_bytes;
    struct ss_gpu_conv2d_args args;
    struct ss_gpu_gemm_layout gemm; /* equivalent implicit-GEMM plan */
};

int ss_gpu_conv2d_plan(const struct ss_gpu_conv2d_desc *desc,
                       enum ss_gpu_layout_format format,
                       int exact_i64_output,
                       struct ss_gpu_conv2d_layout *out);

/* Convert and pre-pad NHWC input for direct Conv2D shaders. */
int ss_gpu_conv2d_pack_input_direct(const struct ss_gpu_conv2d_layout *plan,
                                    enum ss_gpu_src_type src_type,
                                    const void *src_hwc,
                                    float scale,
                                    void *dst,
                                    size_t dst_bytes);

/* Convert and pre-tile OHWI filter for direct Conv2D shaders (done once at load). */
int ss_gpu_conv2d_pack_filter_direct(const struct ss_gpu_conv2d_layout *plan,
                                     enum ss_gpu_src_type src_type,
                                     const void *src_ohwi,
                                     float scale,
                                     void *dst,
                                     size_t dst_bytes);

/* Single-pass fused im2col + conversion + GEMM pre-tiling for GEMM shaders. */
int ss_gpu_conv2d_pack_input_gemm(const struct ss_gpu_conv2d_layout *plan,
                                  enum ss_gpu_src_type src_type,
                                  const void *src_hwc,
                                  float scale,
                                  void *dst,
                                  size_t dst_bytes);

/* Pre-tile OHWI filter into GEMM B_tiled format for GEMM shaders. */
int ss_gpu_conv2d_pack_filter_gemm(const struct ss_gpu_conv2d_layout *plan,
                                   enum ss_gpu_src_type src_type,
                                   const void *src_ohwi,
                                   float scale,
                                   void *dst,
                                   size_t dst_bytes);

/* -------------------------------------------------------------------------
 * Elementwise: 1D/ND contiguous vector-aligned padded layout
 *   y[i] = a[i] * x[i] + b[i] (or general unary/binary/ternary ops)
 *   count padded once to 256 (32 lanes * 8 F32/I32) or 512 (32 lanes * 16 F16).
 * ------------------------------------------------------------------------- */

struct ss_gpu_elemwise_args {
    uint32_t count;
    uint32_t count_pad;
    uint32_t groups_x;
    uint32_t reserved;
};
SS_GPU_STATIC_ASSERT(sizeof(struct ss_gpu_elemwise_args) == 16, "elemwise args size");

struct ss_gpu_elemwise_layout {
    uint32_t count, count_pad, groups_x;
    enum ss_gpu_layout_format format;
    size_t buffer_bytes;
    struct ss_gpu_elemwise_args args;
};

int ss_gpu_elemwise_plan(uint32_t count,
                         enum ss_gpu_layout_format format,
                         struct ss_gpu_elemwise_layout *out);

int ss_gpu_elemwise_pack(const struct ss_gpu_elemwise_layout *plan,
                         enum ss_gpu_src_type src_type,
                         const void *src,
                         float scale,
                         void *dst,
                         size_t dst_bytes);

int ss_gpu_elemwise_unpack_f32(const struct ss_gpu_elemwise_layout *plan,
                               const void *src,
                               float *dst,
                               size_t dst_bytes);

/* -------------------------------------------------------------------------
 * Reductions: row-wise padded layout (rows x cols -> rows)
 *   cols padded once to a multiple of 128 (32 lanes * 4 elements per step)
 *   with identity fill: 0 for SUM, -FLT_MAX / -65504.0f / INT32_MIN for MAX.
 * ------------------------------------------------------------------------- */

struct ss_gpu_reduce_args {
    uint32_t rows;
    uint32_t cols;
    uint32_t chunks128;      /* cols_pad / 128 */
    uint32_t row_stride_bytes;
};
SS_GPU_STATIC_ASSERT(sizeof(struct ss_gpu_reduce_args) == 16, "reduce args size");

struct ss_gpu_reduce_layout {
    uint32_t rows, cols, cols_pad, chunks128;
    uint32_t groups_x, groups_y;
    enum ss_gpu_layout_format format;
    enum ss_gpu_reduce_op op;
    size_t input_bytes;
    size_t output_bytes;
    struct ss_gpu_reduce_args args;
};

int ss_gpu_reduce_plan(uint32_t rows, uint32_t cols,
                       enum ss_gpu_layout_format format,
                       enum ss_gpu_reduce_op op,
                       struct ss_gpu_reduce_layout *out);

int ss_gpu_reduce_pack(const struct ss_gpu_reduce_layout *plan,
                       enum ss_gpu_src_type src_type,
                       const void *src,
                       uint32_t src_row_stride_elems,
                       float scale,
                       void *dst,
                       size_t dst_bytes);

#ifdef __cplusplus
}
#endif
#endif /* SUNSTONE_GPU_LAYOUT_H */
