/* SPDX-License-Identifier: MIT */
#include "sunstone_gpu_layout.h"

#include <limits.h>

static void zero_bytes(void *dst, size_t n)
{
    unsigned char *p = (unsigned char *)dst;
    for (size_t i = 0; i < n; ++i)
        p[i] = 0u;
}

static void copy_bytes(void *dst, const void *src, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    for (size_t i = 0; i < n; ++i)
        d[i] = s[i];
}

static uint32_t f32_to_bits(float v)
{
    union { float f; uint32_t u; } x;
    x.f = v;
    return x.u;
}

static float bits_to_f32(uint32_t u)
{
    union { float f; uint32_t u; } x;
    x.u = u;
    return x.f;
}

static int align_up_u32(uint32_t value, uint32_t align, uint32_t *out)
{
    uint32_t rem;
    if (!align)
        return 0;
    rem = value % align;
    if (!rem) {
        *out = value;
        return 1;
    }
    if (value > UINT32_MAX - (align - rem))
        return 0;
    *out = value + (align - rem);
    return 1;
}

static int mul_size(size_t a, size_t b, size_t *out)
{
    if (a && b > SIZE_MAX / a)
        return 0;
    *out = a * b;
    return 1;
}

static int mul_u32(uint32_t a, uint32_t b, uint32_t *out)
{
    uint64_t p = (uint64_t)a * (uint64_t)b;
    if (p > UINT32_MAX)
        return 0;
    *out = (uint32_t)p;
    return 1;
}

/* -------------------------------------------------------------------------
 * IEEE-754 binary16 software conversion (round-to-nearest-even).
 * ------------------------------------------------------------------------- */
uint16_t ss_gpu_f32_to_f16(float value)
{
    uint32_t bits = f32_to_bits(value);
    uint32_t sign, exp, mant;
    sign = (bits >> 16) & 0x8000u;
    exp = (bits >> 23) & 0xffu;
    mant = bits & 0x7fffffu;

    if (exp == 0xffu) {
        if (!mant)
            return (uint16_t)(sign | 0x7c00u); /* Inf */
        uint32_t nan_payload = mant >> 13;
        return (uint16_t)(sign | 0x7e00u | (nan_payload ? nan_payload : 1u));
    }

    int32_t half_exp = (int32_t)exp - 127 + 15;
    if (half_exp >= 31)
        return (uint16_t)(sign | 0x7c00u); /* Overflow to Inf */

    if (half_exp <= 0) {
        if (half_exp < -10)
            return (uint16_t)sign; /* Underflow to signed zero */
        uint32_t sig = mant | 0x800000u;
        uint32_t shift = (uint32_t)(14 - half_exp);
        uint32_t half_mant = sig >> shift;
        uint32_t rem = sig & ((UINT32_C(1) << shift) - 1u);
        uint32_t halfway = UINT32_C(1) << (shift - 1u);
        if (rem > halfway || (rem == halfway && (half_mant & 1u)))
            ++half_mant;
        return (uint16_t)(sign | half_mant);
    }

    uint32_t round_bits = mant & 0x1fffu;
    uint32_t half_mant = mant >> 13;
    if (round_bits > 0x1000u || (round_bits == 0x1000u && (half_mant & 1u))) {
        ++half_mant;
        if (half_mant == 0x400u) {
            half_mant = 0;
            ++half_exp;
            if (half_exp >= 31)
                return (uint16_t)(sign | 0x7c00u);
        }
    }
    return (uint16_t)(sign | ((uint32_t)half_exp << 10) | half_mant);
}

float ss_gpu_f16_to_f32(uint16_t h)
{
    uint32_t sign = (uint32_t)(h & 0x8000u) << 16;
    uint32_t exp = (h >> 10) & 0x1fu;
    uint32_t mant = h & 0x3ffu;
    uint32_t out;

    if (exp == 0u) {
        if (mant == 0u) {
            out = sign;
        } else {
            uint32_t e = 127u - 14u;
            while ((mant & 0x400u) == 0u) {
                mant <<= 1;
                --e;
            }
            mant &= 0x3ffu;
            out = sign | (e << 23) | (mant << 13);
        }
    } else if (exp == 0x1fu) {
        out = sign | 0x7f800000u | (mant << 13);
    } else {
        out = sign | ((exp + (127u - 15u)) << 23) | (mant << 13);
    }

    return bits_to_f32(out);
}

uint32_t ss_gpu_pack_f16x2(float lo, float hi)
{
    return (uint32_t)ss_gpu_f32_to_f16(lo) | ((uint32_t)ss_gpu_f32_to_f16(hi) << 16);
}

static int valid_src_type(enum ss_gpu_src_type t)
{
    return t == SS_GPU_SRC_F32 || t == SS_GPU_SRC_I16 ||
           t == SS_GPU_SRC_I8 || t == SS_GPU_SRC_I32;
}

static int valid_format(enum ss_gpu_layout_format fmt)
{
    return fmt == SS_GPU_LAYOUT_F32 || fmt == SS_GPU_LAYOUT_I32 ||
           fmt == SS_GPU_LAYOUT_F16_PACKED || fmt == SS_GPU_LAYOUT_LMEM_F32;
}

static float read_src_f32(enum ss_gpu_src_type src_type, const void *src, size_t index, float scale)
{
    switch (src_type) {
    case SS_GPU_SRC_F32: return ((const float *)src)[index] * scale;
    case SS_GPU_SRC_I16: return (float)((const int16_t *)src)[index] * scale;
    case SS_GPU_SRC_I8:  return (float)((const int8_t *)src)[index] * scale;
    case SS_GPU_SRC_I32: return (float)((const int32_t *)src)[index] * scale;
    }
    return 0.0f;
}

static int32_t read_src_i32(enum ss_gpu_src_type src_type, const void *src, size_t index)
{
    switch (src_type) {
    case SS_GPU_SRC_I16: return (int32_t)((const int16_t *)src)[index];
    case SS_GPU_SRC_I8:  return (int32_t)((const int8_t *)src)[index];
    case SS_GPU_SRC_I32: return ((const int32_t *)src)[index];
    case SS_GPU_SRC_F32: return (int32_t)((const float *)src)[index];
    }
    return 0;
}

