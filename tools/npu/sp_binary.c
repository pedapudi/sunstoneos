/* Direct packet emulator for stream processor dispatches.
 * Decodes load-state packets, SP program pairs, patches, PWL tables and
 * descriptors directly from the NBG binary without calling the compiler
 * or checking layer names. */
#include "nbg_model.h"
#include "nbg_pointwise.h"
#include "sp.h"
#include "activation.h"
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum {
    SP_BIN_SRAM_BASE = 96 * 1024,
    SP_FMT_NONE = 0,
    SP_FMT_U8,
    SP_FMT_I8,
    SP_FMT_F16,
    SP_FMT_I16,
    SP_FMT_F32
};

struct sp_state {
    uint32_t slot, flags, more, desc_off;
    unsigned pairs;
    uint32_t lo[16], hi[16];
};

struct sp_buf {
    uint8_t *data;
    uint32_t source;
    int32_t index;
    uint64_t base, limit, ring, span;
    uint32_t row_stride, plane_stride;
    unsigned fmt, cell;
};

static uint32_t sp_load_u32(const unsigned char *p)
{
    uint32_t v;
    memcpy(&v, p, sizeof v);
    return v;
}

static uint32_t sp_f32_bits(float f)
{
    uint32_t w;
    memcpy(&w, &f, sizeof w);
    return w;
}

static float sp_bits_f32(uint32_t w)
{
    float f;
    memcpy(&f, &w, sizeof f);
    return f;
}

static int sp_pow2_from_exp(uint32_t exp, int negate, float *out)
{
    if (exp == 0 || exp >= 255u) return 0;
    *out = sp_bits_f32((negate ? 0x80000000u : 0u) | (exp << 23));
    return 1;
}

static int sp_decode_half(uint16_t h, int signed_zero, float *out)
{
    if ((h & 0x7c00u) == 0x7c00u) return 0;
    if (!(h & 0x7c00u)) {
        *out = signed_zero && (h & 0x8000u) ? -0.0f : 0.0f;
        return 1;
    }
    *out = sp_half(h);
    return 1;
}

static unsigned sp_fmt_cell(unsigned fmt)
{
    switch (fmt) {
    case SP_FMT_U8: case SP_FMT_I8: return 1u;
    case SP_FMT_F16: case SP_FMT_I16: return 2u;
    case SP_FMT_F32: return 4u;
    default: return 0u;
    }
}

/* Decode primary input and output scalar formats directly from hardware
 * descriptor words 1, 3, 15, 19 and 20. */
static unsigned sp_decode_in_fmt(const uint32_t d[48])
{
    uint32_t f1 = d[1] & 15u, f3 = d[3] & 7u, f15 = d[15] & 0x380000u;
    if (d[19] >> 31)
        return (f1 == 3u && f3 == 4u && f15 == 0x080000u) ? SP_FMT_F32 : SP_FMT_NONE;
    if (f1 == 5u) return f3 == 4u ? SP_FMT_F16 : SP_FMT_NONE;
    if (f1 == 8u) return f3 == 0u ? SP_FMT_I8 : SP_FMT_NONE;
    if (f1 == 0u && f3 == 0u) {
        if ((f15 & 0x180000u) == 0x180000u) return SP_FMT_I16;
        if ((f15 & 0x180000u) == 0u) return SP_FMT_U8;
    }
    return SP_FMT_NONE;
}

static unsigned sp_decode_out_fmt(const uint32_t d[48])
{
    uint32_t f1 = d[1] & 48u;
    if ((d[20] >> 26) & 1u) return f1 == 0u ? SP_FMT_F32 : SP_FMT_NONE;
    if (f1 == 16u) return (d[15] & 0x200000u) == 0u ? SP_FMT_F16 : SP_FMT_NONE;
    if (f1 == 32u) return (d[15] & 0x200000u) == 0u ? SP_FMT_I8 : SP_FMT_NONE;
    if (f1 == 0u) return (d[15] & 0x200000u) ? SP_FMT_I16 : SP_FMT_U8;
    return SP_FMT_NONE;
}

static unsigned sp_decode_b_fmt(const uint32_t d[48])
{
    uint32_t tag = d[35] >> 26;
    if (tag == 5u) return SP_FMT_F16;
    if (tag == 17u) return SP_FMT_I16;
    if (tag == 33u) return SP_FMT_F32;
    return SP_FMT_NONE;
}

static int sp_reserved_zero(const uint32_t d[48], int allow_b_fields, uint32_t word23)
{
    static const uint8_t always_zero[] = {5, 6, 7, 9, 10, 11, 12, 24, 25, 34};
    for (size_t i = 0; i < sizeof always_zero; ++i)
        if (d[always_zero[i]]) return 0;
    for (unsigned i = 37; i < 48; ++i)
        if (d[i]) return 0;
    if (!allow_b_fields && (d[23] != word23 || d[32] || d[33] || d[36])) return 0;
    return 1;
}

static int sp_valid_cache(const struct nbg_model *m, const uint32_t d[48])
{
    if (!d[13] && !d[14]) return 1;
    return d[13] >= SP_BIN_SRAM_BASE && d[13] <= d[14] &&
           d[14] <= m->header.vip_sram_bytes && !(d[13] & 255u) && !(d[14] & 255u);
}

static int sp_clamp_bounds(const uint32_t d[48], float *lo, float *hi)
{
    *hi = sp_bits_f32(d[29]);
    *lo = sp_bits_f32(d[30]);
    return !__builtin_isnan(*hi) && !__builtin_isnan(*lo) && *lo <= *hi;
}

static uint64_t sp_ring_pos(uint64_t base, uint64_t limit, uint64_t ring, uint64_t off)
{
    uint64_t pos = base + off;
    return ring && pos >= limit ? pos - ring : pos;
}

static int sp_spans_overlap(uint64_t a0, uint64_t a1, uint64_t b0, uint64_t b1)
{
    return a0 < a1 && b0 < b1 && a0 < b1 && b0 < a1;
}

static void sp_buf_extents(const struct sp_buf *b, uint64_t e[4])
{
    if (!b->span) { e[0] = e[1] = e[2] = e[3] = 0; return; }
    int wrap = b->ring && b->base + b->span > b->limit;
    e[0] = b->base;
    e[1] = wrap ? b->limit : b->base + b->span;
    e[2] = wrap ? b->limit - b->ring : 0;
    e[3] = wrap ? b->base + b->span - b->ring : 0;
}

static int sp_bufs_overlap(const struct sp_buf *a, const struct sp_buf *b)
{
    if (!a->data || !b->data || a->source != b->source || a->index != b->index) return 0;
    uint64_t ea[4], eb[4];
    sp_buf_extents(a, ea);
    sp_buf_extents(b, eb);
    return sp_spans_overlap(ea[0], ea[1], eb[0], eb[1]) ||
           sp_spans_overlap(ea[0], ea[1], eb[2], eb[3]) ||
           sp_spans_overlap(ea[2], ea[3], eb[0], eb[1]) ||
           sp_spans_overlap(ea[2], ea[3], eb[2], eb[3]);
}

static int sp_cache_overlaps(const uint32_t d[48], const struct sp_buf *b)
{
    if (!d[13] && !d[14]) return 0;
    if (!b->data || b->source != 8u) return 0;
    if (!b->ring) return sp_spans_overlap(d[13], d[14], b->base, b->base + b->span);
    return sp_spans_overlap(d[13], d[14], b->limit - b->ring, b->limit);
}

static void sp_buf_read(const struct sp_buf *b, uint64_t off, void *dst, unsigned n)
{
    uint64_t pos = sp_ring_pos(b->base, b->limit, b->ring, off);
    if (pos + n <= b->limit) {
        memcpy(dst, b->data + pos, n);
        return;
    }
    uint8_t *out = dst;
    for (unsigned k = 0; k < n; ++k)
        out[k] = b->data[sp_ring_pos(pos, b->limit, b->ring, k)];
}

static void sp_buf_write(const struct sp_buf *b, uint64_t off, const void *src, unsigned n)
{
    uint64_t pos = sp_ring_pos(b->base, b->limit, b->ring, off);
    if (pos + n <= b->limit) {
        memcpy(b->data + pos, src, n);
        return;
    }
    const uint8_t *in = src;
    for (unsigned k = 0; k < n; ++k)
        b->data[sp_ring_pos(pos, b->limit, b->ring, k)] = in[k];
}

static int sp_read_elem(const struct sp_buf *b, uint64_t off, int xz, int signed_zero, float *out)
{
    uint8_t raw[4];
    if (off > b->span || b->cell > b->span - off) return 0;
    sp_buf_read(b, off, raw, b->cell);
    switch (b->fmt) {
    case SP_FMT_U8:
        *out = (float)((int)raw[0] - xz);
        return 1;
    case SP_FMT_I8:
        *out = (float)((int)(int8_t)raw[0] - xz);
        return 1;
    case SP_FMT_F16: {
        uint16_t h;
        memcpy(&h, raw, 2);
        return sp_decode_half(h, signed_zero, out);
    }
    case SP_FMT_I16: {
        int16_t q;
        memcpy(&q, raw, 2);
        *out = (float)q;
        return 1;
    }
    case SP_FMT_F32: {
        float f;
        memcpy(&f, raw, 4);
        if (__builtin_isnan(f)) return 0;
        *out = f;
        return 1;
    }
    default:
        return 0;
    }
}

static int sp_write_elem(const struct sp_buf *b, uint64_t off, float v, int yz_biased)
{
    if (off > b->span || b->cell > b->span - off || __builtin_isnan(v)) return 0;
    uint8_t raw[4];
    switch (b->fmt) {
    case SP_FMT_U8:
    case SP_FMT_I8: {
        if (!__builtin_isfinite(v)) return 0;
        int out_mask = b->fmt == SP_FMT_I8 ? 128 : 0;
        int q = npu_output_code(v) + yz_biased;
        raw[0] = (uint8_t)((q < 0 ? 0 : q > 255 ? 255 : q) ^ out_mask);
        sp_buf_write(b, off, raw, 1);
        return 1;
    }
    case SP_FMT_F16: {
        uint16_t h = sp_narrow(v);
        memcpy(raw, &h, 2);
        sp_buf_write(b, off, raw, 2);
        return 1;
    }
    case SP_FMT_I16: {
        int16_t q = npu_output_code(v);
        memcpy(raw, &q, 2);
        sp_buf_write(b, off, raw, 2);
        return 1;
    }
    case SP_FMT_F32:
        memcpy(raw, &v, 4);
        sp_buf_write(b, off, raw, 4);
        return 1;
    default:
        return 0;
    }
}