/* -------------------------------------------------------------------------
 * GEMM
 * ------------------------------------------------------------------------- */
int ss_gpu_gemm_plan(uint32_t m, uint32_t n, uint32_t k,
                     enum ss_gpu_layout_format format,
                     int exact_i64_output,
                     struct ss_gpu_gemm_layout *out)
{
    if (!out || !m || !n || !k || !valid_format(format))
        return SS_GPU_LAYOUT_INVALID;
    if (format == SS_GPU_LAYOUT_I32 && !exact_i64_output)
        return SS_GPU_LAYOUT_INVALID;
    if ((format == SS_GPU_LAYOUT_F16_PACKED || format == SS_GPU_LAYOUT_LMEM_F32) &&
        exact_i64_output)
        return SS_GPU_LAYOUT_INVALID;

    uint32_t m_pad, n_pad, k_pad;
    uint32_t k_align = (format == SS_GPU_LAYOUT_LMEM_F32) ? SS_GPU_LMEM_TILE_K : SS_GPU_BLOCK_K;
    if (!align_up_u32(m, SS_GPU_WG_TILE_M, &m_pad) ||
        !align_up_u32(n, SS_GPU_WG_TILE_N, &n_pad) ||
        !align_up_u32(k, k_align, &k_pad))
        return SS_GPU_LAYOUT_OVERFLOW;

    size_t elem_bytes = (format == SS_GPU_LAYOUT_F16_PACKED) ? 2u : 4u;
    size_t a_elems, b_elems, a_bytes, b_bytes, out_bytes;
    uint32_t out_elem_bytes = exact_i64_output ? 8u : 4u;
    uint32_t out_stride_bytes;
    if (!mul_size(m_pad, k_pad, &a_elems) || !mul_size(a_elems, elem_bytes, &a_bytes) ||
        !mul_size(n_pad, k_pad, &b_elems) || !mul_size(b_elems, elem_bytes, &b_bytes) ||
        !mul_u32(n, out_elem_bytes, &out_stride_bytes) ||
        !mul_size(m, out_stride_bytes, &out_bytes))
        return SS_GPU_LAYOUT_OVERFLOW;

    /* Ensure panel byte offsets fit in 32-bit shader arithmetic (uadd64_32). */
    if (a_bytes > UINT32_MAX || b_bytes > UINT32_MAX || out_bytes > UINT32_MAX)
        return SS_GPU_LAYOUT_OVERFLOW;

    zero_bytes(out, sizeof(*out));
    out->m = m;
    out->n = n;
    out->k = k;
    out->m_pad = m_pad;
    out->n_pad = n_pad;
    out->k_pad = k_pad;
    out->k_blocks = k_pad / k_align;
    out->groups_x = n_pad / SS_GPU_WG_TILE_N;
    out->groups_y = m_pad / SS_GPU_WG_TILE_M;
    out->out_elem_bytes = out_elem_bytes;
    out->out_stride_bytes = out_stride_bytes;
    out->format = format;
    out->a_bytes = a_bytes;
    out->b_bytes = b_bytes;
    out->out_bytes = out_bytes;
    out->args.m = m;
    out->args.n = n;
    out->args.k_blocks = out->k_blocks;
    out->args.out_stride_bytes = out_stride_bytes;
    return SS_GPU_LAYOUT_OK;
}