static int sp_bind_buf(const struct nbg_model *m, const struct binary_arena *a,
                       const struct nbg_patch *p, const struct nbg_patch *pend,
                       int writable, unsigned fmt, uint32_t w, uint32_t h, uint32_t c,
                       uint32_t row_stride, uint32_t plane_stride,
                       uint64_t ring, uint32_t disabled_word, struct sp_buf *out)
{
    memset(out, 0, sizeof *out);
    unsigned cell = sp_fmt_cell(fmt);
    if (!cell || !w || !h || !c || row_stride < (uint64_t)w * cell) return 0;
    uint64_t tile = (uint64_t)(h - 1u) * row_stride + (uint64_t)w * cell;
    if (c > 1u && plane_stride < tile) return 0;
    uint64_t span = (uint64_t)(c - 1u) * plane_stride + tile;

    struct sh_view view;
    if ((writable && p->source != 2 && p->source != 3 && p->source != 8) ||
        ((p->source == 3 || p->source == 8) && p->index != -1) ||
        !binary_region(m, a, p, &view)) return 0;
    size_t bytes = view.bytes;
    out->data = view.data;
    out->source = p->source;
    out->index = p->index;
    out->base = p->source_offset;
    out->ring = ring;
    out->span = span;
    out->row_stride = row_stride;
    out->plane_stride = plane_stride;
    out->fmt = fmt;
    out->cell = cell;

    if (ring) {
        if (p->source != 8u || pend->source != 8u || pend->index != -1 ||
            pend->source_offset > bytes || ring > pend->source_offset ||
            out->base < pend->source_offset - ring || out->base >= pend->source_offset ||
            span > ring) return 0;
        out->limit = pend->source_offset;
    } else {
        if (pend->source || (disabled_word & 0x03ffffffu) != 0x03ffffffu ||
            out->base > bytes || span > bytes - out->base) return 0;
        out->limit = bytes;
    }
    return 1;
}

/* Parse Vivante LOAD_STATE packets for an SP or pointwise NN dispatch. */
static int sp_decode_state(struct nbg_span state, int expect_program, int is_last,
                           struct sp_state *out)
{
    if (!state.data || state.bytes < 24 || (state.bytes & 3u)) return 0;
    uint32_t words = (uint32_t)(state.bytes / 4);
    uint32_t pos = 0, cur_lo = 0, commit = 0;
    int has_slot = 0, have_lo = 0, has_flags = 0, has_commit = 0, has_desc = 0, has_kick = 0;
    memset(out, 0, sizeof *out);

    while (pos < words) {
        uint32_t cmd = sp_load_u32(state.data + pos * 4);
        ++pos;
        if ((cmd & 0xfc000000u) != 0x08000000u) return 0;
        uint32_t count = (cmd >> 16) & 0x3ffu;
        uint32_t reg = cmd & 0xffffu;
        if (!count || count > words - pos) return 0;
        for (uint32_t k = 0; k < count; ++k) {
            uint32_t r = reg + k;
            uint32_t off = (pos + k) * 4;
            uint32_t val = sp_load_u32(state.data + off);
            switch (r) {
            case 0x0e5bu:
                if (!expect_program || has_slot || out->pairs || val > 255u) return 0;
                out->slot = val;
                has_slot = 1;
                break;
            case 0x0e5cu:
                if (!has_slot || have_lo || out->pairs == 16 || has_desc) return 0;
                cur_lo = val;
                have_lo = 1;
                break;
            case 0x0e5du:
                if (!have_lo) return 0;
                out->lo[out->pairs] = cur_lo;
                out->hi[out->pairs] = val;
                ++out->pairs;
                have_lo = 0;
                break;
            case 0x0e4cu:
                if (has_flags || have_lo) return 0;
                out->flags = val;
                has_flags = 1;
                break;
            case 0x0e5au:
                if (has_commit || have_lo) return 0;
                commit = val;
                has_commit = 1;
                break;
            case 0x0428u:
                if (has_desc || have_lo) return 0;
                out->desc_off = off;
                out->more = val;
                has_desc = 1;
                break;
            case 0x0429u:
                if (has_kick || !has_desc || val) return 0;
                has_kick = 1;
                break;
            default:
                return 0;
            }
        }
        pos += count;
        if (!(count & 1u)) {
            if (pos >= words || sp_load_u32(state.data + pos * 4)) return 0;
            ++pos;
        }
    }
    if (have_lo || !has_flags || !has_commit || !has_desc || commit != 0x00451440u) return 0;
    if (expect_program ? (!has_slot || out->pairs < 4) : (has_slot || out->pairs != 0)) return 0;
    if (out->flags != 0x0493e040u && out->flags != 0x04b3e040u && out->flags != 0x04b3f040u) return 0;
    return (out->more == 0 && has_kick) || (out->more == 1 && !has_kick && !is_last);
}

static int sp_patch_cmd_ok(const struct nbg_patch *p, uint32_t desc_off)
{
    return p->kind == 0 && !p->source && !p->index && !p->source_offset &&
           p->destination == desc_off && p->transformed == 1 &&
           !p->high_destination && !p->high_mask && !p->destination_base;
}

static int sp_patch_meta_ok(const struct nbg_patch *p)
{
    return p->kind == 1 && !p->high_destination && !p->high_mask && !p->destination_base;
}

/* General Vivante SP 1027-word piecewise-linear table evaluation.
 * Word 1024 top byte encodes: bit 5 = SE5M15 (1) vs SE8M12 (0),
 * bit 4 = signed input (1) vs unsigned (0), bits 3:0 = exponent bits. */
static int sp_pwl_unpack(uint32_t raw, int se5m15, float *out)
{
    if (raw >> 21) return 0;
    if (se5m15) {
        *out = activation_unpack(raw);
        return 1;
    }
    uint32_t w = raw << 11;
    if ((w & 0x7f800000u) == 0x7f800000u) return 0;
    *out = sp_bits_f32(w);
    return 1;
}

static int sp_pwl_validate(struct nbg_span table, uint32_t words[ACT_WORDS])
{
    if (!table.data || table.bytes != 4u * ACT_WORDS) return 0;
    for (unsigned i = 0; i < ACT_WORDS; ++i)
        words[i] = sp_load_u32(table.data + 4u * i);
    uint32_t tag = words[1024] >> 24;
    uint32_t exp_bits = tag & 15u;
    int is_signed = (tag >> 4) & 1;
    int se5m15 = (tag >> 5) & 1;
    if ((tag >> 6) || exp_bits < 2u || exp_bits > 8u) return 0;
    unsigned total_bits = is_signed ? 9u : 10u;
    if (exp_bits >= total_bits) return 0;
    for (unsigned i = 0; i < 1024u; ++i) {
        float tmp;
        if (!sp_pwl_unpack(words[i], se5m15, &tmp)) return 0;
    }
    return 1;
}

static int sp_pwl_eval(const uint32_t table[ACT_WORDS], float x, float *out)
{
    if (!__builtin_isfinite(x)) return 0;
    uint32_t tag = table[1024] >> 24;
    uint32_t exp_bits = tag & 15u;
    int is_signed = (tag >> 4) & 1;
    int se5m15 = (tag >> 5) & 1;
    uint32_t frac_bits = (is_signed ? 9u : 10u) - exp_bits;
    uint32_t half_exp = 1u << (exp_bits - 1u);
    uint32_t min_exp = 128u - half_exp;
    uint32_t max_exp = 128u + half_exp - 1u;

    /* SP PWL setup drops the low 8 bits before indexing/interpolation. */
    uint32_t u = sp_f32_bits(x) & ~255u;
    uint32_t sign = u >> 31;
    uint32_t exp = (u >> 23) & 255u;
    if (!is_signed && sign && (u & 0x7fffffffu)) return 0;

    float slope0 = sp_bits_f32((table[1024] & 0x00ffffffu) << 8);
    float slope1 = sp_bits_f32((table[1025] & 0x00ffffffu) << 8);
    float slope2 = sp_bits_f32((table[1026] & 0x00ffffffu) << 8);
    uint32_t mag_mask = is_signed ? 511u : 1023u;
    uint32_t base = (is_signed && sign) ? 512u : 0u;
    uint32_t min_idx = half_exp << frac_bits;
    uint32_t max_idx = min_idx - 1u;
    float qx = sp_bits_f32(u);

    if (exp < min_exp) {
        float y0;
        if (!sp_pwl_unpack(table[base + min_idx], se5m15, &y0)) return 0;
        float x_edge = sp_bits_f32((is_signed ? (sign << 31) : 0u) | (min_exp << 23));
        float sl = is_signed ? slope2 : slope1;
        *out = sl == 0.0f ? y0 : y0 + (qx - x_edge) * sl;
        return !__builtin_isnan(*out);
    }

    uint32_t shift = 23u - frac_bits;
    uint32_t idx = (u >> shift) & mag_mask;
    uint32_t rem = u & ((1u << shift) - 1u);

    if (exp > max_exp || (idx == max_idx && rem != 0u)) {
        float y0;
        if (!sp_pwl_unpack(table[base + max_idx], se5m15, &y0)) return 0;
        float sl = (is_signed && sign) ? slope1 : slope0;
        if (sl == 0.0f || !__builtin_isfinite(sl)) {
            *out = y0;
            return 1;
        }
        uint32_t x_max_bits = (is_signed ? (sign << 31) : 0u) | (max_exp << 23) |
                              (((1u << frac_bits) - 1u) << shift);
        *out = y0 + (qx - sp_bits_f32(x_max_bits)) * sl;
        return !__builtin_isnan(*out);
    }

    float a, b;
    if (!sp_pwl_unpack(table[base + idx], se5m15, &a)) return 0;
    if (!rem) {
        *out = a;
        return 1;
    }
    if (!sp_pwl_unpack(table[base + ((idx + 1u) & mag_mask)], se5m15, &b)) return 0;
    float frac = (float)rem / (float)(1u << shift);
    *out = a + (b - a) * frac;
    return !__builtin_isnan(*out);
}