static int pack_gemm_panel(uint32_t rows, uint32_t cols_k,
                           uint32_t rows_pad, uint32_t k_pad,
                           enum ss_gpu_layout_format format,
                           enum ss_gpu_src_type src_type,
                           const void *src,
                           uint32_t src_stride,
                           int src_is_row_by_k,
                           uint32_t lmem_wg_rows,
                           float scale,
                           void *dst,
                           size_t dst_bytes)
{
    size_t elem_bytes = (format == SS_GPU_LAYOUT_F16_PACKED) ? 2u : 4u;
    size_t need = (size_t)rows_pad * (size_t)k_pad * elem_bytes;
    if (dst_bytes < need)
        return SS_GPU_LAYOUT_TOO_SMALL;
    zero_bytes(dst, need);

    if (format == SS_GPU_LAYOUT_F32) {
        float *out = (float *)dst;
        uint32_t row_blocks = rows_pad / 4u;
        uint32_t k_panels = k_pad / 4u;
        for (uint32_t rb = 0; rb < row_blocks; ++rb) {
            for (uint32_t kp = 0; kp < k_panels; ++kp) {
                float *panel = out + ((size_t)rb * k_panels + kp) * 16u;
                for (uint32_t ks = 0; ks < 4u; ++ks) {
                    uint32_t k = kp * 4u + ks;
                    if (k >= cols_k)
                        continue;
                    for (uint32_t rs = 0; rs < 4u; ++rs) {
                        uint32_t r = rb * 4u + rs;
                        if (r >= rows)
                            continue;
                        size_t idx = src_is_row_by_k
                            ? (size_t)r * src_stride + k
                            : (size_t)k * src_stride + r;
                        panel[ks * 4u + rs] = read_src_f32(src_type, src, idx, scale);
                    }
                }
            }
        }
        return SS_GPU_LAYOUT_OK;
    }

    if (format == SS_GPU_LAYOUT_I32) {
        int32_t *out = (int32_t *)dst;
        uint32_t row_blocks = rows_pad / 4u;
        uint32_t k_panels = k_pad / 4u;
        for (uint32_t rb = 0; rb < row_blocks; ++rb) {
            for (uint32_t kp = 0; kp < k_panels; ++kp) {
                int32_t *panel = out + ((size_t)rb * k_panels + kp) * 16u;
                for (uint32_t ks = 0; ks < 4u; ++ks) {
                    uint32_t k = kp * 4u + ks;
                    if (k >= cols_k)
                        continue;
                    for (uint32_t rs = 0; rs < 4u; ++rs) {
                        uint32_t r = rb * 4u + rs;
                        if (r >= rows)
                            continue;
                        size_t idx = src_is_row_by_k
                            ? (size_t)r * src_stride + k
                            : (size_t)k * src_stride + r;
                        panel[ks * 4u + rs] = read_src_i32(src_type, src, idx);
                    }
                }
            }
        }
        return SS_GPU_LAYOUT_OK;
    }

    if (format == SS_GPU_LAYOUT_F16_PACKED) {
        uint32_t *out = (uint32_t *)dst;
        uint32_t row_blocks = rows_pad / 4u;
        uint32_t k_panels = k_pad / 8u;
        for (uint32_t rb = 0; rb < row_blocks; ++rb) {
            for (uint32_t kp = 0; kp < k_panels; ++kp) {
                uint32_t *panel = out + ((size_t)rb * k_panels + kp) * 16u;
                for (uint32_t ks = 0; ks < 8u; ++ks) {
                    uint32_t k = kp * 8u + ks;
                    if (k >= cols_k)
                        continue;
                    for (uint32_t pair = 0; pair < 2u; ++pair) {
                        uint32_t r0 = rb * 4u + pair * 2u;
                        uint32_t r1 = r0 + 1u;
                        float v0 = 0.0f, v1 = 0.0f;
                        if (r0 < rows) {
                            size_t idx0 = src_is_row_by_k
                                ? (size_t)r0 * src_stride + k
                                : (size_t)k * src_stride + r0;
                            v0 = read_src_f32(src_type, src, idx0, scale);
                        }
                        if (r1 < rows) {
                            size_t idx1 = src_is_row_by_k
                                ? (size_t)r1 * src_stride + k
                                : (size_t)k * src_stride + r1;
                            v1 = read_src_f32(src_type, src, idx1, scale);
                        }
                        panel[ks * 2u + pair] = ss_gpu_pack_f16x2(v0, v1);
                    }
                }
            }
        }
        return SS_GPU_LAYOUT_OK;
    }

    /* SS_GPU_LAYOUT_LMEM_F32: [row_wg = rows_pad/wg_rows][k_tile = k_pad/8][8][wg_rows] */
    {
        float *out = (float *)dst;
        uint32_t row_wgs = rows_pad / lmem_wg_rows;
        uint32_t k_tiles = k_pad / SS_GPU_LMEM_TILE_K;
        size_t tile_elems = (size_t)SS_GPU_LMEM_TILE_K * lmem_wg_rows;
        for (uint32_t wg = 0; wg < row_wgs; ++wg) {
            for (uint32_t kt = 0; kt < k_tiles; ++kt) {
                float *tile = out + ((size_t)wg * k_tiles + kt) * tile_elems;
                for (uint32_t ks = 0; ks < SS_GPU_LMEM_TILE_K; ++ks) {
                    uint32_t k = kt * SS_GPU_LMEM_TILE_K + ks;
                    if (k >= cols_k)
                        continue;
                    for (uint32_t rs = 0; rs < lmem_wg_rows; ++rs) {
                        uint32_t r = wg * lmem_wg_rows + rs;
                        if (r >= rows)
                            continue;
                        size_t idx = src_is_row_by_k
                            ? (size_t)r * src_stride + k
                            : (size_t)k * src_stride + r;
                        tile[(size_t)ks * lmem_wg_rows + rs] =
                            read_src_f32(src_type, src, idx, scale);
                    }
                }
            }
        }
        return SS_GPU_LAYOUT_OK;
    }
}

int ss_gpu_gemm_pack_a(const struct ss_gpu_gemm_layout *plan,
                       enum ss_gpu_src_type src_type,
                       const void *src,
                       uint32_t src_row_stride_elems,
                       float scale,
                       void *dst,
                       size_t dst_bytes)
{
    if (!plan || !src || !dst || !valid_format(plan->format) ||
        !valid_src_type(src_type) || src_row_stride_elems < plan->k)
        return SS_GPU_LAYOUT_INVALID;
    return pack_gemm_panel(plan->m, plan->k, plan->m_pad, plan->k_pad,
                           plan->format, src_type, src, src_row_stride_elems, 1,
                           SS_GPU_LMEM_TILE_M, scale, dst, dst_bytes);
}

int ss_gpu_gemm_pack_b(const struct ss_gpu_gemm_layout *plan,
                       enum ss_gpu_src_type src_type,
                       const void *src,
                       uint32_t src_stride_elems,
                       int b_transposed_nk,
                       float scale,
                       void *dst,
                       size_t dst_bytes)
{
    if (!plan || !src || !dst || !valid_format(plan->format) || !valid_src_type(src_type))
        return SS_GPU_LAYOUT_INVALID;
    uint32_t min_stride = b_transposed_nk ? plan->k : plan->n;
    if (src_stride_elems < min_stride)
        return SS_GPU_LAYOUT_INVALID;
    return pack_gemm_panel(plan->n, plan->k, plan->n_pad, plan->k_pad,
                           plan->format, src_type, src, src_stride_elems,
                           b_transposed_nk ? 1 : 0, SS_GPU_LMEM_TILE_N,
                           scale, dst, dst_bytes);
}

/* -------------------------------------------------------------------------
 * Convolution (2D and 1D)
 * ------------------------------------------------------------------------- */
int ss_gpu_conv2d_plan(const struct ss_gpu_conv2d_desc *desc,
                       enum ss_gpu_layout_format format,
                       int exact_i64_output,
                       struct ss_gpu_conv2d_layout *out)
{
    if (!desc || !out || !valid_format(format))
        return SS_GPU_LAYOUT_INVALID;
    if (format == SS_GPU_LAYOUT_LMEM_F32)
        return SS_GPU_LAYOUT_INVALID; /* Use GEMM LMEM path via implicit GEMM */
    if (format == SS_GPU_LAYOUT_I32 && !exact_i64_output)
        return SS_GPU_LAYOUT_INVALID;
    if (format == SS_GPU_LAYOUT_F16_PACKED && exact_i64_output)
        return SS_GPU_LAYOUT_INVALID;
    if (!desc->h_in || !desc->w_in || !desc->c_in || !desc->c_out ||
        !desc->kh || !desc->kw || !desc->stride_h || !desc->stride_w ||
        !desc->dil_h || !desc->dil_w)
        return SS_GPU_LAYOUT_INVALID;

    uint64_t h_pad64 = (uint64_t)desc->h_in + 2u * (uint64_t)desc->pad_h;
    uint64_t w_pad64 = (uint64_t)desc->w_in + 2u * (uint64_t)desc->pad_w;
    uint64_t eff_kh = (uint64_t)(desc->kh - 1u) * desc->dil_h + 1u;
    uint64_t eff_kw = (uint64_t)(desc->kw - 1u) * desc->dil_w + 1u;
    if (h_pad64 > UINT32_MAX || w_pad64 > UINT32_MAX ||
        eff_kh > h_pad64 || eff_kw > w_pad64)
        return SS_GPU_LAYOUT_INVALID;

    uint32_t h_pad = (uint32_t)h_pad64;
    uint32_t w_pad = (uint32_t)w_pad64;
    uint32_t h_out = (uint32_t)((h_pad64 - eff_kh) / desc->stride_h + 1u);
    uint32_t w_out = (uint32_t)((w_pad64 - eff_kw) / desc->stride_w + 1u);
    uint32_t m_out, khw, k_gemm;
    if (!mul_u32(h_out, w_out, &m_out) ||
        !mul_u32(desc->kh, desc->kw, &khw) ||
        !mul_u32(khw, desc->c_in, &k_gemm))
        return SS_GPU_LAYOUT_OVERFLOW;

    uint32_t cin_block = (format == SS_GPU_LAYOUT_F16_PACKED)
        ? SS_GPU_CONV_CIN_BLOCK_16 : SS_GPU_CONV_CIN_BLOCK_32;
    uint32_t c_in_pad, c_out_pad, m_pad;
    if (!align_up_u32(desc->c_in, cin_block, &c_in_pad) ||
        !align_up_u32(desc->c_out, SS_GPU_WG_TILE_N, &c_out_pad) ||
        !align_up_u32(m_out, SS_GPU_WG_TILE_M, &m_pad))
        return SS_GPU_LAYOUT_OVERFLOW;

    size_t elem_bytes = (format == SS_GPU_LAYOUT_F16_PACKED) ? 2u : 4u;
    uint32_t out_elem_bytes = exact_i64_output ? 8u : 4u;
    uint32_t x_col_bytes, x_row_bytes, stride_h_bytes, stride_w_bytes;
    uint32_t dil_h_bytes, dil_w_bytes, w_tap_bytes, w_nblk_bytes, out_stride_bytes;
    size_t input_direct_bytes, filter_direct_bytes, out_bytes;

    if (!mul_u32(c_in_pad, (uint32_t)elem_bytes, &x_col_bytes) ||
        !mul_u32(w_pad, x_col_bytes, &x_row_bytes) ||
        !mul_u32(desc->stride_h, x_row_bytes, &stride_h_bytes) ||
        !mul_u32(desc->stride_w, x_col_bytes, &stride_w_bytes) ||
        !mul_u32(desc->dil_h, x_row_bytes, &dil_h_bytes) ||
        !mul_u32(desc->dil_w, x_col_bytes, &dil_w_bytes) ||
        !mul_u32(c_in_pad / cin_block, SS_GPU_PANEL_BYTES, &w_tap_bytes) ||
        !mul_u32(khw, w_tap_bytes, &w_nblk_bytes) ||
        !mul_u32(desc->c_out, out_elem_bytes, &out_stride_bytes) ||
        !mul_size(h_pad, x_row_bytes, &input_direct_bytes) ||
        !mul_size(c_out_pad / 4u, w_nblk_bytes, &filter_direct_bytes) ||
        !mul_size(m_out, out_stride_bytes, &out_bytes))
        return SS_GPU_LAYOUT_OVERFLOW;

    if (input_direct_bytes > UINT32_MAX || filter_direct_bytes > UINT32_MAX ||
        out_bytes > UINT32_MAX)
        return SS_GPU_LAYOUT_OVERFLOW;

    struct ss_gpu_gemm_layout gemm;
    int status = ss_gpu_gemm_plan(m_out, desc->c_out, k_gemm, format, exact_i64_output, &gemm);
    if (status != SS_GPU_LAYOUT_OK)
        return status;

    zero_bytes(out, sizeof(*out));
    out->desc = *desc;
    out->format = format;
    out->h_out = h_out;
    out->w_out = w_out;
    out->m_out = m_out;
    out->h_pad = h_pad;
    out->w_pad = w_pad;
    out->c_in_pad = c_in_pad;
    out->c_out_pad = c_out_pad;
    out->c_in_blocks = c_in_pad / cin_block;
    out->groups_x = (format == SS_GPU_LAYOUT_I32)
        ? (c_out_pad / 16u) : (c_out_pad / SS_GPU_WG_TILE_N);
    out->groups_y = m_pad / SS_GPU_WG_TILE_M;
    out->out_elem_bytes = out_elem_bytes;
    out->out_stride_bytes = out_stride_bytes;
    out->input_direct_bytes = input_direct_bytes;
    out->filter_direct_bytes = filter_direct_bytes;
    out->out_bytes = out_bytes;
    out->gemm = gemm;

    out->args.h_out = h_out;
    out->args.w_out = w_out;
    out->args.c_out = desc->c_out;
    out->args.out_stride_bytes = out_stride_bytes;
    out->args.kh = desc->kh;
    out->args.kw = desc->kw;
    out->args.c_in_blocks = out->c_in_blocks;
    out->args.x_row_bytes = x_row_bytes;
    out->args.x_col_bytes = x_col_bytes;
    out->args.stride_h_bytes = stride_h_bytes;
    out->args.stride_w_bytes = stride_w_bytes;
    out->args.dil_h_bytes = dil_h_bytes;
    out->args.dil_w_bytes = dil_w_bytes;
    out->args.w_tap_bytes = w_tap_bytes;
    out->args.w_nblk_bytes = w_nblk_bytes;
    out->args.reserved = 0u;
    return SS_GPU_LAYOUT_OK;
}