/* Built-in SP hardware Sigmoid (SETUP=2) and Tanh (SETUP=3) PWL units. */
static int sp_builtin_sigmoid(float x, float *out)
{
    if (!__builtin_isfinite(x)) return 0;
    uint32_t u = sp_f32_bits(x) & ~255u;
    int neg = (int)(u >> 31);
    float mag = sp_bits_f32(u & 0x7fffffffu);
    if (mag < 0x1p-7f) {
        *out = 0.5f + sp_bits_f32(u) * 0.25f;
        return 1;
    }
    if (mag >= 16.0f) {
        *out = neg ? 0.0f : 1.0f;
        return 1;
    }
    uint32_t step = 1u << 18;
    uint32_t lo_bits = (u & 0x7fffffffu) & ~(step - 1u);
    uint32_t hi_bits = lo_bits + step;
    double ea = activation_decay((double)sp_bits_f32(lo_bits));
    double eb = activation_decay((double)sp_bits_f32(hi_bits));
    float a = activation_unpack(activation_pack((float)((neg ? ea : 1.0) / (1.0 + ea))));
    float b = activation_unpack(activation_pack((float)((neg ? eb : 1.0) / (1.0 + eb))));
    float frac = (float)(u & (step - 1u)) * 0x1p-18f;
    *out = a + (b - a) * frac;
    return 1;
}

static int sp_builtin_tanh(float x, float *out)
{
    if (!__builtin_isfinite(x)) return 0;
    uint32_t u = sp_f32_bits(x) & ~255u;
    int neg = (int)(u >> 31);
    float mag = sp_bits_f32(u & 0x7fffffffu);
    if (mag < 0x1p-15f) {
        *out = sp_bits_f32(u);
        return 1;
    }
    if (mag >= 16.0f) {
        *out = neg ? -1.0f : 1.0f;
        return 1;
    }
    uint32_t step = 1u << 18;
    uint32_t lo_bits = (u & 0x7fffffffu) & ~(step - 1u);
    uint32_t hi_bits = lo_bits + step;
    double ea = activation_decay(2.0 * (double)sp_bits_f32(lo_bits));
    double eb = activation_decay(2.0 * (double)sp_bits_f32(hi_bits));
    float a = activation_unpack(activation_pack((float)((1.0 - ea) / (1.0 + ea))));
    float b = activation_unpack(activation_pack((float)((1.0 - eb) / (1.0 + eb))));
    float frac = (float)(u & (step - 1u)) * 0x1p-18f;
    float y = a + (b - a) * frac;
    *out = neg ? -y : y;
    return 1;
}

/* Classify a decoded SP microcode program into a known hardware kernel. */
enum sp_kernel {
    SP_K_UNKNOWN = 0,
    SP_K_BYTE_LUT,
    SP_K_CONVERT,
    SP_K_LEAKY_RELU,
    SP_K_UNARY_PWL,
    SP_K_REDUCE,          /* reduce -> V11 (+ optional copy -> Y) */
    SP_K_MOVE_V11_V12,
    SP_K_SOFTMAX_EXP_SUM,
    SP_K_LOGSOFTMAX_EXP_SUM,
    SP_K_V11_PWL,         /* V11 = pwl(V11) [* scale] */
    SP_K_V11_STORE,       /* Y = scale * V11 */
    SP_K_ROW_MUL_V11,     /* Y = A * V11[row] (Softmax normalize) */
    SP_K_ROW_SUB_V11,     /* Y = scale * (A - V11[row]) (LogSoftmax finalize) */
    SP_K_LSTM_SIG_V11,    /* V11 = sigmoid(scale*A + B) */
    SP_K_LSTM_SIG_V12,    /* V12 = sigmoid(scale*A + B) */
    SP_K_LSTM_MUL_V12,    /* V12 = V12 * (scale*A) */
    SP_K_LSTM_CELL,       /* c = V12 + tanh(scale*A + B)*V11 -> V12, Y */
    SP_K_LSTM_HIDDEN,     /* Y = V11 * tanh(V12) */
    SP_K_ROW_LOAD_V11,    /* sp_row pass 0: V11 = clamp(scale*A) */
    SP_K_ROW_STREAM_MUL,  /* sp_row pass 1: Mul */
    SP_K_ROW_STREAM_ADD,  /* sp_row pass 1: Add/Sub */
    SP_K_BIN_ADD_SUB      /* binary Add/Sub */
};

static enum sp_kernel sp_classify(const struct sp_state *st, uint32_t w)
{
    unsigned n = st->pairs;
    const uint32_t *lo = st->lo, *hi = st->hi;

    /* 1. Byte LUT */
    if (n == 4 && lo[0] == 0x10000u && !hi[0] && lo[1] == 0x909u && !hi[1] &&
        lo[2] == 0x400u && !hi[2] && lo[3] == 0x15621240u && hi[3] == 0x11015u)
        return SP_K_BYTE_LUT;

    /* 2. Unary Convert / Scale / ReLU */
    if (n == 4 && lo[0] == 0x10000u && !hi[0] && lo[1] == 0x303u && !hi[1] &&
        lo[2] == 0x400u && !hi[2] &&
        lo[3] == ((sp_unit(2, 1, 3, 0) << 16) | sp_unit(1, 0, 4, 1)) && !hi[3])
        return SP_K_CONVERT;

    /* 3. FP32 LeakyReLU */
    if (n == 4 && lo[0] == 0x10000u && !hi[0] && lo[1] == 0x303u && !hi[1] &&
        lo[2] == 0x400u && !hi[2] && lo[3] == 0x10211240u && hi[3] == 0x2160u)
        return SP_K_LEAKY_RELU;

    /* 4. Unary PWL Activation (FP32 -> PWL -> FP32) */
    if (n == 5 && lo[0] == 0x20000u && !hi[0] && lo[1] == 0xa05u && !hi[1] &&
        lo[2] == 0x400u && !hi[2] && lo[3] == 0x16251064u && hi[3] == 0x11310u &&
        lo[4] == 0x15ff22ffu && hi[4] == 0x1430u)
        return SP_K_UNARY_PWL;

    /* 5. Reduction -> V11 (Sum/Mean/Max/Min, plus LogSoftmax pass 0 copy+max) */
    if (n == 4 && lo[0] == 0x10000u && !hi[0] && !lo[1] && !hi[1] && !hi[2] && !hi[3]) {
        if ((lo[2] == 0x15000410u || lo[2] == 0x35000410u) && (lo[3] & 0xffffu) == 0u) {
            uint32_t u = lo[3] >> 16;
            uint32_t uop = u >> 12, udst = (u >> 8) & 15u, ua = (u >> 4) & 15u, ub = u & 15u;
            if ((uop == 1u || uop == 2u) && udst == 15u &&
                ((ua == 3u && ub == 0u) || (ua == 0u && ub == 3u)))
                return SP_K_REDUCE;
        }
        if (lo[2] == 0x35000010u && lo[3] == 0x20030000u)
            return SP_K_REDUCE;
    }

    /* 6. Vector Move V11 -> V12 */
    if (n == 4 && lo[0] == 0x10000u && hi[0] == 0x40000u && !lo[1] && !hi[1] &&
        lo[2] == 0x28u && !hi[2] && !lo[3] && hi[3] == 0x1cb0u)
        return SP_K_MOVE_V11_V12;

    /* 7. Softmax ExpSum */
    if (n == 6 && lo[0] == 0x30000u && !hi[0] && lo[1] == 0x1105u && hi[1] == 0x1000100u &&
        lo[2] == 0x15050090u && !hi[2] && lo[3] == 0x123028c2u && !hi[3] &&
        lo[4] == 0x15ff24ffu && hi[4] == 0x11618u && lo[5] == 0x194510a9u && hi[5] == 0x1a60u)
        return SP_K_SOFTMAX_EXP_SUM;

    /* 8. LogSoftmax SubExpSum */
    if (n == 9 && lo[0] == 0x60000u && !hi[0] && lo[1] == 0xe04u && !hi[1] &&
        lo[2] == 0x15040490u && !hi[2] &&
        lo[3] == 0x28c0u && hi[3] == 0x11078u &&
        lo[4] == 0x15ff23ffu && hi[4] == 0x1210u &&
        lo[5] == 0x16351f26u && hi[5] == 0x1980u &&
        lo[6] == 0x28c0u && hi[6] == 0x11098u &&
        lo[7] == 0x15ff23ffu && hi[7] == 0x1410u &&
        lo[8] == 0x16351f46u && hi[8] == 0x1780u)
        return SP_K_LOGSOFTMAX_EXP_SUM;

    /* 9. Vector Unary PWL on V11 (1/x, log(x), or scale * 1/x) */
    if (n == 5 && lo[0] == 0x20000u && hi[0] == 0x40000u && lo[1] == 0x50a00u && !hi[1] &&
        lo[2] == 0x402u && hi[2] == 0x50000u && lo[3] == 0x16251b64u &&
        lo[4] == 0x15ff22ffu &&
        ((hi[3] == 0x1131bu && hi[4] == 0x1430u) || (hi[3] == 0x1181bu && hi[4] == 0x1480u)))
        return SP_K_V11_PWL;
    if (n == 6 && lo[0] == 0x30000u && hi[0] == 0x40000u && lo[1] == 0x40e00u && !hi[1] &&
        lo[2] == 0x402u && hi[2] == 0x50000u && lo[3] == 0x15ff22ffu && hi[3] == 0x1181bu &&
        lo[4] == 0x16251764u && hi[4] == 0x1480u && lo[5] == 0x1b370000u && !hi[5])
        return SP_K_V11_PWL;

    /* 10a. Vector Store (ReduceMean / Reduce writeback) */
    if (n == 4 && lo[0] == 0x10000u && hi[0] == 0x40000u && !lo[1] && !hi[1] &&
        lo[2] == 0x400u && !hi[2] && !hi[3] && (lo[3] & 0xffffu) == 0u) {
        uint32_t u = lo[3] >> 16;
        uint32_t uop = u >> 12, udst = (u >> 8) & 15u, ua = (u >> 4) & 15u, ub = u & 15u;
        if ((uop == 1u || uop == 2u) && udst == 0u &&
            ((ua == 3u && ub == 11u) || (ua == 11u && ub == 3u)))
            return SP_K_V11_STORE;
    }

    /* 10b. Row Broadcast Mul (Softmax normalize: Y = A * V11[row]) */
    if (n == 4 && lo[0] == 0x10000u && !hi[0] && !lo[1] && !hi[1] &&
        lo[2] == 0x440u && !hi[2] && lo[3] == 0x10b00000u && !hi[3])
        return SP_K_ROW_MUL_V11;

    /* 10c. Row Broadcast Sub+Scale (LogSoftmax finalize: Y = scale * (A - V11[row])) */
    if (n == 4 && lo[0] == 0x10000u && !hi[0] && lo[1] == 0x303u && !hi[1] &&
        lo[2] == 0x440u && !hi[2] && lo[3] == 0x103121b0u && !hi[3])
        return SP_K_ROW_SUB_V11;

    /* 11. LSTM Gate / Cell / Hidden ops */
    if (n == 6 && lo[0] == 0x30000u && hi[0] == 0x20000u && !hi[1] &&
        lo[4] == 0x16251a98u && hi[4] == 0x2190au &&
        lo[5] == 0x15ff22ffu && hi[5] == 0x1470u && hi[3] == 0x1710u) {
        if (lo[1] == 0x71400u && lo[2] == 0x410u && hi[2] == 0x70000u && lo[3] == 0x18301b64u)
            return SP_K_LSTM_SIG_V11;
        if (lo[1] == 0x7001400u && lo[2] == 0x420u && hi[2] == 0x7000000u && lo[3] == 0x18301c64u)
            return SP_K_LSTM_SIG_V12;
    }
    if (n == 5 && lo[0] == 0x20000u && !hi[0] && lo[1] == 0x1000300u && hi[1] == 0x2000100u &&
        lo[2] == 0x400u && hi[2] == 0x2000000u &&
        lo[3] == 0x11300000u && !hi[3] && lo[4] == 0x1cc10000u && !hi[4])
        return SP_K_LSTM_MUL_V12;
    if (n == 7 && lo[0] == 0x40000u && hi[0] == 0x20000u &&
        lo[1] == 0x7001e07u && hi[1] == 0x7060605u && lo[2] == 0x400u && hi[2] == 0x8000000u &&
        lo[3] == 0x12301442u && hi[3] == 0x1610u &&
        lo[4] == 0x15411765u && hi[4] == 0x1400u &&
        lo[5] == 0x11ff24ffu && hi[5] == 0x1c90u &&
        lo[6] == 0x187b19c8u && hi[6] == 0x31094u)
        return SP_K_LSTM_CELL;
    if (n == 6 && lo[0] == 0x30000u && hi[0] == 0x60000u &&
        lo[1] == 0xe04u && hi[1] == 0x50004u && lo[2] == 0x400u && !hi[2] &&
        lo[3] == 0x12ff23ffu && hi[3] == 0x3000cu &&
        lo[4] == 0x15321645u && !hi[4] &&
        lo[5] == 0x10b60000u && hi[5] == 0x1410u)
        return SP_K_LSTM_HIDDEN;

    /* 12. sp_row Load V11 + Streaming Mul/Add */
    if (n == 4 && lo[0] == 0x10000u && !hi[0] && !lo[1] && !hi[1] &&
        lo[2] == 0x410u && !hi[2] && lo[3] == (sp_unit(2, 11, 3, 0) << 16) && !hi[3])
        return SP_K_ROW_LOAD_V11;

    if (lo[2] == 0x400u && !hi[2]) {
        if (w <= 16u && n == 7 && lo[0] == ((1u << 16) | 3u) && !hi[0] &&
            !lo[1] && !hi[1] && !lo[3] && hi[3] == sp_unit(1, 2, 11, 0) &&
            !lo[4] && !hi[4] && !lo[5] && !hi[5] &&
            lo[6] == (sp_unit(1, 0, 2, 0) << 16) && !hi[6])
            return SP_K_ROW_STREAM_MUL;
        if (w > 16u && w <= 32u && n == 8 && lo[0] == ((2u << 16) | 3u) && !hi[0] &&
            !lo[1] && !hi[1] && !lo[3] && hi[3] == sp_unit(1, 1, 11, 0) &&
            !lo[4] && hi[4] == sp_unit(1, 2, 11, 0) && !lo[5] && !hi[5] &&
            lo[6] == (sp_unit(1, 0, 1, 0) << 16) && !hi[6] &&
            lo[7] == (sp_unit(1, 0, 2, 0) << 16) && !hi[7])
            return SP_K_ROW_STREAM_MUL;
        if (w > 32u && n == 5 && lo[0] == (2u << 16) && !hi[0] &&
            !lo[1] && !hi[1] &&
            lo[3] == (sp_unit(1, 0, 11, 0) << 16) && hi[3] == sp_unit(1, 11, 11, 0) &&
            !lo[4] && !hi[4])
            return SP_K_ROW_STREAM_MUL;
        if (w <= 16u && n == 5 && lo[0] == ((1u << 16) | 1u) && !hi[0] &&
            lo[1] == (3u | (3u << 8)) && !hi[1] &&
            !lo[3] && hi[3] == sp_unit(1, 2, 11, 0) &&
            lo[4] == ((sp_unit(2, 1, 3, 0) << 16) | sp_unit(1, 0, 2, 1)) && !hi[4])
            return SP_K_ROW_STREAM_ADD;
        if (w > 16u) {
            unsigned cyc = w <= 32u ? 3u : 2u;
            if (n == cyc + 3u && lo[0] == (cyc << 16) && !hi[0] &&
                lo[1] == (1u | ((cyc + 1u) << 8)) && !hi[1] &&
                lo[3] == ((sp_unit(2, 1, 3, 0) << 16) | sp_unit(1, 11, 4, 11)) &&
                hi[3] == sp_unit(1, 2, 11, 0) &&
                lo[4] == sp_unit(1, 0, 2, 1) && !hi[4] &&
                (cyc == 2u || (!lo[5] && !hi[5])))
                return SP_K_ROW_STREAM_ADD;
        }
    }

    /* 13. Binary Pointwise Add / Sub */
    if (n == 6 && lo[0] == 0x00020001u && hi[0] == (1u << 17) &&
        lo[1] == 0x00000603u && !hi[1] && lo[2] == 0x00000400u && !hi[2] &&
        !lo[3] && (hi[3] == 0x4500u || hi[3] == 0x4580u) &&
        lo[4] == 0x21301221u && !hi[4] && lo[5] == 0x12041025u && !hi[5])
        return SP_K_BIN_ADD_SUB;

    return SP_K_UNKNOWN;
}

/* Parse standard SP patches into command, input A (+ring), input B (+ring),
 * output Y (+ring), and PWL coefficient table. */
struct sp_patches {
    struct nbg_patch a, a_end, b, b_end, y, y_end, coeff;
};

static int sp_parse_patches(const struct nbg_model *m, const struct nbg_operation *op,
                            uint32_t desc_off, struct sp_patches *out)
{
    memset(out, 0, sizeof *out);
    int seen_cmd = 0;
    for (uint32_t j = 0; j < op->patch_count; ++j) {
        struct nbg_patch p;
        if (!nbg_model_patch(m, op->first_patch + j, &p)) return 0;
        if (p.kind == 0) {
            if (seen_cmd || !sp_patch_cmd_ok(&p, desc_off)) return 0;
            seen_cmd = 1;
        } else if (!sp_patch_meta_ok(&p) || !p.source) {
            return 0;
        } else if (p.destination == 24u && !p.transformed && !out->a.source) {
            out->a = p;
        } else if (p.destination == 84u && p.transformed == 1u && !out->a_end.source) {
            out->a_end = p;
        } else if (p.destination == 136u && !p.transformed && !out->b.source) {
            out->b = p;
        } else if (p.destination == 140u && p.transformed == 1u && !out->b_end.source) {
            out->b_end = p;
        } else if (p.destination == 28u && !p.transformed && !out->y.source) {
            out->y = p;
        } else if (p.destination == 76u && p.transformed == 1u && !out->y_end.source) {
            out->y_end = p;
        } else if (p.destination == 20u && p.transformed == 1u && p.source == 5u &&
                   !p.source_offset && !out->coeff.source) {
            out->coeff = p;
        } else {
            return 0;
        }
    }
    return seen_cmd;
}

static int sp_bind_a(const struct nbg_model *m, const struct binary_arena *arena,
                     const struct sp_patches *ps, const uint32_t d[48],
                     uint32_t w, uint32_t h, uint32_t c, struct sp_buf *ba)
{
    unsigned fmt = sp_decode_in_fmt(d);
    uint32_t row = d[16] & 0xffffu;
    uint32_t plane = (d[16] >> 16) | ((d[26] & 0xffffu) << 16);
    uint64_t ring = ps->a_end.source ? (uint64_t)(d[20] & 0x03ffffffu) * 64u : 0u;
    if (!ps->a.source || (!ring && (d[20] & 0x03ffffffu))) return 0;
    if (!sp_bind_buf(m, arena, &ps->a, &ps->a_end, 0, fmt, w, h, c, row, plane,
                     ring, d[21], ba)) return 0;
    return !sp_cache_overlaps(d, ba);
}

static int sp_bind_b(const struct nbg_model *m, const struct binary_arena *arena,
                     const struct sp_patches *ps, const uint32_t d[48],
                     uint32_t w, uint32_t h, uint32_t c, struct sp_buf *bb)
{
    unsigned fmt = sp_decode_b_fmt(d);
    uint32_t row = d[32] & 0xffffu;
    uint32_t plane = (d[32] >> 16) | (d[36] & 0xffff0000u);
    uint64_t ring = ps->b_end.source ? (uint64_t)d[33] * 32u : 0u;
    if (!ps->b.source || (!ring && d[33] > 1u)) return 0;
    if (!sp_bind_buf(m, arena, &ps->b, &ps->b_end, 0, fmt, w, h, c, row, plane,
                     ring, d[35], bb)) return 0;
    return !sp_cache_overlaps(d, bb);
}