int ss_gpu_conv2d_pack_input_direct(const struct ss_gpu_conv2d_layout *plan,
                                    enum ss_gpu_src_type src_type,
                                    const void *src_hwc,
                                    float scale,
                                    void *dst,
                                    size_t dst_bytes)
{
    if (!plan || !src_hwc || !dst || !valid_src_type(src_type))
        return SS_GPU_LAYOUT_INVALID;
    if (dst_bytes < plan->input_direct_bytes)
        return SS_GPU_LAYOUT_TOO_SMALL;
    zero_bytes(dst, plan->input_direct_bytes);

    const struct ss_gpu_conv2d_desc *d = &plan->desc;
    if (plan->format == SS_GPU_LAYOUT_F32) {
        float *out = (float *)dst;
        for (uint32_t h = 0; h < d->h_in; ++h) {
            for (uint32_t w = 0; w < d->w_in; ++w) {
                size_t src_base = ((size_t)h * d->w_in + w) * d->c_in;
                size_t dst_base = ((size_t)(h + d->pad_h) * plan->w_pad + (w + d->pad_w)) * plan->c_in_pad;
                for (uint32_t c = 0; c < d->c_in; ++c)
                    out[dst_base + c] = read_src_f32(src_type, src_hwc, src_base + c, scale);
            }
        }
        return SS_GPU_LAYOUT_OK;
    }

    if (plan->format == SS_GPU_LAYOUT_I32) {
        int32_t *out = (int32_t *)dst;
        for (uint32_t h = 0; h < d->h_in; ++h) {
            for (uint32_t w = 0; w < d->w_in; ++w) {
                size_t src_base = ((size_t)h * d->w_in + w) * d->c_in;
                size_t dst_base = ((size_t)(h + d->pad_h) * plan->w_pad + (w + d->pad_w)) * plan->c_in_pad;
                for (uint32_t c = 0; c < d->c_in; ++c)
                    out[dst_base + c] = read_src_i32(src_type, src_hwc, src_base + c);
            }
        }
        return SS_GPU_LAYOUT_OK;
    }

    if (plan->format == SS_GPU_LAYOUT_F16_PACKED) {
        uint32_t *out = (uint32_t *)dst;
        uint32_t c_words = plan->c_in_pad / 2u;
        for (uint32_t h = 0; h < d->h_in; ++h) {
            for (uint32_t w = 0; w < d->w_in; ++w) {
                size_t src_base = ((size_t)h * d->w_in + w) * d->c_in;
                size_t dst_base = ((size_t)(h + d->pad_h) * plan->w_pad + (w + d->pad_w)) * c_words;
                for (uint32_t cw = 0; cw < c_words; ++cw) {
                    uint32_t c0 = cw * 2u;
                    uint32_t c1 = c0 + 1u;
                    float v0 = (c0 < d->c_in) ? read_src_f32(src_type, src_hwc, src_base + c0, scale) : 0.0f;
                    float v1 = (c1 < d->c_in) ? read_src_f32(src_type, src_hwc, src_base + c1, scale) : 0.0f;
                    out[dst_base + cw] = ss_gpu_pack_f16x2(v0, v1);
                }
            }
        }
        return SS_GPU_LAYOUT_OK;
    }

    return SS_GPU_LAYOUT_INVALID;
}

int ss_gpu_conv2d_pack_filter_direct(const struct ss_gpu_conv2d_layout *plan,
                                     enum ss_gpu_src_type src_type,
                                     const void *src_ohwi,
                                     float scale,
                                     void *dst,
                                     size_t dst_bytes)
{
    if (!plan || !src_ohwi || !dst || !valid_src_type(src_type))
        return SS_GPU_LAYOUT_INVALID;
    if (dst_bytes < plan->filter_direct_bytes)
        return SS_GPU_LAYOUT_TOO_SMALL;
    zero_bytes(dst, plan->filter_direct_bytes);

    const struct ss_gpu_conv2d_desc *d = &plan->desc;
    uint32_t n_blocks = plan->c_out_pad / 4u;
    size_t tap_stride_elems = (size_t)d->kh * d->kw * d->c_in;

    if (plan->format == SS_GPU_LAYOUT_F32) {
        float *out = (float *)dst;
        for (uint32_t nb = 0; nb < n_blocks; ++nb) {
            for (uint32_t kh = 0; kh < d->kh; ++kh) {
                for (uint32_t kw = 0; kw < d->kw; ++kw) {
                    for (uint32_t cb = 0; cb < plan->c_in_blocks; ++cb) {
                        size_t panel_idx = (((size_t)nb * d->kh + kh) * d->kw + kw) * plan->c_in_blocks + cb;
                        float *panel = out + panel_idx * 16u;
                        for (uint32_t cs = 0; cs < 4u; ++cs) {
                            uint32_t ci = cb * 4u + cs;
                            if (ci >= d->c_in)
                                continue;
                            for (uint32_t ns = 0; ns < 4u; ++ns) {
                                uint32_t co = nb * 4u + ns;
                                if (co >= d->c_out)
                                    continue;
                                size_t idx = (size_t)co * tap_stride_elems +
                                    ((size_t)kh * d->kw + kw) * d->c_in + ci;
                                panel[cs * 4u + ns] = read_src_f32(src_type, src_ohwi, idx, scale);
                            }
                        }
                    }
                }
            }
        }
        return SS_GPU_LAYOUT_OK;
    }

    if (plan->format == SS_GPU_LAYOUT_I32) {
        int32_t *out = (int32_t *)dst;
        for (uint32_t nb = 0; nb < n_blocks; ++nb) {
            for (uint32_t kh = 0; kh < d->kh; ++kh) {
                for (uint32_t kw = 0; kw < d->kw; ++kw) {
                    for (uint32_t cb = 0; cb < plan->c_in_blocks; ++cb) {
                        size_t panel_idx = (((size_t)nb * d->kh + kh) * d->kw + kw) * plan->c_in_blocks + cb;
                        int32_t *panel = out + panel_idx * 16u;
                        for (uint32_t cs = 0; cs < 4u; ++cs) {
                            uint32_t ci = cb * 4u + cs;
                            if (ci >= d->c_in)
                                continue;
                            for (uint32_t ns = 0; ns < 4u; ++ns) {
                                uint32_t co = nb * 4u + ns;
                                if (co >= d->c_out)
                                    continue;
                                size_t idx = (size_t)co * tap_stride_elems +
                                    ((size_t)kh * d->kw + kw) * d->c_in + ci;
                                panel[cs * 4u + ns] = read_src_i32(src_type, src_ohwi, idx);
                            }
                        }
                    }
                }
            }
        }
        return SS_GPU_LAYOUT_OK;
    }

    if (plan->format == SS_GPU_LAYOUT_F16_PACKED) {
        uint32_t *out = (uint32_t *)dst;
        for (uint32_t nb = 0; nb < n_blocks; ++nb) {
            for (uint32_t kh = 0; kh < d->kh; ++kh) {
                for (uint32_t kw = 0; kw < d->kw; ++kw) {
                    for (uint32_t cb = 0; cb < plan->c_in_blocks; ++cb) {
                        size_t panel_idx = (((size_t)nb * d->kh + kh) * d->kw + kw) * plan->c_in_blocks + cb;
                        uint32_t *panel = out + panel_idx * 16u;
                        for (uint32_t cs = 0; cs < 8u; ++cs) {
                            uint32_t ci = cb * 8u + cs;
                            if (ci >= d->c_in)
                                continue;
                            for (uint32_t pair = 0; pair < 2u; ++pair) {
                                uint32_t co0 = nb * 4u + pair * 2u;
                                uint32_t co1 = co0 + 1u;
                                float v0 = 0.0f, v1 = 0.0f;
                                if (co0 < d->c_out) {
                                    size_t idx0 = (size_t)co0 * tap_stride_elems +
                                        ((size_t)kh * d->kw + kw) * d->c_in + ci;
                                    v0 = read_src_f32(src_type, src_ohwi, idx0, scale);
                                }
                                if (co1 < d->c_out) {
                                    size_t idx1 = (size_t)co1 * tap_stride_elems +
                                        ((size_t)kh * d->kw + kw) * d->c_in + ci;
                                    v1 = read_src_f32(src_type, src_ohwi, idx1, scale);
                                }
                                panel[cs * 2u + pair] = ss_gpu_pack_f16x2(v0, v1);
                            }
                        }
                    }
                }
            }
        }
        return SS_GPU_LAYOUT_OK;
    }

    return SS_GPU_LAYOUT_INVALID;
}