static int sp_bind_y(const struct nbg_model *m, const struct binary_arena *arena,
                     const struct sp_patches *ps, const uint32_t d[48],
                     uint32_t w, uint32_t h, uint32_t c, struct sp_buf *by)
{
    unsigned fmt = sp_decode_out_fmt(d);
    uint32_t row = d[17] & 0x00ffffffu;
    uint32_t plane = (d[8] >> 16) | (d[26] & 0xffff0000u);
    uint64_t ring = ps->y_end.source ? (uint64_t)(d[18] & 0x03ffffffu) * 64u : 0u;
    if (!ps->y.source || (!ring && (d[18] & 0x03ffffffu))) return 0;
    if (!sp_bind_buf(m, arena, &ps->y, &ps->y_end, 1, fmt, w, h, c, row, plane,
                     ring, d[19], by)) return 0;
    return !sp_cache_overlaps(d, by);
}

static int sp_zero_points(const uint32_t d[48], unsigned in_fmt, unsigned out_fmt,
                          int *xz_out, int *yz_out)
{
    uint32_t z15 = (d[15] >> 2) & 255u, z22 = d[22] & 255u, zout = (d[22] >> 8) & 255u;
    if (z15 != z22) return 0;
    if (in_fmt != SP_FMT_U8 && in_fmt != SP_FMT_I8 && z22) return 0;
    if (out_fmt != SP_FMT_U8 && out_fmt != SP_FMT_I8 && zout) return 0;
    *xz_out = (in_fmt == SP_FMT_I8) ? (int)(int8_t)z22 : (int)z22;
    *yz_out = (int)zout;
    return 1;
}

static int sp_load_pwl(const struct nbg_model *m, const struct sp_patches *ps,
                       const uint32_t d[48], uint32_t table[ACT_WORDS])
{
    struct nbg_span span;
    if (!ps->coeff.source || (d[23] & 3u) != 2u ||
        !nbg_model_table(m, NBG_COEFF_TABLE, (uint32_t)ps->coeff.index, &span)) return 0;
    return sp_pwl_validate(span, table);
}

/* Single-operation stream processor binary replay against a shared arena. */
int sp_binary_op(const struct nbg_model *m, const struct nbg_operation *op,
                 const struct binary_arena *arena, struct sp_context *ctx, uint32_t steps)
{
    if (!m || !op || !arena || !ctx || op->kind != 6u || m->header.nn_bytes != 192u)
        return 0;
    struct nbg_span nn, state;
    struct sp_state st;
    if (!nbg_model_section(m, NBG_NN, &nn) || ((uint64_t)op->index + 1u) * 192u > nn.bytes ||
        !nbg_model_table(m, NBG_LOAD_STATES_TABLE, op->state, &state) ||
        !sp_decode_state(state, 1, 1, &st)) return 0;

    uint32_t d[48];
    memcpy(d, nn.data + (size_t)op->index * sizeof d, sizeof d);
    if (d[0] != 0x80100046u || !sp_valid_cache(m, d) ||
        (d[31] & ~0x7800u) != 0x8000u ||
        ((d[27] >> 12) & 255u) != 0x15u || ((d[27] >> 4) & 255u) != st.slot ||
        ((d[4] >> 14) & 15u) != 1u || ((d[18] >> 26) != 4u)) return 0;

    uint32_t w = (d[1] >> 6) & 8191u, h = d[1] >> 19, c = d[4] & 16383u;
    uint32_t tx = (d[4] >> 18) & 127u, ty = d[4] >> 25;
    if (!w || !h || !c || (d[3] >> 6) != (d[1] >> 6) || !tx || !ty) return 0;

    enum sp_kernel k = sp_classify(&st, w);
    if (k == SP_K_UNKNOWN) return 0;

    struct sp_patches ps;
    if (!sp_parse_patches(m, op, st.desc_off, &ps)) return 0;

    int allow_b = (k == SP_K_BIN_ADD_SUB || k == SP_K_LSTM_SIG_V11 ||
                   k == SP_K_LSTM_SIG_V12 || k == SP_K_LSTM_CELL);
    uint32_t expect23 = (k == SP_K_BYTE_LUT) ? d[23] :
                        (k == SP_K_UNARY_PWL || k == SP_K_SOFTMAX_EXP_SUM ||
                         k == SP_K_LOGSOFTMAX_EXP_SUM || k == SP_K_V11_PWL) ? 2u : 0u;
    if (!sp_reserved_zero(d, allow_b, expect23)) return 0;
    if ((d[22] & 0x00030000u) != 0x00020000u) return 0;

    uint64_t elems = (uint64_t)c * h * w;
    if (elems > steps) return 0;

    switch (k) {
    case SP_K_BYTE_LUT: {
        /* One lookup may be split into several descriptors for a tall image.
         * Charge its entire contiguous result against the caller's budget. */
        if (ps.y.source == 2 && ps.a.source == 1 &&
            m->header.input_count == 1 && m->header.output_count == 1) {
            if (ps.y.source_offset != ctx->lookup_cells || ps.a.source_offset != ctx->lookup_cells ||
                ctx->lookup_cells > steps - elems) return 0;
            ctx->lookup_cells += elems;
        }
        if (ps.b.source || !ps.a.source || !ps.y.source || !ps.coeff.source || (d[27] & 15u))
            return 0;
        if (tx * ty > 640u || d[2] != 0xf8000000u ||
            (d[15] & 0xfffffc03u) != 0x30000000u || d[29] != 0x3b800000u ||
            d[30] != 0xff800000u) return 0;
        struct sp_buf ba, by;
        if (!sp_bind_a(m, arena, &ps, d, w, h, c, &ba) ||
            !sp_bind_y(m, arena, &ps, d, w, h, c, &by) ||
            ba.fmt != SP_FMT_U8 || by.fmt != SP_FMT_U8 ||
            sp_bufs_overlap(&ba, &by)) return 0;
        int xz = 0, yz = 0;
        if (!sp_zero_points(d, ba.fmt, by.fmt, &xz, &yz)) return 0;
        /* R4 = 256 + xz cancels input zero-point subtraction so (byte + 256)/256
         * indexes table[768 + byte] directly. */
        float r4 = sp_bits_f32(nbg_add_right(d));
        if (r4 != 256.0f + (float)xz) return 0;
        uint32_t table[ACT_WORDS];
        if (!sp_load_pwl(m, &ps, d, table) || (table[1024] >> 24) != 0x22u ||
            (table[1024] & 0xffffffu) || table[1025] || table[1026]) return 0;
        uint8_t lut[256];
        for (unsigned i = 0; i < 256u; ++i) {
            float v = activation_unpack(table[768u + i]);
            if (!__builtin_isfinite(v)) return 0;
            int q = npu_output_code(v) + yz;
            lut[i] = (uint8_t)(q < 0 ? 0 : q > 255 ? 255 : q);
        }
        for (uint32_t ch = 0; ch < c; ++ch)
            for (uint32_t r = 0; r < h; ++r) {
                uint64_t ro = (uint64_t)ch * ba.plane_stride + (uint64_t)r * ba.row_stride;
                uint64_t wo = (uint64_t)ch * by.plane_stride + (uint64_t)r * by.row_stride;
                for (uint32_t x = 0; x < w; ++x) {
                    uint8_t code;
                    sp_buf_read(&ba, ro + x, &code, 1);
                    sp_buf_write(&by, wo + x, &lut[code], 1);
                }
            }
        return 1;
    }

    case SP_K_CONVERT: {
        if (ps.b.source || ps.coeff.source || !ps.a.source || !ps.y.source ||
            (d[27] & 15u) || d[28] != (1u << 26)) return 0;
        if (tx * ty > 640u) return 0;
        struct sp_buf ba, by;
        if (!sp_bind_a(m, arena, &ps, d, w, h, c, &ba) ||
            !sp_bind_y(m, arena, &ps, d, w, h, c, &by) ||
            sp_bufs_overlap(&ba, &by)) return 0;
        int xz = 0, yz = 0;
        if (!sp_zero_points(d, ba.fmt, by.fmt, &xz, &yz)) return 0;
        float gain = sp_bits_f32(nbg_add_left(d)), lo, hi;
        if (!__builtin_isnormal(gain) || gain <= 0.0f || !sp_clamp_bounds(d, &lo, &hi)) return 0;
        if ((d[27] >> 28) & 1u) gain = -gain;
        for (uint32_t ch = 0; ch < c; ++ch)
            for (uint32_t r = 0; r < h; ++r) {
                uint64_t ro = (uint64_t)ch * ba.plane_stride + (uint64_t)r * ba.row_stride;
                uint64_t wo = (uint64_t)ch * by.plane_stride + (uint64_t)r * by.row_stride;
                for (uint32_t x = 0; x < w; ++x) {
                    float v;
                    if (!sp_read_elem(&ba, ro + (uint64_t)x * ba.cell, xz, 0, &v)) return 0;
                    float prod = v * gain;
                    if (prod < lo) prod = lo;
                    if (prod > hi) prod = hi;
                    if (!__builtin_isfinite(prod) ||
                        !sp_write_elem(&by, wo + (uint64_t)x * by.cell, prod, yz)) return 0;
                }
            }
        return 1;
    }

    case SP_K_LEAKY_RELU: {
        if (ps.b.source || ps.coeff.source || !ps.a.source || !ps.y.source ||
            (d[27] & 15u) || d[28] != (1u << 26) || d[2] != 0xf8000000u) return 0;
        struct sp_buf ba, by;
        if (!sp_bind_a(m, arena, &ps, d, w, h, c, &ba) ||
            !sp_bind_y(m, arena, &ps, d, w, h, c, &by) ||
            ba.fmt != SP_FMT_F32 || by.fmt != SP_FMT_F32 || sp_bufs_overlap(&ba, &by)) return 0;
        float pos_slope = sp_bits_f32(d[29]), neg_slope = sp_bits_f32(d[30]);
        if (!__builtin_isfinite(pos_slope) || !__builtin_isfinite(neg_slope)) return 0;
        for (uint32_t ch = 0; ch < c; ++ch)
            for (uint32_t r = 0; r < h; ++r) {
                uint64_t ro = (uint64_t)ch * ba.plane_stride + (uint64_t)r * ba.row_stride;
                uint64_t wo = (uint64_t)ch * by.plane_stride + (uint64_t)r * by.row_stride;
                for (uint32_t x = 0; x < w; ++x) {
                    float v;
                    if (!sp_read_elem(&ba, ro + (uint64_t)x * 4u, 0, 0, &v)) return 0;
                    float y = v * (v >= 0.0f ? pos_slope : neg_slope);
                    if (!sp_write_elem(&by, wo + (uint64_t)x * 4u, y, 0)) return 0;
                }
            }
        return 1;
    }

    case SP_K_UNARY_PWL: {
        if (ps.b.source || !ps.a.source || !ps.y.source || !ps.coeff.source ||
            (d[27] & 15u) || d[28] != (1u << 26)) return 0;
        struct sp_buf ba, by;
        if (!sp_bind_a(m, arena, &ps, d, w, h, c, &ba) ||
            !sp_bind_y(m, arena, &ps, d, w, h, c, &by) ||
            ba.fmt != SP_FMT_F32 || by.fmt != SP_FMT_F32 || sp_bufs_overlap(&ba, &by)) return 0;
        uint32_t table[ACT_WORDS];
        if (!sp_load_pwl(m, &ps, d, table)) return 0;
        for (uint32_t ch = 0; ch < c; ++ch)
            for (uint32_t r = 0; r < h; ++r) {
                uint64_t ro = (uint64_t)ch * ba.plane_stride + (uint64_t)r * ba.row_stride;
                uint64_t wo = (uint64_t)ch * by.plane_stride + (uint64_t)r * by.row_stride;
                for (uint32_t x = 0; x < w; ++x) {
                    float v, y;
                    if (!sp_read_elem(&ba, ro + (uint64_t)x * 4u, 0, 0, &v) ||
                        !sp_pwl_eval(table, v, &y) ||
                        !sp_write_elem(&by, wo + (uint64_t)x * 4u, y, 0)) return 0;
                }
            }
        return 1;
    }

    case SP_K_REDUCE: {
        if (ps.b.source || ps.coeff.source || !ps.a.source) return 0;
        int is_max = (st.lo[2] >> 29) & 1;
        int copy_y = (st.lo[2] == 0x35000010u && st.lo[3] == 0x20030000u);
        int clamp = copy_y || ((st.lo[3] >> 28) == 2u);
        int row_mode = copy_y || (d[28] == (5u << 26)) || ((d[27] & 3u) == 1u);
        if (copy_y ? (!ps.y.source || (d[27] & 15u)) : (ps.y.source || !(d[27] & 8u))) return 0;
        uint32_t out_n = row_mode ? c * h : c;
        if (!out_n || out_n > SP_BIN_V11_LANES || tx * ty > 640u) return 0;

        struct sp_buf ba, by = {0};
        if (!sp_bind_a(m, arena, &ps, d, w, h, c, &ba)) return 0;
        if (copy_y && (!sp_bind_y(m, arena, &ps, d, w, h, c, &by) ||
                       by.fmt != SP_FMT_F32 || sp_bufs_overlap(&ba, &by))) return 0;
        int xz = 0, yz = 0;
        if (!sp_zero_points(d, ba.fmt, copy_y ? by.fmt : SP_FMT_NONE, &xz, &yz)) return 0;
        float gain = sp_bits_f32(nbg_add_left(d)), lo, hi;
        if (!__builtin_isnormal(gain) || gain <= 0.0f || !sp_clamp_bounds(d, &lo, &hi)) return 0;
        if ((d[27] >> 28) & 1u) gain = -gain;

        if (row_mode) {
            for (uint32_t ch = 0; ch < c; ++ch) {
                for (uint32_t r = 0; r < h; ++r) {
                    uint64_t ro = (uint64_t)ch * ba.plane_stride + (uint64_t)r * ba.row_stride;
                    uint64_t wo = copy_y ? (uint64_t)ch * by.plane_stride + (uint64_t)r * by.row_stride : 0;
                    float acc = is_max ? -__builtin_inff() : 0.0f;
                    for (uint32_t x0 = 0; x0 < w; x0 += tx) {
                        uint32_t x1 = x0 + tx < w ? x0 + tx : w;
                        float lanes[16];
                        unsigned lane = 0;
                        for (uint32_t x = x0; x < x1; ++x) {
                            float v;
                            if (!sp_read_elem(&ba, ro + (uint64_t)x * ba.cell, xz, is_max, &v)) return 0;
                            v *= gain;
                            if (clamp) {
                                if (v < lo) v = lo;
                                if (v > hi) v = hi;
                            }
                            if (copy_y && !sp_write_elem(&by, wo + (uint64_t)x * 4u, v, 0)) return 0;
                            if (is_max) {
                                if (v > acc || (!v && !acc && !__builtin_signbit(v))) acc = v;
                            } else {
                                lanes[lane++] = v;
                                if (lane == 16u) { acc += sp_sum16(lanes); lane = 0; }
                            }
                        }
                        if (!is_max && lane) {
                            while (lane < 16u) lanes[lane++] = 0.0f;
                            acc += sp_sum16(lanes);
                        }
                    }
                    ctx->v11[ch * h + r] = acc;
                }
            }
        } else {
            for (uint32_t ch = 0; ch < c; ++ch) {
                uint64_t po = (uint64_t)ch * ba.plane_stride;
                float acc = is_max ? -__builtin_inff() : 0.0f;
                for (uint32_t y0 = 0; y0 < h; y0 += ty) {
                    uint32_t y1 = y0 + ty < h ? y0 + ty : h;
                    for (uint32_t x0 = 0; x0 < w; x0 += tx) {
                        uint32_t x1 = x0 + tx < w ? x0 + tx : w;
                        float lanes[16];
                        unsigned lane = 0;
                        for (uint32_t r = y0; r < y1; ++r) {
                            uint64_t ro = po + (uint64_t)r * ba.row_stride;
                            for (uint32_t x = x0; x < x1; ++x) {
                                float v;
                                if (!sp_read_elem(&ba, ro + (uint64_t)x * ba.cell, xz, is_max, &v)) return 0;
                                v *= gain;
                                if (clamp) {
                                    if (v < lo) v = lo;
                                    if (v > hi) v = hi;
                                }
                                if (is_max) {
                                    if (v > acc || (!v && !acc && !__builtin_signbit(v))) acc = v;
                                } else {
                                    lanes[lane++] = v;
                                    if (lane == 16u) { acc += sp_sum16(lanes); lane = 0; }
                                }
                            }
                        }
                        if (!is_max && lane) {
                            while (lane < 16u) lanes[lane++] = 0.0f;
                            acc += sp_sum16(lanes);
                        }
                    }
                }
                ctx->v11[ch] = acc;
            }
        }
        ctx->v11_len = out_n;
        return 1;
    }

    case SP_K_MOVE_V11_V12: {
        if (ps.a.source || ps.b.source || ps.y.source || ps.coeff.source ||
            w != 1u || (d[27] & 15u) != 8u) return 0;
        uint32_t n = c * h;
        if (!n || n > SP_BIN_V11_LANES || n > ctx->v11_len) return 0;
        memcpy(ctx->v12, ctx->v11, (size_t)n * sizeof(float));
        ctx->v12_len = n;
        return 1;
    }

    case SP_K_SOFTMAX_EXP_SUM:
    case SP_K_LOGSOFTMAX_EXP_SUM: {
        if (ps.b.source || !ps.a.source || !ps.y.source || !ps.coeff.source || (d[27] & 15u))
            return 0;
        uint32_t rows_n = c * h;
        if (!rows_n || rows_n > SP_BIN_V11_LANES || rows_n > ctx->v12_len || tx * ty > 640u)
            return 0;
        struct sp_buf ba, by;
        if (!sp_bind_a(m, arena, &ps, d, w, h, c, &ba) ||
            !sp_bind_y(m, arena, &ps, d, w, h, c, &by) ||
            by.fmt != SP_FMT_F32 || sp_bufs_overlap(&ba, &by)) return 0;
        int xz = 0, yz = 0;
        if (!sp_zero_points(d, ba.fmt, by.fmt, &xz, &yz)) return 0;
        float scale = sp_bits_f32(nbg_add_left(d));
        if (!__builtin_isnormal(scale) || scale <= 0.0f) return 0;
        uint32_t table[ACT_WORDS];
        if (!sp_load_pwl(m, &ps, d, table)) return 0;

        int log_mode = (k == SP_K_LOGSOFTMAX_EXP_SUM);
        for (uint32_t ch = 0; ch < c; ++ch) {
            for (uint32_t r = 0; r < h; ++r) {
                uint64_t ro = (uint64_t)ch * ba.plane_stride + (uint64_t)r * ba.row_stride;
                uint64_t wo = (uint64_t)ch * by.plane_stride + (uint64_t)r * by.row_stride;
                float peak = ctx->v12[ch * h + r];
                float sum = 0.0f;
                for (uint32_t x0 = 0; x0 < w; x0 += tx) {
                    uint32_t x1 = x0 + tx < w ? x0 + tx : w;
                    float lanes[16];
                    unsigned lane = 0;
                    for (uint32_t x = x0; x < x1; ++x) {
                        float v, ev;
                        if (!sp_read_elem(&ba, ro + (uint64_t)x * ba.cell, xz, 0, &v)) return 0;
                        float diff = v * scale - peak;
                        if (!sp_pwl_eval(table, diff, &ev)) return 0;
                        float store_v = log_mode ? diff : ev;
                        if (!sp_write_elem(&by, wo + (uint64_t)x * 4u, store_v, 0)) return 0;
                        lanes[lane++] = ev;
                        if (lane == 16u) { sum += sp_sum16(lanes); lane = 0; }
                    }
                    if (lane) {
                        while (lane < 16u) lanes[lane++] = 0.0f;
                        sum += sp_sum16(lanes);
                    }
                }
                ctx->v11[ch * h + r] = sum;
            }
        }
        ctx->v11_len = rows_n;
        return 1;
    }

    case SP_K_V11_PWL: {
        if (ps.a.source || ps.b.source || ps.y.source || !ps.coeff.source ||
            w != 1u || (d[27] & 15u) != 8u) return 0;
        uint32_t n = c * h;
        if (!n || n > SP_BIN_V11_LANES || n > ctx->v11_len) return 0;
        uint32_t table[ACT_WORDS];
        if (!sp_load_pwl(m, &ps, d, table)) return 0;
        float scale = 1.0f;
        if (st.pairs == 6) {
            scale = sp_bits_f32(nbg_add_left(d));
            if (!__builtin_isnormal(scale) || scale <= 0.0f) return 0;
        }
        for (uint32_t idx = 0; idx < n; ++idx) {
            float y;
            if (!sp_pwl_eval(table, ctx->v11[idx], &y)) return 0;
            ctx->v11[idx] = y * scale;
        }
        return 1;
    }

    case SP_K_V11_STORE: {
        if (ps.a.source || ps.b.source || ps.coeff.source || !ps.y.source ||
            w != 1u || h != 1u || (d[27] & 15u) || c > ctx->v11_len) return 0;
        struct sp_buf by;
        if (!sp_bind_y(m, arena, &ps, d, 1u, 1u, c, &by)) return 0;
        int xz = 0, yz = 0;
        if (!sp_zero_points(d, SP_FMT_NONE, by.fmt, &xz, &yz)) return 0;
        float gain = sp_bits_f32(nbg_add_left(d)), lo, hi;
        if (!__builtin_isnormal(gain) || gain <= 0.0f || !sp_clamp_bounds(d, &lo, &hi)) return 0;
        if ((d[27] >> 28) & 1u) gain = -gain;
        int clamp = (st.lo[3] >> 28) == 2u;
        for (uint32_t ch = 0; ch < c; ++ch) {
            float v = ctx->v11[ch] * gain;
            if (clamp) {
                if (v < lo) v = lo;
                if (v > hi) v = hi;
            }
            if (!sp_write_elem(&by, (uint64_t)ch * by.plane_stride, v, yz)) return 0;
        }
        return 1;
    }

    case SP_K_ROW_MUL_V11:
    case SP_K_ROW_SUB_V11: {
        if (ps.b.source || ps.coeff.source || !ps.a.source || !ps.y.source || (d[27] & 15u))
            return 0;
        uint32_t rows_n = c * h;
        if (!rows_n || rows_n > ctx->v11_len) return 0;
        struct sp_buf ba, by;
        if (!sp_bind_a(m, arena, &ps, d, w, h, c, &ba) ||
            !sp_bind_y(m, arena, &ps, d, w, h, c, &by) ||
            ba.fmt != SP_FMT_F32 || sp_bufs_overlap(&ba, &by)) return 0;
        int xz = 0, yz = 0;
        if (!sp_zero_points(d, ba.fmt, by.fmt, &xz, &yz)) return 0;
        float scale = sp_bits_f32(nbg_add_left(d));
        if (!__builtin_isnormal(scale) || scale <= 0.0f) return 0;
        int sub_mode = (k == SP_K_ROW_SUB_V11);
        for (uint32_t ch = 0; ch < c; ++ch) {
            for (uint32_t r = 0; r < h; ++r) {
                uint64_t ro = (uint64_t)ch * ba.plane_stride + (uint64_t)r * ba.row_stride;
                uint64_t wo = (uint64_t)ch * by.plane_stride + (uint64_t)r * by.row_stride;
                float rv = ctx->v11[ch * h + r];
                for (uint32_t x = 0; x < w; ++x) {
                    float a;
                    if (!sp_read_elem(&ba, ro + (uint64_t)x * 4u, 0, 0, &a)) return 0;
                    float res = sub_mode ? (a - rv) * scale : a * rv;
                    if (!sp_write_elem(&by, wo + (uint64_t)x * by.cell, res, yz)) return 0;
                }
            }
        }
        return 1;
    }

    case SP_K_LSTM_SIG_V11:
    case SP_K_LSTM_SIG_V12: {
        if (ps.y.source || ps.coeff.source || !ps.a.source || !ps.b.source ||
            (d[27] & 15u) != 8u || elems > SP_BIN_V11_LANES) return 0;
        struct sp_buf ba, bb;
        if (!sp_bind_a(m, arena, &ps, d, w, h, c, &ba) ||
            !sp_bind_b(m, arena, &ps, d, w, h, c, &bb) ||
            ba.fmt != SP_FMT_F32 || bb.fmt != SP_FMT_F32) return 0;
        float scale = sp_bits_f32(nbg_add_left(d));
        if (!__builtin_isnormal(scale) || scale <= 0.0f) return 0;
        float *dst_v = (k == SP_K_LSTM_SIG_V11) ? ctx->v11 : ctx->v12;
        uint32_t idx = 0;
        for (uint32_t ch = 0; ch < c; ++ch)
            for (uint32_t r = 0; r < h; ++r) {
                uint64_t ao = (uint64_t)ch * ba.plane_stride + (uint64_t)r * ba.row_stride;
                uint64_t bo = (uint64_t)ch * bb.plane_stride + (uint64_t)r * bb.row_stride;
                for (uint32_t x = 0; x < w; ++x) {
                    float a, b, s;
                    if (!sp_read_elem(&ba, ao + (uint64_t)x * 4u, 0, 0, &a) ||
                        !sp_read_elem(&bb, bo + (uint64_t)x * 4u, 0, 0, &b) ||
                        !sp_builtin_sigmoid(b + scale * a, &s)) return 0;
                    dst_v[idx++] = s;
                }
            }
        if (k == SP_K_LSTM_SIG_V11) ctx->v11_len = idx;
        else ctx->v12_len = idx;
        return 1;
    }

    case SP_K_LSTM_MUL_V12: {
        if (ps.b.source || ps.y.source || ps.coeff.source || !ps.a.source ||
            (d[27] & 15u) != 8u || elems > ctx->v12_len) return 0;
        struct sp_buf ba;
        if (!sp_bind_a(m, arena, &ps, d, w, h, c, &ba) ||
            (ba.fmt != SP_FMT_F16 && ba.fmt != SP_FMT_F32)) return 0;
        float scale = sp_bits_f32(nbg_add_left(d));
        if (!__builtin_isnormal(scale) || scale <= 0.0f) return 0;
        uint32_t idx = 0;
        for (uint32_t ch = 0; ch < c; ++ch)
            for (uint32_t r = 0; r < h; ++r) {
                uint64_t ao = (uint64_t)ch * ba.plane_stride + (uint64_t)r * ba.row_stride;
                for (uint32_t x = 0; x < w; ++x) {
                    float a;
                    if (!sp_read_elem(&ba, ao + (uint64_t)x * ba.cell, 0, 0, &a)) return 0;
                    ctx->v12[idx] = ctx->v12[idx] * (scale * a);
                    ++idx;
                }
            }
        return 1;
    }

    case SP_K_LSTM_CELL: {
        if (ps.coeff.source || !ps.a.source || !ps.b.source || !ps.y.source ||
            (d[27] & 15u) || elems > ctx->v11_len || elems > ctx->v12_len) return 0;
        struct sp_buf ba, bb, by;
        if (!sp_bind_a(m, arena, &ps, d, w, h, c, &ba) ||
            !sp_bind_b(m, arena, &ps, d, w, h, c, &bb) ||
            !sp_bind_y(m, arena, &ps, d, w, h, c, &by) ||
            ba.fmt != SP_FMT_F32 || bb.fmt != SP_FMT_F32 ||
            (by.fmt != SP_FMT_F16 && by.fmt != SP_FMT_F32) ||
            sp_bufs_overlap(&ba, &by) || sp_bufs_overlap(&bb, &by)) return 0;
        float scale = sp_bits_f32(nbg_add_left(d));
        if (!__builtin_isnormal(scale) || scale <= 0.0f) return 0;
        uint32_t idx = 0;
        for (uint32_t ch = 0; ch < c; ++ch)
            for (uint32_t r = 0; r < h; ++r) {
                uint64_t ao = (uint64_t)ch * ba.plane_stride + (uint64_t)r * ba.row_stride;
                uint64_t bo = (uint64_t)ch * bb.plane_stride + (uint64_t)r * bb.row_stride;
                uint64_t yo = (uint64_t)ch * by.plane_stride + (uint64_t)r * by.row_stride;
                for (uint32_t x = 0; x < w; ++x) {
                    float a, b, g;
                    if (!sp_read_elem(&ba, ao + (uint64_t)x * 4u, 0, 0, &a) ||
                        !sp_read_elem(&bb, bo + (uint64_t)x * 4u, 0, 0, &b) ||
                        !sp_builtin_tanh(b + scale * a, &g)) return 0;
                    float c_new = ctx->v12[idx] + g * ctx->v11[idx];
                    ctx->v12[idx] = c_new;
                    if (!sp_write_elem(&by, yo + (uint64_t)x * by.cell, c_new, 0)) return 0;
                    ++idx;
                }
            }
        return 1;
    }

    case SP_K_LSTM_HIDDEN: {
        if (ps.a.source || ps.b.source || ps.coeff.source || !ps.y.source ||
            (d[27] & 15u) || elems > ctx->v11_len || elems > ctx->v12_len) return 0;
        struct sp_buf by;
        if (!sp_bind_y(m, arena, &ps, d, w, h, c, &by) ||
            (by.fmt != SP_FMT_F16 && by.fmt != SP_FMT_F32)) return 0;
        uint32_t idx = 0;
        for (uint32_t ch = 0; ch < c; ++ch)
            for (uint32_t r = 0; r < h; ++r) {
                uint64_t yo = (uint64_t)ch * by.plane_stride + (uint64_t)r * by.row_stride;
                for (uint32_t x = 0; x < w; ++x) {
                    float tc;
                    if (!sp_builtin_tanh(ctx->v12[idx], &tc)) return 0;
                    float h_new = ctx->v11[idx] * tc;
                    if (!sp_write_elem(&by, yo + (uint64_t)x * by.cell, h_new, 0)) return 0;
                    ++idx;
                }
            }
        return 1;
    }

    case SP_K_ROW_LOAD_V11: {
        if (ps.b.source || ps.y.source || ps.coeff.source || !ps.a.source ||
            h != 1u || c != 1u || w > 127u || (d[27] & 15u) != 8u || d[28] != (5u << 26))
            return 0;
        struct sp_buf ba;
        if (!sp_bind_a(m, arena, &ps, d, w, 1u, 1u, &ba) ||
            (ba.fmt != SP_FMT_F16 && ba.fmt != SP_FMT_I16)) return 0;
        int neg = (d[27] >> 28) & 1u;
        if (ba.fmt == SP_FMT_I16 && neg) return 0;
        float scale, lo, hi;
        if (!sp_pow2_from_exp(nbg_add_left(d) >> 23, neg, &scale) ||
            !sp_clamp_bounds(d, &lo, &hi)) return 0;
        for (uint32_t x = 0; x < w; ++x) {
            float v;
            if (!sp_read_elem(&ba, (uint64_t)x * 2u, 0, 0, &v)) return 0;
            float s = v * scale;
            if (s < lo) s = lo;
            if (s > hi) s = hi;
            ctx->v11[x] = s;
        }
        ctx->v11_len = w;
        return 1;
    }

    case SP_K_ROW_STREAM_MUL:
    case SP_K_ROW_STREAM_ADD: {
        if (ps.b.source || ps.coeff.source || !ps.a.source || !ps.y.source ||
            w > 127u || w > ctx->v11_len || (d[27] & 15u) || d[28] != (5u << 26)) return 0;
        int is_mul = (k == SP_K_ROW_STREAM_MUL);
        struct sp_buf ba, by;
        if (!sp_bind_a(m, arena, &ps, d, w, h, c, &ba) ||
            !sp_bind_y(m, arena, &ps, d, w, h, c, &by) ||
            ba.fmt != (is_mul ? SP_FMT_I16 : SP_FMT_F16) || by.fmt != SP_FMT_I16 ||
            sp_bufs_overlap(&ba, &by)) return 0;
        int neg = (d[27] >> 28) & 1u;
        if (is_mul && neg) return 0;
        float scale, lo, hi;
        if (!sp_pow2_from_exp(nbg_add_left(d) >> 23, neg, &scale) ||
            !sp_clamp_bounds(d, &lo, &hi)) return 0;
        for (uint32_t ch = 0; ch < c; ++ch)
            for (uint32_t r = 0; r < h; ++r) {
                uint64_t ro = (uint64_t)ch * ba.plane_stride + (uint64_t)r * ba.row_stride;
                uint64_t wo = (uint64_t)ch * by.plane_stride + (uint64_t)r * by.row_stride;
                for (uint32_t x = 0; x < w; ++x) {
                    float a;
                    if (!sp_read_elem(&ba, ro + (uint64_t)x * 2u, 0, 0, &a)) return 0;
                    float res = ctx->v11[x];
                    if (is_mul) res *= a;
                    else {
                        float scaled = a * scale;
                        if (scaled < lo) scaled = lo;
                        if (scaled > hi) scaled = hi;
                        res += scaled;
                    }
                    if (!sp_write_elem(&by, wo + (uint64_t)x * 2u, res, 0)) return 0;
                }
            }
        return 1;
    }

    case SP_K_BIN_ADD_SUB: {
        if (ps.coeff.source || !ps.a.source || !ps.b.source || !ps.y.source ||
            (d[27] & 15u) || d[28] != (3u << 26) || (d[23] & 0x01ffffffu)) return 0;
        struct sp_buf ba, bb, by;
        if (!sp_bind_a(m, arena, &ps, d, w, h, c, &ba) ||
            !sp_bind_b(m, arena, &ps, d, w, h, c, &bb) ||
            !sp_bind_y(m, arena, &ps, d, w, h, c, &by) ||
            (ba.fmt != SP_FMT_F16 && ba.fmt != SP_FMT_I16) ||
            (bb.fmt != SP_FMT_F16 && bb.fmt != SP_FMT_I16) ||
            (by.fmt != SP_FMT_F16 && by.fmt != SP_FMT_I16) ||
            (by.fmt == SP_FMT_F16 && (ba.fmt != SP_FMT_F16 || bb.fmt != SP_FMT_F16)) ||
            sp_bufs_overlap(&ba, &by) || sp_bufs_overlap(&bb, &by)) return 0;
        int sub = (d[27] >> 29) & 1u;
        float scale_a, scale_b, lo, hi;
        if (!sp_pow2_from_exp(nbg_add_left(d) >> 23, 0, &scale_a) ||
            !sp_pow2_from_exp(nbg_add_right(d) >> 23, sub, &scale_b) ||
            !sp_clamp_bounds(d, &lo, &hi)) return 0;
        float offset = st.hi[3] == 0x4580u ? -0.0f : 0.0f;
        int sz = by.fmt == SP_FMT_F16;
        for (uint32_t ch = 0; ch < c; ++ch)
            for (uint32_t r = 0; r < h; ++r) {
                uint64_t ao = (uint64_t)ch * ba.plane_stride + (uint64_t)r * ba.row_stride;
                uint64_t bo = (uint64_t)ch * bb.plane_stride + (uint64_t)r * bb.row_stride;
                uint64_t yo = (uint64_t)ch * by.plane_stride + (uint64_t)r * by.row_stride;
                for (uint32_t x = 0; x < w; ++x) {
                    float a, b;
                    if (!sp_read_elem(&ba, ao + (uint64_t)x * 2u, 0, sz, &a) ||
                        !sp_read_elem(&bb, bo + (uint64_t)x * 2u, 0, sz, &b)) return 0;
                    float ta = a * scale_a;
                    if (ta < lo) ta = lo;
                    if (ta > hi) ta = hi;
                    float sum = (ta + b * scale_b) + offset;
                    if (!sp_write_elem(&by, yo + (uint64_t)x * 2u, sum, 0)) return 0;
                }
            }
        return 1;
    }

    default:
        return 0;
    }
}