static int conv2d_sample_coords(const struct ss_gpu_conv2d_layout *plan,
                                uint32_t m_idx, uint32_t k_idx,
                                size_t *src_index_out)
{
    const struct ss_gpu_conv2d_desc *d = &plan->desc;
    if (m_idx >= plan->m_out || k_idx >= plan->gemm.k)
        return 0;
    uint32_t oh = m_idx / plan->w_out;
    uint32_t ow = m_idx % plan->w_out;
    uint32_t ci = k_idx % d->c_in;
    uint32_t tap = k_idx / d->c_in;
    uint32_t kh = tap / d->kw;
    uint32_t kw = tap % d->kw;
    int64_t ih = (int64_t)oh * d->stride_h + (int64_t)kh * d->dil_h - (int64_t)d->pad_h;
    int64_t iw = (int64_t)ow * d->stride_w + (int64_t)kw * d->dil_w - (int64_t)d->pad_w;
    if (ih < 0 || iw < 0 || ih >= (int64_t)d->h_in || iw >= (int64_t)d->w_in)
        return 0;
    *src_index_out = ((size_t)ih * d->w_in + (size_t)iw) * d->c_in + ci;
    return 1;
}

int ss_gpu_conv2d_pack_input_gemm(const struct ss_gpu_conv2d_layout *plan,
                                  enum ss_gpu_src_type src_type,
                                  const void *src_hwc,
                                  float scale,
                                  void *dst,
                                  size_t dst_bytes)
{
    if (!plan || !src_hwc || !dst || !valid_src_type(src_type))
        return SS_GPU_LAYOUT_INVALID;
    const struct ss_gpu_gemm_layout *g = &plan->gemm;
    if (dst_bytes < g->a_bytes)
        return SS_GPU_LAYOUT_TOO_SMALL;
    zero_bytes(dst, g->a_bytes);

    uint32_t m_blocks = g->m_pad / 4u;
    if (g->format == SS_GPU_LAYOUT_F32) {
        float *out = (float *)dst;
        uint32_t k_panels = g->k_pad / 4u;
        for (uint32_t mb = 0; mb < m_blocks; ++mb) {
            for (uint32_t kp = 0; kp < k_panels; ++kp) {
                float *panel = out + ((size_t)mb * k_panels + kp) * 16u;
                for (uint32_t ks = 0; ks < 4u; ++ks) {
                    uint32_t k = kp * 4u + ks;
                    for (uint32_t ms = 0; ms < 4u; ++ms) {
                        size_t idx;
                        if (conv2d_sample_coords(plan, mb * 4u + ms, k, &idx))
                            panel[ks * 4u + ms] = read_src_f32(src_type, src_hwc, idx, scale);
                    }
                }
            }
        }
        return SS_GPU_LAYOUT_OK;
    }

    if (g->format == SS_GPU_LAYOUT_I32) {
        int32_t *out = (int32_t *)dst;
        uint32_t k_panels = g->k_pad / 4u;
        for (uint32_t mb = 0; mb < m_blocks; ++mb) {
            for (uint32_t kp = 0; kp < k_panels; ++kp) {
                int32_t *panel = out + ((size_t)mb * k_panels + kp) * 16u;
                for (uint32_t ks = 0; ks < 4u; ++ks) {
                    uint32_t k = kp * 4u + ks;
                    for (uint32_t ms = 0; ms < 4u; ++ms) {
                        size_t idx;
                        if (conv2d_sample_coords(plan, mb * 4u + ms, k, &idx))
                            panel[ks * 4u + ms] = read_src_i32(src_type, src_hwc, idx);
                    }
                }
            }
        }
        return SS_GPU_LAYOUT_OK;
    }

    if (g->format == SS_GPU_LAYOUT_F16_PACKED) {
        uint32_t *out = (uint32_t *)dst;
        uint32_t k_panels = g->k_pad / 8u;
        for (uint32_t mb = 0; mb < m_blocks; ++mb) {
            for (uint32_t kp = 0; kp < k_panels; ++kp) {
                uint32_t *panel = out + ((size_t)mb * k_panels + kp) * 16u;
                for (uint32_t ks = 0; ks < 8u; ++ks) {
                    uint32_t k = kp * 8u + ks;
                    for (uint32_t pair = 0; pair < 2u; ++pair) {
                        size_t idx0, idx1;
                        float v0 = conv2d_sample_coords(plan, mb * 4u + pair * 2u, k, &idx0)
                            ? read_src_f32(src_type, src_hwc, idx0, scale) : 0.0f;
                        float v1 = conv2d_sample_coords(plan, mb * 4u + pair * 2u + 1u, k, &idx1)
                            ? read_src_f32(src_type, src_hwc, idx1, scale) : 0.0f;
                        panel[ks * 2u + pair] = ss_gpu_pack_f16x2(v0, v1);
                    }
                }
            }
        }
        return SS_GPU_LAYOUT_OK;
    }

    return SS_GPU_LAYOUT_INVALID;
}