/* Pointwise INT16 multiply can feed or consume an SP result in SRAM. */
int sp_binary_mul(const struct nbg_model *m, const struct nbg_operation *operation,
                  const struct binary_arena *arena, uint32_t steps, int last)
{
    struct nbg_span nn;
    struct nbg_operation op = *operation;
    if (m->header.nn_bytes != 192 || !nbg_model_section(m, NBG_NN, &nn)) return 0;
    if (op.kind != 2u || op.patch_count < 4u || op.patch_count > 6u ||
        ((uint64_t)op.index + 1u) * 192u > nn.bytes) return 0;
    struct nbg_span state;
    struct sp_state st;
    if (!nbg_model_table(m, NBG_LOAD_STATES_TABLE, op.state, &state) ||
        !sp_decode_state(state, 0, last, &st) ||
        st.pairs != 0u || st.flags != 0x04b3f040u) return 0;

    struct sp_patches ps;
    if (!sp_parse_patches(m, &op, st.desc_off, &ps) ||
        ps.coeff.source || !ps.a.source || !ps.b.source || !ps.y.source) return 0;

    uint32_t d[48];
    memcpy(d, nn.data + (size_t)op.index * sizeof d, sizeof d);
    if (d[0] != 0x80100046u || !sp_reserved_zero(d, 1, 0) || !sp_valid_cache(m, d) ||
        d[22] != (1u << 17) || (d[2] & 0x07ffffffu) || (d[15] & 0xcfc7ffffu) ||
        d[23] || d[28] != (1u << 26) || (d[31] != 0x8000u && d[31] != 0xf800u) ||
        (d[27] & ~(1u << 30)) != 0x00015000u) return 0;

    uint32_t w = (d[1] >> 6) & 8191u, h = d[1] >> 19, c = d[4] & 16383u;
    uint32_t tx = (d[4] >> 18) & 127u, ty = d[4] >> 25;
    if (!w || !h || !c || (d[3] >> 6) != (d[1] >> 6) || ((d[4] >> 14) & 15u) != 1u ||
        !tx || tx > w || !ty || ty > h || tx * ty > 320u) return 0;
    uint64_t elems = (uint64_t)c * h * w;
    if (elems > steps) return 0;

    struct sp_buf ba, bb, by;
    if (!sp_bind_a(m, arena, &ps, d, w, h, c, &ba) ||
        !sp_bind_b(m, arena, &ps, d, w, h, c, &bb) ||
        !sp_bind_y(m, arena, &ps, d, w, h, c, &by) ||
        ba.fmt != SP_FMT_I16 || bb.fmt != SP_FMT_I16 || by.fmt != SP_FMT_I16 ||
        sp_bufs_overlap(&ba, &by) || sp_bufs_overlap(&bb, &by)) return 0;

    float scale_a, lo, hi;
    if (!sp_pow2_from_exp(nbg_add_left(d) >> 23, 0, &scale_a) ||
        !sp_clamp_bounds(d, &lo, &hi)) return 0;

    for (uint32_t ch = 0; ch < c; ++ch)
        for (uint32_t r = 0; r < h; ++r) {
            uint64_t ao = (uint64_t)ch * ba.plane_stride + (uint64_t)r * ba.row_stride;
            uint64_t bo = (uint64_t)ch * bb.plane_stride + (uint64_t)r * bb.row_stride;
            uint64_t yo = (uint64_t)ch * by.plane_stride + (uint64_t)r * by.row_stride;
            for (uint32_t x = 0; x < w; ++x) {
                float a, b;
                if (!sp_read_elem(&ba, ao + (uint64_t)x * 2u, 0, 0, &a) ||
                    !sp_read_elem(&bb, bo + (uint64_t)x * 2u, 0, 0, &b)) return 0;
                float prod = (a * b) * scale_a;
                if (!sp_write_elem(&by, yo + (uint64_t)x * 2u, prod, 0)) return 0;
            }
        }
    return 1;
}