int ss_gpu_conv2d_pack_filter_gemm(const struct ss_gpu_conv2d_layout *plan,
                                   enum ss_gpu_src_type src_type,
                                   const void *src_ohwi,
                                   float scale,
                                   void *dst,
                                   size_t dst_bytes)
{
    if (!plan)
        return SS_GPU_LAYOUT_INVALID;
    /* OHWI is already [C_out, Kh*Kw*Cin] = B[N, K] row-major! */
    return ss_gpu_gemm_pack_b(&plan->gemm, src_type, src_ohwi, plan->gemm.k, 1,
                              scale, dst, dst_bytes);
}

/* -------------------------------------------------------------------------
 * Elementwise
 * ------------------------------------------------------------------------- */
int ss_gpu_elemwise_plan(uint32_t count,
                         enum ss_gpu_layout_format format,
                         struct ss_gpu_elemwise_layout *out)
{
    if (!out || !count || !valid_format(format) || format == SS_GPU_LAYOUT_LMEM_F32)
        return SS_GPU_LAYOUT_INVALID;
    uint32_t step = (format == SS_GPU_LAYOUT_F16_PACKED)
        ? SS_GPU_ELEMWISE_LANES_STEP_16 : SS_GPU_ELEMWISE_LANES_STEP_32;
    uint32_t count_pad;
    if (!align_up_u32(count, step, &count_pad))
        return SS_GPU_LAYOUT_OVERFLOW;
    size_t elem_bytes = (format == SS_GPU_LAYOUT_F16_PACKED) ? 2u : 4u;
    size_t bytes;
    if (!mul_size(count_pad, elem_bytes, &bytes) || bytes > UINT32_MAX)
        return SS_GPU_LAYOUT_OVERFLOW;

    zero_bytes(out, sizeof(*out));
    out->count = count;
    out->count_pad = count_pad;
    out->groups_x = count_pad / step;
    out->format = format;
    out->buffer_bytes = bytes;
    out->args.count = count;
    out->args.count_pad = count_pad;
    out->args.groups_x = out->groups_x;
    out->args.reserved = 0u;
    return SS_GPU_LAYOUT_OK;
}

int ss_gpu_elemwise_pack(const struct ss_gpu_elemwise_layout *plan,
                         enum ss_gpu_src_type src_type,
                         const void *src,
                         float scale,
                         void *dst,
                         size_t dst_bytes)
{
    if (!plan || !src || !dst || !valid_src_type(src_type))
        return SS_GPU_LAYOUT_INVALID;
    if (dst_bytes < plan->buffer_bytes)
        return SS_GPU_LAYOUT_TOO_SMALL;
    zero_bytes(dst, plan->buffer_bytes);

    if (plan->format == SS_GPU_LAYOUT_F32) {
        float *out = (float *)dst;
        for (uint32_t i = 0; i < plan->count; ++i)
            out[i] = read_src_f32(src_type, src, i, scale);
        return SS_GPU_LAYOUT_OK;
    }
    if (plan->format == SS_GPU_LAYOUT_I32) {
        int32_t *out = (int32_t *)dst;
        for (uint32_t i = 0; i < plan->count; ++i)
            out[i] = read_src_i32(src_type, src, i);
        return SS_GPU_LAYOUT_OK;
    }
    if (plan->format == SS_GPU_LAYOUT_F16_PACKED) {
        uint32_t *out = (uint32_t *)dst;
        uint32_t words = plan->count_pad / 2u;
        for (uint32_t w = 0; w < words; ++w) {
            uint32_t i0 = w * 2u, i1 = i0 + 1u;
            float v0 = (i0 < plan->count) ? read_src_f32(src_type, src, i0, scale) : 0.0f;
            float v1 = (i1 < plan->count) ? read_src_f32(src_type, src, i1, scale) : 0.0f;
            out[w] = ss_gpu_pack_f16x2(v0, v1);
        }
        return SS_GPU_LAYOUT_OK;
    }
    return SS_GPU_LAYOUT_INVALID;
}

int ss_gpu_elemwise_unpack_f32(const struct ss_gpu_elemwise_layout *plan,
                               const void *src,
                               float *dst,
                               size_t dst_bytes)
{
    if (!plan || !src || !dst)
        return SS_GPU_LAYOUT_INVALID;
    size_t need;
    if (!mul_size(plan->count, sizeof(float), &need))
        return SS_GPU_LAYOUT_OVERFLOW;
    if (dst_bytes < need)
        return SS_GPU_LAYOUT_TOO_SMALL;

    if (plan->format == SS_GPU_LAYOUT_F32) {
        copy_bytes(dst, src, need);
        return SS_GPU_LAYOUT_OK;
    }
    if (plan->format == SS_GPU_LAYOUT_I32) {
        const int32_t *in = (const int32_t *)src;
        for (uint32_t i = 0; i < plan->count; ++i)
            dst[i] = (float)in[i];
        return SS_GPU_LAYOUT_OK;
    }
    if (plan->format == SS_GPU_LAYOUT_F16_PACKED) {
        const uint32_t *in = (const uint32_t *)src;
        for (uint32_t i = 0; i < plan->count; ++i) {
            uint32_t word = in[i >> 1];
            uint16_t h = (uint16_t)((i & 1u) ? (word >> 16) : (word & 0xffffu));
            dst[i] = ss_gpu_f16_to_f32(h);
        }
        return SS_GPU_LAYOUT_OK;
    }
    return SS_GPU_LAYOUT_INVALID;
}

/* -------------------------------------------------------------------------
 * Reductions
 * ------------------------------------------------------------------------- */
int ss_gpu_reduce_plan(uint32_t rows, uint32_t cols,
                       enum ss_gpu_layout_format format,
                       enum ss_gpu_reduce_op op,
                       struct ss_gpu_reduce_layout *out)
{
    if (!out || !rows || !cols || !valid_format(format) || format == SS_GPU_LAYOUT_LMEM_F32)
        return SS_GPU_LAYOUT_INVALID;
    if (op != SS_GPU_REDUCE_SUM && op != SS_GPU_REDUCE_MAX)
        return SS_GPU_LAYOUT_INVALID;

    uint32_t cols_pad;
    if (!align_up_u32(cols, SS_GPU_REDUCE_CHUNK, &cols_pad))
        return SS_GPU_LAYOUT_OVERFLOW;

    size_t elem_bytes = (format == SS_GPU_LAYOUT_F16_PACKED) ? 2u : 4u;
    uint32_t row_stride_bytes;
    size_t input_bytes, output_bytes;
    size_t out_elem = (format == SS_GPU_LAYOUT_I32 && op == SS_GPU_REDUCE_SUM) ? 8u : 4u;
    if (!mul_u32(cols_pad, (uint32_t)elem_bytes, &row_stride_bytes) ||
        !mul_size(rows, row_stride_bytes, &input_bytes) ||
        !mul_size(rows, out_elem, &output_bytes) ||
        input_bytes > UINT32_MAX || output_bytes > UINT32_MAX)
        return SS_GPU_LAYOUT_OVERFLOW;

    zero_bytes(out, sizeof(*out));
    out->rows = rows;
    out->cols = cols;
    out->cols_pad = cols_pad;
    out->chunks128 = cols_pad / SS_GPU_REDUCE_CHUNK;
    out->groups_x = rows;
    out->groups_y = 1u;
    out->format = format;
    out->op = op;
    out->input_bytes = input_bytes;
    out->output_bytes = output_bytes;
    out->args.rows = rows;
    out->args.cols = cols;
    out->args.chunks128 = out->chunks128;
    out->args.row_stride_bytes = row_stride_bytes;
    return SS_GPU_LAYOUT_OK;
}

int ss_gpu_reduce_pack(const struct ss_gpu_reduce_layout *plan,
                       enum ss_gpu_src_type src_type,
                       const void *src,
                       uint32_t src_row_stride_elems,
                       float scale,
                       void *dst,
                       size_t dst_bytes)
{
    if (!plan || !src || !dst || !valid_src_type(src_type) ||
        src_row_stride_elems < plan->cols)
        return SS_GPU_LAYOUT_INVALID;
    if (dst_bytes < plan->input_bytes)
        return SS_GPU_LAYOUT_TOO_SMALL;

    if (plan->format == SS_GPU_LAYOUT_F32) {
        float *out = (float *)dst;
        /* -FLT_MAX for MAX padding identity; 0.0f for SUM. */
        const float pad_val = (plan->op == SS_GPU_REDUCE_MAX) ? -3.402823466e+38f : 0.0f;
        for (uint32_t r = 0; r < plan->rows; ++r) {
            float *row = out + (size_t)r * plan->cols_pad;
            size_t sbase = (size_t)r * src_row_stride_elems;
            for (uint32_t c = 0; c < plan->cols; ++c)
                row[c] = read_src_f32(src_type, src, sbase + c, scale);
            for (uint32_t c = plan->cols; c < plan->cols_pad; ++c)
                row[c] = pad_val;
        }
        return SS_GPU_LAYOUT_OK;
    }

    if (plan->format == SS_GPU_LAYOUT_I32) {
        int32_t *out = (int32_t *)dst;
        const int32_t pad_val = (plan->op == SS_GPU_REDUCE_MAX) ? INT32_MIN : 0;
        for (uint32_t r = 0; r < plan->rows; ++r) {
            int32_t *row = out + (size_t)r * plan->cols_pad;
            size_t sbase = (size_t)r * src_row_stride_elems;
            for (uint32_t c = 0; c < plan->cols; ++c)
                row[c] = read_src_i32(src_type, src, sbase + c);
            for (uint32_t c = plan->cols; c < plan->cols_pad; ++c)
                row[c] = pad_val;
        }
        return SS_GPU_LAYOUT_OK;
    }

    if (plan->format == SS_GPU_LAYOUT_F16_PACKED) {
        uint32_t *out = (uint32_t *)dst;
        const float pad_val = (plan->op == SS_GPU_REDUCE_MAX) ? -65504.0f : 0.0f;
        uint32_t row_words = plan->cols_pad / 2u;
        for (uint32_t r = 0; r < plan->rows; ++r) {
            uint32_t *row = out + (size_t)r * row_words;
            size_t sbase = (size_t)r * src_row_stride_elems;
            for (uint32_t w = 0; w < row_words; ++w) {
                uint32_t c0 = w * 2u, c1 = c0 + 1u;
                float v0 = (c0 < plan->cols) ? read_src_f32(src_type, src, sbase + c0, scale) : pad_val;
                float v1 = (c1 < plan->cols) ? read_src_f32(src_type, src, sbase + c1, scale) : pad_val;
                row[w] = ss_gpu_pack_f16x2(v0, v1);
            }
        }
        return SS_GPU_LAYOUT_OK;
    }

    return SS_GPU_LAYOUT_INVALID;
}
