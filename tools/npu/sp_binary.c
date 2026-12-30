/* Direct packet emulator for stream processor dispatches.
 * Decodes load-state packets, SP program pairs, patches and descriptors
 * directly from the NBG binary without calling the compiler or checking names. */
#include "nbg_model.h"
#include "nbg_pointwise.h"
#include "sp.h"
#include "activation.h"
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum { SP_BIN_SRAM_BASE = 96 * 1024, SP_BIN_V11_LANES = 64 * 16 };

struct sp_state {
    uint32_t slot, flags, more, desc_off;
    unsigned pairs;
    uint32_t lo[8], hi[8];
};

static uint32_t sp_load_u32(const unsigned char *p)
{
    uint32_t v;
    memcpy(&v, p, sizeof v);
    return v;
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

static int read_scalar(const uint8_t *src, uint32_t format, int signed_zero, float *out)
{
    uint16_t bits;
    memcpy(&bits, src, 2);
    if (format == 1) return sp_decode_half(bits, signed_zero, out);
    *out = (int16_t)bits;
    return format == 5;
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
                if (!has_slot || have_lo || out->pairs == 8 || has_desc) return 0;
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

struct reduce_pass {
    uint32_t w, h, n, tx, ty;
    uint32_t row_stride, plane_stride, in_off;
    int in_sign, xz, clamp, half, maximum, negate;
    float lo, hi;
};

struct store_pass {
    uint32_t n, out_plane_stride, out_off;
    int out_sign, yz_biased, clamp;
    float gain, lo, hi;
};

static int byte_state(struct nbg_span state, int last, struct sp_state *st)
{
    return sp_decode_state(state, 1, last, st) && st->pairs == 4 && st->flags != 0x04b3f040u;
}

static int decode_patches(const struct nbg_model *m, const struct nbg_operation *op,
                          uint32_t desc_off, uint32_t io_dest, uint32_t io_source,
                          uint32_t *io_offset)
{
    if (op->patch_count != 2) return 0;
    int seen_cmd = 0, seen_io = 0;
    for (uint32_t j = 0; j < 2; ++j) {
        struct nbg_patch p;
        if (!nbg_model_patch(m, op->first_patch + j, &p)) return 0;
        if (p.high_destination || p.high_mask || p.destination_base) return 0;
        if (p.kind == 0) {
            if (seen_cmd || p.source || p.index || p.source_offset ||
                p.destination != desc_off || p.transformed != 1) return 0;
            seen_cmd = 1;
        } else if (p.kind == 1) {
            if (seen_io || p.destination != io_dest || p.source != io_source ||
                p.index != 0 || p.transformed) return 0;
            *io_offset = p.source_offset;
            seen_io = 1;
        } else return 0;
    }
    return seen_cmd && seen_io;
}

static int decode_reduce(const struct nbg_model *m, struct nbg_span nn,
                         const struct nbg_tensor *x, uint32_t op_index,
                         uint32_t steps, struct reduce_pass *r)
{
    struct nbg_operation op;
    struct nbg_span state;
    struct sp_state st;
    if (!nbg_model_operation(m, op_index, &op) || op.kind != 6 ||
        (uint64_t)op.index * 192u + 192u > nn.bytes ||
        !nbg_model_table(m, NBG_LOAD_STATES_TABLE, op.state, &state) ||
        !byte_state(state, 0, &st) ||
        !decode_patches(m, &op, st.desc_off, 24u, 1u, &r->in_off)) return 0;

    /* Control pair 2 bit 29 selects MAX/MIN; require SUM/MEAN into V11. */
    if (st.lo[0] != (1u << 16) || st.hi[0] != 0 ||
        st.lo[1] != 0 || st.hi[1] != 0 ||
        st.lo[2] != 0x15000410u || st.hi[2] != 0 ||
        st.hi[3] != 0 || (st.lo[3] & 0xffffu) != 0) return 0;
    uint32_t u = st.lo[3] >> 16;
    uint32_t uop = u >> 12, udst = (u >> 8) & 15u, ua = (u >> 4) & 15u, ub = u & 15u;
    if ((uop != 1u && uop != 2u) || udst != 15u ||
        !((ua == 3u && ub == 0u) || (ua == 0u && ub == 3u))) return 0;
    r->clamp = uop == 2u;

    uint32_t d[48];
    memcpy(d, nn.data + (size_t)op.index * sizeof d, sizeof d);
    if (d[0] != 0x80100046u || d[18] != 0x10000000u || d[20] != 0x3c000000u ||
        d[21] != 0x03ffffffu || d[28] != 0x04000000u || d[31] != 0x8000u ||
        d[35] != 0x07ffffffu || !sp_reserved_zero(d, 0, 0) || !sp_valid_cache(m, d)) return 0;

    uint32_t fmt = d[1] & 63u;
    if (fmt != 0u && fmt != 8u) return 0;
    r->in_sign = fmt == 8u;
    if (x->format != (r->in_sign ? 3u : 2u)) return 0;

    r->w = (d[1] >> 6) & 8191u;
    r->h = d[1] >> 19;
    r->n = d[4] & 16383u;
    r->tx = (d[4] >> 18) & 127u;
    r->ty = (d[4] >> 25) & 127u;
    if (!r->w || !r->h || d[3] != ((r->h << 19) | (r->w << 6)) ||
        ((d[4] >> 14) & 15u) != 1u || !r->n || r->n > SP_BIN_V11_LANES ||
        !r->tx || r->tx > r->w || !r->ty || r->ty > r->h || r->tx * r->ty > 640u) return 0;

    uint32_t area = r->w * r->h;
    r->row_stride = d[16] & 65535u;
    r->plane_stride = (d[16] >> 16) | ((d[26] & 65535u) << 16);
    if (r->row_stride < r->w || (uint64_t)r->plane_stride < (uint64_t)r->row_stride * r->h ||
        (d[8] & 65535u) != 0x1000u ||
        (((d[8] >> 16) | (d[26] & 0xffff0000u)) != 4u * area) ||
        d[17] != 4u * r->w) return 0;
    if ((d[19] & 0xf3ffffffu) != 0x03ffffffu ||
        ((d[19] & (1u << 26)) && r->plane_stride % 64u) ||
        ((d[19] & (1u << 27)) && area % 16u)) return 0;

    /* Reduce scale must be +1.0f with matching input zero in words 15 and 22. */
    if (d[2] != 0xf8000000u || (d[15] & 0xfffffc03u) != 0x30000000u ||
        ((d[27] >> 4) & 255u) != st.slot || (d[27] & ~0xff0u) != 0x1500bu ||
        sp_first_shift(d) != 0) return 0;
    uint32_t z1 = (d[15] >> 2) & 255u, z2 = d[22] & 255u;
    if (z1 != z2 || (d[22] >> 8) != 0x200u) return 0;
    r->xz = r->in_sign ? (int)z1 - (z1 >= 128u ? 256 : 0) : (int)z1;

    memcpy(&r->hi, &d[29], sizeof r->hi);
    memcpy(&r->lo, &d[30], sizeof r->lo);
    if (__builtin_isnan(r->hi) || __builtin_isnan(r->lo) || r->lo > r->hi) return 0;

    if ((uint64_t)r->n * area > steps) return 0;
    uint64_t end = (uint64_t)r->in_off + (uint64_t)(r->n - 1u) * r->plane_stride +
                   (uint64_t)(r->h - 1u) * r->row_stride + r->w;
    return end <= x->logical_bytes;
}

static int decode_store(const struct nbg_model *m, struct nbg_span nn,
                        const struct nbg_tensor *y, uint32_t op_index,
                        int is_last, uint32_t expect_n, uint32_t steps,
                        struct store_pass *s)
{
    struct nbg_operation op;
    struct nbg_span state;
    struct sp_state st;
    if (!nbg_model_operation(m, op_index, &op) || op.kind != 6 ||
        (uint64_t)op.index * 192u + 192u > nn.bytes ||
        !nbg_model_table(m, NBG_LOAD_STATES_TABLE, op.state, &state) ||
        !byte_state(state, is_last, &st) ||
        !decode_patches(m, &op, st.desc_off, 28u, 2u, &s->out_off)) return 0;

    if (st.lo[0] != (1u << 16) || st.hi[0] != (2u << 17) ||
        st.lo[1] != 0 || st.hi[1] != 0 ||
        st.lo[2] != 0x00000400u || st.hi[2] != 0 ||
        st.hi[3] != 0 || (st.lo[3] & 0xffffu) != 0) return 0;
    uint32_t u = st.lo[3] >> 16;
    uint32_t uop = u >> 12, udst = (u >> 8) & 15u, ua = (u >> 4) & 15u, ub = u & 15u;
    if ((uop != 1u && uop != 2u) || udst != 0u ||
        !((ua == 3u && ub == 11u) || (ua == 11u && ub == 3u))) return 0;
    s->clamp = uop == 2u;

    uint32_t d[48];
    memcpy(d, nn.data + (size_t)op.index * sizeof d, sizeof d);
    if (d[0] != 0x80100046u || d[3] != 0x80044u || d[16] != 0x40004u ||
        d[18] != 0x10000000u || d[19] != 0x87ffffffu || d[20] != 0x30000000u ||
        d[21] != 0x03ffffffu || d[28] != 0x04000000u || d[31] != 0xf800u ||
        d[35] != 0x07ffffffu || !sp_reserved_zero(d, 0, 0) || !sp_valid_cache(m, d)) return 0;

    if (d[1] != 0x80043u && d[1] != 0x80063u) return 0;
    s->out_sign = d[1] == 0x80063u;
    if (y->format != (s->out_sign ? 3u : 2u)) return 0;

    s->n = d[4] & 16383u;
    if (s->n != expect_n || ((d[4] >> 14) & 15u) != 1u ||
        !((d[4] >> 18) & 127u) || !((d[4] >> 25) & 127u)) return 0;

    if ((d[8] & 65535u) != 0x1000u || (d[17] & 0x00ffffffu) != 1u ||
        (d[26] & 65535u) != 0u) return 0;
    s->out_plane_stride = (d[8] >> 16) | (d[26] & 0xffff0000u);
    if (!s->out_plane_stride) return 0;

    if ((d[2] & 0x03ffffffu) != 0u || (d[15] & 0xc03fffffu) != 0x80000u ||
        (d[22] & 0xfc0300ffu) != 0x20000u ||
        ((d[27] >> 4) & 255u) != st.slot ||
        (d[27] & ~((1u << 30) | 0xff0u)) != 0x15000u) return 0;

    uint32_t gbits = nbg_add_left(d);
    memcpy(&s->gain, &gbits, sizeof s->gain);
    if (!__builtin_isnormal(s->gain) || s->gain <= 0.0f) return 0;
    s->yz_biased = (int)((d[22] >> 8) & 255u);

    memcpy(&s->hi, &d[29], sizeof s->hi);
    memcpy(&s->lo, &d[30], sizeof s->lo);
    if (__builtin_isnan(s->hi) || __builtin_isnan(s->lo) || s->lo > s->hi) return 0;

    if (s->n > steps) return 0;
    uint64_t end = (uint64_t)s->out_off + (uint64_t)(s->n - 1u) * s->out_plane_stride + 1u;
    return end <= y->logical_bytes;
}

static int reduce_tiles(const struct reduce_pass *r, const uint8_t *in, float *v11)
{
    int in_mask = r->in_sign ? 128 : 0;
    for (uint32_t ch = 0; ch < r->n; ++ch) {
        const uint8_t *plane = in + r->in_off + (uint64_t)ch * r->plane_stride;
        float acc = r->maximum ? -__builtin_inff() : 0.0f;
        for (uint32_t y0 = 0; y0 < r->h; y0 += r->ty) {
            uint32_t y1 = y0 + r->ty < r->h ? y0 + r->ty : r->h;
            for (uint32_t x0 = 0; x0 < r->w; x0 += r->tx) {
                uint32_t x1 = x0 + r->tx < r->w ? x0 + r->tx : r->w;
                float lanes[16];
                unsigned lane = 0;
                for (uint32_t py = y0; py < y1; ++py) {
                    const uint8_t *row = plane + (uint64_t)py * r->row_stride;
                    for (uint32_t px = x0; px < x1; ++px) {
                        float v;
                        if (r->half) {
                            uint16_t bits;
                            memcpy(&bits, row + 2u * px, 2);
                            if (!sp_decode_half(bits, r->maximum, &v)) return 0;
                            if (r->negate) v = -v;
                        } else v = (int)(row[px] ^ in_mask) - in_mask - r->xz;
                        if (r->clamp) {
                            if (v < r->lo) v = r->lo;
                            if (v > r->hi) v = r->hi;
                        }
                        if (r->maximum) {
                            if (v > acc || (!v && !acc && !__builtin_signbit(v))) acc = v;
                            continue;
                        }
                        lanes[lane++] = v;
                        if (lane == 16u) {
                            acc += sp_sum16(lanes);
                            lane = 0;
                        }
                    }
                }
                if (lane) {
                    while (lane < 16u) lanes[lane++] = 0.0f;
                    acc += sp_sum16(lanes);
                }
            }
        }
        v11[ch] = acc;
    }

    return 1;
}

static int execute_pair(const struct reduce_pass *r, const struct store_pass *s,
                        const uint8_t *in, uint8_t *out)
{
    float v11[SP_BIN_V11_LANES];
    if (!reduce_tiles(r, in, v11)) return 0;
    int out_mask = s->out_sign ? 128 : 0;

    for (uint32_t ch = 0; ch < s->n; ++ch) {
        float prod = v11[ch] * s->gain;
        if (s->clamp) {
            if (prod < s->lo) prod = s->lo;
            if (prod > s->hi) prod = s->hi;
        }
        if (!__builtin_isfinite(prod)) return 0;
        int value = npu_output_code(prod) + s->yz_biased;
        uint8_t code = (uint8_t)((value < 0 ? 0 : value > 255 ? 255 : value) ^ out_mask);
        out[s->out_off + (uint64_t)ch * s->out_plane_stride] = code;
    }
    return 1;
}

/* The byte activation stream reads an unsigned code into R5. The
 * descriptor supplies R4=256 and R6=1/256. At these exact knots the
 * interpolation table is an array of output codes, including signed IO. */
int lookup_binary(const struct nbg_model *m, const void *input, void *output, uint32_t steps)
{
    struct nbg_tensor x, y;
    struct nbg_span nn, table;
    struct nbg_operation op;
    if (!m || !input || !output || !steps) return 0;
    if (m->header.input_count != 1 || m->header.output_count != 1 ||
        m->header.pool_bytes || m->header.nn_bytes != 192 ||
        m->sections[NBG_PPU_INSTR_TABLE].bytes || m->sections[NBG_DYNA_IO_TABLE].bytes ||
        m->sections[NBG_SH].bytes || m->sections[NBG_TP].bytes ||
        !nbg_model_operation(m, 0, &op) || op.kind != 0xffff ||
        !nbg_model_tensor(m, NBG_INPUT, 0, &x) || !nbg_model_tensor(m, NBG_OUTPUT, 0, &y) ||
        (x.format != 2 && x.format != 3) || (y.format != 2 && y.format != 3) ||
        !x.logical_bytes || y.logical_bytes != x.logical_bytes || steps < x.logical_bytes ||
        !nbg_model_section(m, NBG_NN, &nn) ||
        !nbg_model_table(m, NBG_COEFF_TABLE, 0, &table) || table.bytes != 4 * ACT_WORDS ||
        sp_load_u32(table.data + 4096) != 0x22000000u ||
        sp_load_u32(table.data + 4100) || sp_load_u32(table.data + 4104)) return 0;
    uint8_t codes[256];
    for (unsigned i = 0; i < 256; ++i) {
        uint32_t raw = sp_load_u32(table.data + 4 * (768 + i));
        float v = activation_unpack(raw);
        if ((raw >> 21) || !(v >= 0 && v <= 255) || v != (uint8_t)v) return 0;
        codes[i] = (uint8_t)v;
    }
    uint32_t at = 0;
    for (uint32_t i = 1; i < m->header.operation_count; ++i) {
        struct nbg_span state;
        struct sp_state st;
        if (!nbg_model_operation(m, i, &op) || op.kind != 6 || op.patch_count != 4 ||
            ((uint64_t)op.index + 1) * 192 > nn.bytes ||
            !nbg_model_table(m, NBG_LOAD_STATES_TABLE, op.state, &state) ||
            !byte_state(state, 1, &st)) return 0;
        /* One loop, nine delay/flush cycles, lookup, multiply-add and move. */
        if (st.lo[0] != 0x10000 || st.lo[1] != 0x909 || st.lo[2] != 0x400 ||
            st.lo[3] != 0x15621240 || st.hi[0] || st.hi[1] || st.hi[2] ||
            st.hi[3] != 0x11015) return 0;
        uint32_t d[48];
        memcpy(d, nn.data + (size_t)op.index * sizeof d, sizeof d);
        uint32_t w = d[1] >> 6 & 8191, h = d[1] >> 19, n = w * h;
        uint32_t tx = (d[4] >> 18) & 127u, ty = d[4] >> 25;
        if (!n || n > x.logical_bytes - at || d[0] != 0x80100046u || (d[1] & 63u) ||
            d[2] != 0xf8000000u || d[3] != d[1] || (d[4] & 0x3ffffu) != 0x4001u ||
            !tx || tx > w || !ty || ty > h || tx * ty > 640u ||
            d[8] != ((n << 16) | 0x1000u) || d[15] != 0x30000000u ||
            d[16] != ((n << 16) | w) || d[17] != w ||
            d[18] != 0x10000000u || (d[19] & 0xf3ffffffu) != 0x03ffffffu ||
            ((d[19] & 0x0c000000u) && (n % 64u)) ||
            d[20] != 0x38000000u || d[21] != 0x03ffffffu ||
            d[22] != 0x00020000u ||
            d[26] != ((n & 0xffff0000u) | (n >> 16)) ||
            d[27] != (0x80015000u | st.slot << 4) || d[28] != 0x04000000u ||
            d[29] != 0x3b800000u || d[30] != 0xff800000u ||
            d[31] != 0x8000u || d[35] != 0x07ffffffu ||
            !sp_reserved_zero(d, 0, 0x0e000002u) || !sp_valid_cache(m, d)) return 0;
        const uint32_t dest[] = {st.desc_off, 24, 28, 20};
        const uint32_t source[] = {0, 1, 2, 5};
        for (unsigned j = 0; j < 4; ++j) {
            struct nbg_patch p;
            int io = j == 1 || j == 2;
            if (!nbg_model_patch(m, op.first_patch + j, &p) || p.index || p.kind != (j != 0) ||
                p.destination != dest[j] || p.source != source[j] || p.transformed != !io ||
                p.source_offset != (io ? at : 0) || p.high_mask || p.high_destination || p.destination_base)
                return 0;
        }
        for (uint32_t end = at + n; at < end; ++at)
            ((uint8_t *)output)[at] = codes[((const uint8_t *)input)[at]];
    }
    return at == x.logical_bytes;
}

static int run_mean(const struct nbg_model *m, struct nbg_span nn, const struct nbg_tensor *x,
                    const struct nbg_tensor *y, const void *input, void *output, uint32_t steps)
{
    if (m->header.operation_count < 3 || !(m->header.operation_count & 1) ||
        (x->format != 2 && x->format != 3) || (y->format != 2 && y->format != 3)) return 0;
    /* Each pair writes the next group of channels. The caller discards
     * partial data on failure, so decode each packet just once. */
    uint32_t count = m->header.operation_count, written = 0;
    for (uint32_t i = 1; i < count; i += 2) {
        struct reduce_pass r = {0};
        struct store_pass s;
        if (!decode_reduce(m, nn, x, i, steps, &r) ||
            !decode_store(m, nn, y, i + 1, i + 2 == count, r.n, steps, &s) ||
            s.out_off != written || s.out_plane_stride != 1 ||
            !execute_pair(&r, &s, input, output)) return 0;
        written += s.n;
    }
    return written == y->logical_bytes;
}

/* Unary SP conversion / scaling / ReLU (f16 <-> qN, u8/i8 affine <-> qN). */
static int run_convert(const struct nbg_model *m, struct nbg_span nn,
                          const struct nbg_tensor *x, const struct nbg_tensor *y,
                          const uint8_t *in, uint8_t *out, uint32_t steps)
{
    int xf = (int)x->format, yf = (int)y->format;
    unsigned in_cell = (xf == 2 || xf == 3) ? 1u : 2u;
    unsigned out_cell = (yf == 2 || yf == 3) ? 1u : 2u;
    int valid_pair = (xf == 1 && yf == 5) || (xf == 5 && yf == 1) ||
                     ((xf == 2 || xf == 3) && yf == 5) || (xf == 5 && (yf == 2 || yf == 3));
    if (!valid_pair || x->logical_bytes % in_cell || y->logical_bytes % out_cell ||
        x->logical_bytes / in_cell != y->logical_bytes / out_cell) return 0;

    uint32_t written = 0, count = m->header.operation_count;
    const uint32_t want_loop = (sp_unit(2, 1, 3, 0) << 16) | sp_unit(1, 0, 4, 1);

    for (uint32_t i = 1; i < count; ++i) {
        struct nbg_operation op;
        struct nbg_span state;
        struct sp_state st;
        if (!nbg_model_operation(m, i, &op) || op.kind != 6 || op.patch_count != 3 ||
            ((uint64_t)op.index + 1) * 192u > nn.bytes ||
            !nbg_model_table(m, NBG_LOAD_STATES_TABLE, op.state, &state) ||
            !sp_decode_state(state, 1, i + 1 == count, &st)) return 0;
        if (st.pairs != 4 || st.flags != 0x04b3e040u || st.more != 0 ||
            st.lo[0] != (1u << 16) || st.hi[0] || st.lo[1] != (3u | (3u << 8)) || st.hi[1] ||
            st.lo[2] != (1u << 10) || st.hi[2] || st.lo[3] != want_loop || st.hi[3]) return 0;

        int seen_cmd = 0, seen_in = 0, seen_out = 0;
        uint32_t in_off = 0, out_off = 0;
        for (uint32_t j = 0; j < 3; ++j) {
            struct nbg_patch p;
            if (!nbg_model_patch(m, op.first_patch + j, &p)) return 0;
            if (p.kind == 0) {
                if (seen_cmd || !sp_patch_cmd_ok(&p, st.desc_off)) return 0;
                seen_cmd = 1;
            } else if (sp_patch_meta_ok(&p) && !p.transformed && !p.index) {
                if (p.destination == 24 && p.source == 1 && !seen_in) {
                    in_off = p.source_offset;
                    seen_in = 1;
                } else if (p.destination == 28 && p.source == 2 && !seen_out) {
                    out_off = p.source_offset;
                    seen_out = 1;
                } else return 0;
            } else return 0;
        }
        if (!seen_cmd || !seen_in || !seen_out || out_off != written) return 0;

        uint32_t d[48];
        memcpy(d, nn.data + (size_t)op.index * sizeof d, sizeof d);
        if (d[0] != 0x80100046u || !sp_reserved_zero(d, 0, 0) || d[13] || d[14] ||
            d[18] != (1u << 28) || d[20] != 0x38000000u || d[21] != 0x03ffffffu ||
            d[28] != (1u << 26) || d[31] != 0x8000u || d[35] != 0x07ffffffu) return 0;
        if ((d[27] & ~((1u << 30) | 0xff0u)) != 0x00015000u || ((d[27] >> 4) & 255u) != st.slot ||
            (d[2] & 0x03ffffffu) || (d[15] & 0xc007fc03u) ||
            (d[22] & 0xfc030000u) != 0x00020000u) return 0;

        uint32_t w = (d[1] >> 6) & 8191u, h = d[1] >> 19, c = d[4] & 16383u;
        uint32_t tx = (d[4] >> 18) & 127u, ty = d[4] >> 25;
        if (!w || !h || !c || (d[3] >> 6) != (d[1] >> 6) || ((d[4] >> 14) & 15u) != 1u ||
            !tx || tx > w || !ty || ty > h || tx * ty > 320u) return 0;

        uint32_t fmt1 = d[1] & 63u, fmt3 = d[3] & 63u, fmt15 = d[15] & 0x380000u;
        uint32_t want1 = (xf == 1) ? 5u : (yf == 1) ? 16u : (xf == 3) ? 8u : (yf == 3) ? 32u : 0u;
        uint32_t want3 = (xf == 1) ? 4u : 0u;
        uint32_t want15 = (xf == 5) ? 0x180000u : 0x200000u;
        if (fmt1 != want1 || fmt3 != want3 || fmt15 != want15) return 0;

        uint32_t z_in_15 = (d[15] >> 2) & 255u, z_in_22 = d[22] & 255u, z_out_22 = (d[22] >> 8) & 255u;
        if (z_in_15 != z_in_22) return 0;
        if (xf != 2 && xf != 3 && z_in_22) return 0;
        if (yf != 2 && yf != 3 && z_out_22) return 0;
        int xz = (xf == 3) ? (int)(int8_t)z_in_22 : (int)z_in_22;
        int yz_biased = (int)z_out_22;

        uint32_t in_row = in_cell * w, out_row = out_cell * w;
        uint32_t in_plane = in_row * h, out_plane = out_row * h;
        if ((d[16] & 0xffffu) != in_row ||
            ((d[16] >> 16) | ((d[26] & 0xffffu) << 16)) != in_plane ||
            (d[17] & 0x00ffffffu) != out_row ||
            (d[8] & 0xffffu) != 0x1000u ||
            ((d[8] >> 16) | (d[26] & 0xffff0000u)) != out_plane) return 0;
        if ((d[19] & 0xf3ffffffu) != 0x03ffffffu ||
            (((d[19] >> 26) & 1u) != (in_plane % 64u == 0)) ||
            (((d[19] >> 27) & 1u) != (out_plane % 64u == 0))) return 0;

        float gain = sp_bits_f32(nbg_add_left(d)), lo, hi;
        if (!__builtin_isnormal(gain) || gain <= 0.0f || !sp_clamp_bounds(d, &lo, &hi)) return 0;

        uint64_t elems = (uint64_t)c * h * w;
        if (elems > steps || in_off > x->logical_bytes ||
            elems * in_cell > x->logical_bytes - in_off ||
            out_off > y->logical_bytes || elems * out_cell > y->logical_bytes - out_off) return 0;

        const uint8_t *src = in + in_off;
        uint8_t *dst = out + out_off;
        int in_mask = xf == 3 ? 128 : 0, out_mask = yf == 3 ? 128 : 0;
        for (uint64_t e = 0; e < elems; ++e) {
            float v;
            if (in_cell == 1) v = (int)(src[e] ^ in_mask) - in_mask - xz;
            else if (!read_scalar(src + 2 * e, xf, 0, &v)) return 0;
            float prod = v * gain;
            if (prod < lo) prod = lo;
            if (prod > hi) prod = hi;
            if (!__builtin_isfinite(prod)) return 0;
            if (yf == 1) {
                uint16_t hbits = sp_narrow(prod);
                memcpy(dst + 2 * e, &hbits, 2);
            } else if (yf == 5) {
                int16_t q = npu_output_code(prod);
                memcpy(dst + 2 * e, &q, 2);
            } else {
                int q = npu_output_code(prod) + yz_biased;
                dst[e] = (uint8_t)((q < 0 ? 0 : q > 255 ? 255 : q) ^ out_mask);
            }
        }
        written += (uint32_t)(elems * out_cell);
    }
    return written == y->logical_bytes;
}

/* SP Half-precision reductions (ReduceSum/ReduceMean/ReduceMax/ReduceMin on f16). */
static int run_half_reduce(const struct nbg_model *m, struct nbg_span nn,
                             const struct nbg_tensor *x, const struct nbg_tensor *y,
                             const uint8_t *in, uint8_t *out, uint32_t steps)
{
    uint32_t count = m->header.operation_count;
    if (x->format != 1 || y->format != 1 || count < 3 || ((count - 1) & 1u) ||
        (x->logical_bytes & 1u) || (y->logical_bytes & 1u)) return 0;

    uint32_t written = 0;
    float v11[SP_BIN_V11_LANES];
    const uint32_t want_red = sp_unit(2, 15, 3, 0) << 16;
    const uint32_t want_sto = sp_unit(1, 0, 3, 11) << 16;

    for (uint32_t i = 1; i < count; i += 2) {
        struct nbg_operation rop, sop;
        struct nbg_span rstate, sstate;
        struct sp_state rst, sst;
        if (!nbg_model_operation(m, i, &rop) || rop.kind != 6 || rop.patch_count != 2 ||
            !nbg_model_operation(m, i + 1, &sop) || sop.kind != 6 || sop.patch_count != 2 ||
            ((uint64_t)rop.index + 1) * 192u > nn.bytes ||
            ((uint64_t)sop.index + 1) * 192u > nn.bytes ||
            !nbg_model_table(m, NBG_LOAD_STATES_TABLE, rop.state, &rstate) ||
            !nbg_model_table(m, NBG_LOAD_STATES_TABLE, sop.state, &sstate) ||
            !sp_decode_state(rstate, 1, 0, &rst) ||
            !sp_decode_state(sstate, 1, i + 2 == count, &sst)) return 0;

        if (rst.pairs != 4 || rst.flags != 0x0493e040u || rst.more != 0 ||
            rst.lo[0] != (1u << 16) || rst.hi[0] || rst.lo[1] || rst.hi[1] ||
            (rst.lo[2] != 0x15000410u && rst.lo[2] != 0x35000410u) || rst.hi[2] ||
            rst.lo[3] != want_red || rst.hi[3]) return 0;
        int is_max = (rst.lo[2] >> 29) & 1u;

        if (sst.pairs != 4 || sst.flags != 0x0493e040u || sst.more != 0 ||
            sst.lo[0] != (1u << 16) || sst.hi[0] != (2u << 17) ||
            sst.lo[1] || sst.hi[1] || sst.lo[2] != 0x00000400u || sst.hi[2] ||
            sst.lo[3] != want_sto || sst.hi[3]) return 0;

        uint32_t in_off = 0, out_off = 0;
        if (!decode_patches(m, &rop, rst.desc_off, 24, 1, &in_off) ||
            !decode_patches(m, &sop, sst.desc_off, 28, 2, &out_off) || out_off != written) return 0;

        uint32_t dr[48], ds[48];
        memcpy(dr, nn.data + (size_t)rop.index * sizeof dr, sizeof dr);
        memcpy(ds, nn.data + (size_t)sop.index * sizeof ds, sizeof ds);
        if (dr[0] != 0x80100046u || !sp_reserved_zero(dr, 0, 0) || !sp_valid_cache(m, dr) ||
            dr[18] != 0x10000000u || dr[20] != 0x3c000000u || dr[21] != 0x03ffffffu ||
            dr[22] != 0x00020000u || dr[28] != 0x04000000u || dr[31] != 0x8000u ||
            dr[35] != 0x07ffffffu) return 0;
        if (dr[2] != 0xf8000000u || dr[15] != 0x30000000u ||
            (dr[27] & ~((1u << 28) | 0xff0u)) != 0x0001500bu || ((dr[27] >> 4) & 255u) != rst.slot) return 0;
        int neg_r = (dr[27] >> 28) & 1u;

        uint32_t w = (dr[1] >> 6) & 8191u, h = dr[1] >> 19, n = dr[4] & 16383u;
        uint32_t tx = (dr[4] >> 18) & 127u, ty = dr[4] >> 25;
        if (!w || !h || !n || n > SP_BIN_V11_LANES || (dr[1] & 63u) != 5u ||
            dr[3] != ((h << 19) | (w << 6) | 4u) || ((dr[4] >> 14) & 15u) != 1u ||
            !tx || tx > w || !ty || ty > h || tx * ty > 320u) return 0;
        uint32_t area = w * h, src_plane = 2u * area;
        if ((dr[16] & 0xffffu) != 2u * w ||
            ((dr[16] >> 16) | ((dr[26] & 0xffffu) << 16)) != src_plane ||
            dr[17] != 4u * w || (dr[8] & 0xffffu) != 0x1000u ||
            ((dr[8] >> 16) | (dr[26] & 0xffff0000u)) != 4u * area ||
            (dr[19] & 0xf3ffffffu) != 0x03ffffffu ||
            (((dr[19] >> 26) & 1u) != (src_plane % 64u == 0)) ||
            (((dr[19] >> 27) & 1u) != (area % 16u == 0))) return 0;

        if (ds[0] != 0x80100046u || !sp_reserved_zero(ds, 0, 0) || !sp_valid_cache(m, ds) ||
            ds[1] != 0x80053u || ds[3] != 0x80044u || ds[4] != dr[4] ||
            ds[8] != 0x21000u || ds[16] != 0x40004u || (ds[17] & 0x00ffffffu) != 2u ||
            ds[18] != 0x10000000u || ds[19] != 0x87ffffffu || ds[20] != 0x30000000u ||
            ds[21] != 0x03ffffffu || ds[26] || ds[28] != 0x04000000u ||
            ds[31] != 0xf800u || ds[35] != 0x07ffffffu) return 0;
        if ((ds[2] & 0x03ffffffu) || (ds[15] & 0xc03fffffu) != 0x80000u ||
            (ds[22] & 0xfc03ffffu) != 0x20000u ||
            (ds[27] & ~((1u << 30) | (1u << 28) | 0xff0u)) != 0x00015000u || ((ds[27] >> 4) & 255u) != sst.slot) return 0;
        int neg_s = (ds[27] >> 28) & 1u;

        float rlo, rhi, slo, shi, gain = sp_bits_f32(nbg_add_left(ds));
        if (!__builtin_isnormal(gain) || gain <= 0.0f ||
            !sp_clamp_bounds(dr, &rlo, &rhi) || !sp_clamp_bounds(ds, &slo, &shi)) return 0;
        if (neg_s) gain = -gain;

        uint64_t work = (uint64_t)n * area;
        if (work > steps || in_off > x->logical_bytes ||
            (uint64_t)n * src_plane > x->logical_bytes - in_off ||
            out_off > y->logical_bytes || (uint64_t)n * 2u > y->logical_bytes - out_off) return 0;

        const struct reduce_pass pass = {
            .w = w, .h = h, .n = n, .tx = tx, .ty = ty, .row_stride = 2 * w,
            .plane_stride = src_plane, .in_off = in_off, .half = 1,
            .maximum = is_max, .negate = neg_r, .clamp = 1, .lo = rlo, .hi = rhi
        };
        if (!reduce_tiles(&pass, in, v11)) return 0;
        for (uint32_t ch = 0; ch < n; ++ch) {
            float v = v11[ch] * gain;
            if (v < slo) v = slo;
            if (v > shi) v = shi;
            uint16_t hbits = sp_narrow(v);
            memcpy(out + out_off + 2u * ch, &hbits, 2);
        }
        written += 2u * n;
    }
    return written == y->logical_bytes;
}

/* Two-pass SP row-broadcast binary (sp_row: Add, Sub, Mul). */
static int run_rows(const struct nbg_model *m, struct nbg_span nn,
                             const struct nbg_tensor in_t[2], const struct nbg_tensor *y,
                             const uint8_t *in_base[2], uint8_t *out, uint32_t steps)
{
    if (m->header.operation_count != 3 || y->format != 5) return 0;

    struct nbg_operation op0, op1;
    struct nbg_span s0, s1;
    struct sp_state st0, st1;
    if (!nbg_model_operation(m, 1, &op0) || op0.kind != 6 || op0.patch_count != 2 ||
        !nbg_model_operation(m, 2, &op1) || op1.kind != 6 || op1.patch_count != 3 ||
        ((uint64_t)op0.index + 1) * 192u > nn.bytes ||
        ((uint64_t)op1.index + 1) * 192u > nn.bytes ||
        !nbg_model_table(m, NBG_LOAD_STATES_TABLE, op0.state, &s0) ||
        !nbg_model_table(m, NBG_LOAD_STATES_TABLE, op1.state, &s1) ||
        !sp_decode_state(s0, 1, 0, &st0) || !sp_decode_state(s1, 1, 1, &st1)) return 0;

    /* Pass 0 program: load scaled 1-D row into V11. */
    if (st0.pairs != 4 || st0.flags != 0x0493e040u || st0.more != 0 ||
        st0.lo[0] != (1u << 16) || st0.hi[0] || st0.lo[1] || st0.hi[1] ||
        st0.lo[2] != 0x00000410u || st0.hi[2] ||
        st0.lo[3] != (sp_unit(2, 11, 3, 0) << 16) || st0.hi[3]) return 0;

    struct nbg_patch p0[2], p1[3];
    for (uint32_t j = 0; j < 2; ++j)
        if (!nbg_model_patch(m, op0.first_patch + j, &p0[j])) return 0;
    for (uint32_t j = 0; j < 3; ++j)
        if (!nbg_model_patch(m, op1.first_patch + j, &p1[j])) return 0;
    if (!sp_patch_cmd_ok(&p0[0], st0.desc_off) || !sp_patch_meta_ok(&p0[1]) ||
        p0[1].destination != 24 || p0[1].source != 1 || p0[1].index < 0 || p0[1].index > 1 ||
        p0[1].source_offset || p0[1].transformed) return 0;
    unsigned vec_port = (unsigned)p0[1].index, str_port = vec_port ^ 1u;
    if (!sp_patch_cmd_ok(&p1[0], st1.desc_off) || !sp_patch_meta_ok(&p1[1]) || !sp_patch_meta_ok(&p1[2]) ||
        p1[1].destination != 24 || p1[1].source != 1 || (unsigned)p1[1].index != str_port ||
        p1[1].source_offset || p1[1].transformed ||
        p1[2].destination != 28 || p1[2].source != 2 || p1[2].index ||
        p1[2].source_offset || p1[2].transformed) return 0;

    uint32_t d0[48], d1[48];
    memcpy(d0, nn.data + (size_t)op0.index * sizeof d0, sizeof d0);
    memcpy(d1, nn.data + (size_t)op1.index * sizeof d1, sizeof d1);
    uint32_t w = (d0[1] >> 6) & 8191u, h0 = d0[1] >> 19, c0 = d0[4] & 16383u;
    uint32_t w1 = (d1[1] >> 6) & 8191u, rows = d1[1] >> 19, planes = d1[4] & 16383u;
    if (!w || w > 127u || h0 != 1u || c0 != 1u || w1 != w || !rows || !planes) return 0;

    /* Decode Pass 1 SP program directly: operation (MUL vs ADD) and width tier. */
    int is_mul = -1;
    if (st1.flags != 0x0493e040u || st1.more != 0 || st1.lo[2] != 0x00000400u || st1.hi[2]) return 0;
    if (w <= 16u && st1.pairs == 7 && st1.lo[0] == ((1u << 16) | 3u) && !st1.hi[0] &&
        !st1.lo[1] && !st1.hi[1] && !st1.lo[3] && st1.hi[3] == sp_unit(1, 2, 11, 0) &&
        !st1.lo[4] && !st1.hi[4] && !st1.lo[5] && !st1.hi[5] &&
        st1.lo[6] == (sp_unit(1, 0, 2, 0) << 16) && !st1.hi[6]) is_mul = 1;
    else if (w > 16u && w <= 32u && st1.pairs == 8 && st1.lo[0] == ((2u << 16) | 3u) && !st1.hi[0] &&
             !st1.lo[1] && !st1.hi[1] && !st1.lo[3] && st1.hi[3] == sp_unit(1, 1, 11, 0) &&
             !st1.lo[4] && st1.hi[4] == sp_unit(1, 2, 11, 0) && !st1.lo[5] && !st1.hi[5] &&
             st1.lo[6] == (sp_unit(1, 0, 1, 0) << 16) && !st1.hi[6] &&
             st1.lo[7] == (sp_unit(1, 0, 2, 0) << 16) && !st1.hi[7]) is_mul = 1;
    else if (w > 32u && st1.pairs == 5 && st1.lo[0] == (2u << 16) && !st1.hi[0] &&
             !st1.lo[1] && !st1.hi[1] &&
             st1.lo[3] == (sp_unit(1, 0, 11, 0) << 16) && st1.hi[3] == sp_unit(1, 11, 11, 0) &&
             !st1.lo[4] && !st1.hi[4]) is_mul = 1;
    else if (w <= 16u && st1.pairs == 5 && st1.lo[0] == ((1u << 16) | 1u) && !st1.hi[0] &&
             st1.lo[1] == (3u | (3u << 8)) && !st1.hi[1] &&
             !st1.lo[3] && st1.hi[3] == sp_unit(1, 2, 11, 0) &&
             st1.lo[4] == ((sp_unit(2, 1, 3, 0) << 16) | sp_unit(1, 0, 2, 1)) && !st1.hi[4]) is_mul = 0;
    else {
        unsigned cycles = w <= 32 ? 3 : 2;
        if (w <= 16 || st1.pairs != cycles + 3 || st1.lo[0] != (cycles << 16) || st1.hi[0] ||
            st1.lo[1] != (1u | ((cycles + 1) << 8)) || st1.hi[1] ||
            st1.lo[3] != ((sp_unit(2, 1, 3, 0) << 16) | sp_unit(1, 11, 4, 11)) ||
            st1.hi[3] != sp_unit(1, 2, 11, 0) ||
            st1.lo[4] != sp_unit(1, 0, 2, 1) || st1.hi[4] || st1.lo[5] || st1.hi[5]) return 0;
        is_mul = 0;
    }

    unsigned want_fmt = is_mul ? 5u : 1u;
    if (in_t[vec_port].format != want_fmt || in_t[str_port].format != want_fmt) return 0;

    uint32_t row_b = 2u * w, plane_b = row_b * rows;
    uint64_t total_elems = (uint64_t)planes * rows * w;
    if (in_t[vec_port].logical_bytes != row_b || in_t[str_port].logical_bytes != total_elems * 2u ||
        y->logical_bytes != total_elems * 2u || total_elems > steps) return 0;

    /* Validate both descriptors' layout, format, scale and clamp words. */
    if (d0[0] != 0x80100046u || d1[0] != 0x80100046u ||
        !sp_reserved_zero(d0, 0, 0) || !sp_reserved_zero(d1, 0, 0) ||
        !sp_valid_cache(m, d0) || !sp_valid_cache(m, d1)) return 0;
    if (d0[4] != ((1u << 25) | (w << 18) | 0x4001u) ||
        d1[4] != ((1u << 25) | (w << 18) | 0x4000u | planes) ||
        (d0[3] >> 6) != (d0[1] >> 6) || (d1[3] >> 6) != (d1[1] >> 6) ||
        (d0[1] & 63u) != (is_mul ? 0u : 5u) || (d0[3] & 63u) != (is_mul ? 0u : 4u) ||
        (d1[1] & 63u) != (is_mul ? 0u : 5u) || (d1[3] & 63u) != (is_mul ? 0u : 4u) ||
        (d0[15] & 0xcfffffffu) != (is_mul ? 0x180000u : 0u) ||
        (d1[15] & 0xcfffffffu) != (is_mul ? 0x380000u : 0x200000u)) return 0;
    if (d0[8] != (((4u * w) << 16) | 0x1001u) || d0[16] != ((row_b << 16) | row_b) || d0[17] != 4u * w ||
        d0[18] != (1u << 28) || d0[20] != 0x3c000000u || d0[21] != 0x03ffffffu ||
        d0[22] != 0x20000u || d0[26] || d0[28] != (5u << 26) || d0[31] != 0x8000u ||
        d0[35] != 0x07ffffffu || (d0[2] & 0x07ffffffu) ||
        (d0[27] & ~((1u << 30) | (1u << 28) | 0xff0u)) != 0x00015008u || ((d0[27] >> 4) & 255u) != st0.slot) return 0;
    if (d1[8] != ((plane_b << 16) | 0x1001u) || d1[16] != ((plane_b << 16) | row_b) || d1[17] != row_b ||
        d1[18] != (1u << 28) || d1[20] != 0x38000000u || d1[21] != 0x03ffffffu ||
        d1[22] != 0x20000u || d1[26] != ((plane_b & 0xffff0000u) | (plane_b >> 16)) ||
        d1[28] != (5u << 26) || d1[31] != 0xf800u || d1[35] != 0x07ffffffu || (d1[2] & 0x07ffffffu) ||
        (d1[27] & ~((1u << 30) | (1u << 28) | 0xff0u)) != 0x00015000u || ((d1[27] >> 4) & 255u) != st1.slot) return 0;
    if ((d0[19] & 0xf3ffffffu) != 0x03ffffffu || (d1[19] & 0xf3ffffffu) != 0x03ffffffu) return 0;

    int neg0 = (d0[27] >> 28) & 1u, neg1 = (d1[27] >> 28) & 1u;
    if (is_mul && (neg0 || neg1)) return 0;
    uint32_t exp0 = nbg_add_left(d0) >> 23;
    uint32_t exp1 = nbg_add_left(d1) >> 23;
    float scale0, scale1, lo0, hi0, lo1, hi1;
    if (!sp_pow2_from_exp(exp0, neg0, &scale0) || !sp_pow2_from_exp(exp1, neg1, &scale1) ||
        !sp_clamp_bounds(d0, &lo0, &hi0) || !sp_clamp_bounds(d1, &lo1, &hi1)) return 0;

    float v11[127];
    const uint8_t *vsrc = in_base[vec_port];
    for (uint32_t c = 0; c < w; ++c) {
        float x;
        if (!read_scalar(vsrc + 2u * c, want_fmt, 0, &x)) return 0;
        float v = x * scale0;
        if (v < lo0) v = lo0;
        if (v > hi0) v = hi0;
        v11[c] = v;
    }

    const uint8_t *ssrc = in_base[str_port];
    for (uint64_t i = 0; i < total_elems; ++i) {
        float x;
        if (!read_scalar(ssrc + 2 * i, want_fmt, 0, &x)) return 0;
        float result = v11[i % w];
        if (is_mul) result *= x;
        else {
            float scaled = x * scale1;
            if (scaled < lo1) scaled = lo1;
            if (scaled > hi1) scaled = hi1;
            result += scaled;
        }
        if (__builtin_isnan(result)) return 0;
        int16_t code = npu_output_code(result);
        memcpy(out + 2 * i, &code, 2);
    }
    return 1;
}

/* Binary SP Add/Sub, pointwise INT16 Mul, and SRAM-linked Mul+Add / Add+Mul chains. */
static int run_pointwise(const struct nbg_model *m, struct nbg_span nn,
                                  const struct nbg_tensor in_t[3], const struct nbg_tensor *y,
                                  const uint8_t *in_base[3], uint8_t *out, uint32_t steps)
{
    uint32_t count = m->header.operation_count;
    if ((y->format != 1 && y->format != 5) || (y->logical_bytes & 1u)) return 0;
    for (unsigned k = 0; k < m->header.input_count; ++k)
        if ((in_t[k].format != 1 && in_t[k].format != 5) || (in_t[k].logical_bytes & 1u)) return 0;

    uint8_t *sram = NULL;
    uint32_t sram_size = m->header.vip_sram_bytes;
    uint32_t sram_base = 0, sram_end = 0, sram_bytes = 0;
    uint32_t written = 0;

    for (uint32_t i = 1; i < count; ++i) {
        struct nbg_operation op;
        struct nbg_span state;
        struct sp_state st;
        if (!nbg_model_operation(m, i, &op) || (op.kind != 6 && op.kind != 2) ||
            op.patch_count < 4 || op.patch_count > 6 ||
            ((uint64_t)op.index + 1) * 192u > nn.bytes ||
            !nbg_model_table(m, NBG_LOAD_STATES_TABLE, op.state, &state) ||
            !sp_decode_state(state, op.kind == 6, i + 1 == count, &st)) goto fail;

        float offset = 0.0f;
        if (op.kind == 6) {
            if (st.pairs != 6 || st.flags != 0x04b3f040u || st.more != 0 ||
                st.lo[0] != 0x00020001u || st.hi[0] != (1u << 17) ||
                st.lo[1] != 0x00000603u || st.hi[1] ||
                st.lo[2] != 0x00000400u || st.hi[2] ||
                st.lo[3] || (st.hi[3] != 0x4500u && st.hi[3] != 0x4580u) ||
                st.lo[4] != 0x21301221u || st.hi[4] ||
                st.lo[5] != 0x12041025u || st.hi[5]) goto fail;
            offset = st.hi[3] == 0x4580u ? -0.0f : 0.0f;
        } else {
            if (st.pairs != 0 || st.flags != 0x04b3f040u) goto fail;
        }

        int seen_cmd = 0;
        struct nbg_patch pa = {0}, pa_end = {0}, pb = {0}, pb_end = {0}, py = {0}, py_end = {0};
        for (uint32_t j = 0; j < op.patch_count; ++j) {
            struct nbg_patch p;
            if (!nbg_model_patch(m, op.first_patch + j, &p)) goto fail;
            if (p.kind == 0) {
                if (seen_cmd || !sp_patch_cmd_ok(&p, st.desc_off)) goto fail;
                seen_cmd = 1;
            } else if (!sp_patch_meta_ok(&p) || !p.source) goto fail;
            else if (p.destination == 24 && !p.transformed && !pa.source) pa = p;
            else if (p.destination == 84 && p.transformed == 1 && !pa_end.source) pa_end = p;
            else if (p.destination == 136 && !p.transformed && !pb.source) pb = p;
            else if (p.destination == 140 && p.transformed == 1 && !pb_end.source) pb_end = p;
            else if (p.destination == 28 && !p.transformed && !py.source) py = p;
            else if (p.destination == 76 && p.transformed == 1 && !py_end.source) py_end = p;
            else goto fail;
        }
        if (!seen_cmd || !pa.source || !pb.source || !py.source) goto fail;
        if ((pa.source != 1 && pa.source != 8) || (pb.source != 1 && pb.source != 8) ||
            (py.source != 2 && py.source != 8) ||
            pa_end.source != (pa.source == 8 ? 8 : 0) ||
            pb_end.source != (pb.source == 8 ? 8 : 0) ||
            py_end.source != (py.source == 8 ? 8 : 0) ||
            (pa.source == 8 && pb.source == 8) ||
            (py.source == 8 && (pa.source == 8 || pb.source == 8))) goto fail;

        uint32_t d[48];
        memcpy(d, nn.data + (size_t)op.index * sizeof d, sizeof d);
        if (d[0] != 0x80100046u || !sp_reserved_zero(d, 1, 0) || !sp_valid_cache(m, d) ||
            d[22] != (1u << 17) || (d[2] & 0x07ffffffu) || (d[15] & 0xcfc7ffffu) ||
            d[28] != ((op.kind == 2 ? 1u : 3u) << 26) ||
            (d[31] != 0x8000u && d[31] != 0xf800u)) goto fail;

        uint32_t w = (d[1] >> 6) & 8191u, h = d[1] >> 19, c = d[4] & 16383u;
        uint32_t tx = (d[4] >> 18) & 127u, ty = d[4] >> 25;
        if (!w || !h || !c || (d[3] >> 6) != (d[1] >> 6) || ((d[4] >> 14) & 15u) != 1u ||
            !tx || tx > w || !ty || ty > h || tx * ty > 320u) goto fail;
        uint32_t row = 2u * w, plane = row * h;
        uint64_t elems = (uint64_t)c * h * w, bytes = elems * 2u;
        if (elems > steps || d[16] != ((plane << 16) | row) || d[32] != d[16] ||
            d[17] != row || (d[8] >> 16) != (plane & 0xffffu) ||
            d[26] != ((plane & 0xffff0000u) | (plane >> 16)) ||
            d[36] != (plane & 0xffff0000u)) goto fail;

        /* Validate SRAM ring and external patch bounds for A, B and Y. */
        const uint8_t *buf_a = NULL, *buf_b = NULL;
        uint8_t *buf_y = NULL;
        uint32_t fmt_a = 0, fmt_b = 0, fmt_y = 0;

        if (pa.source == 1) {
            if ((unsigned)pa.index >= m->header.input_count ||
                pa.source_offset > in_t[pa.index].logical_bytes ||
                bytes > in_t[pa.index].logical_bytes - pa.source_offset ||
                (d[8] & 0xffffu) != 0x1001u ||
                d[20] != (op.kind == 2 ? (1u << 29) : 0u) || d[21] != 0x03ffffffu)
                goto fail;
            buf_a = in_base[pa.index] + pa.source_offset;
            fmt_a = in_t[pa.index].format;
        } else {
            uint64_t ring = (uint64_t)(d[20] & 0x03ffffffu) * 64u;
            if (!sram || pa.index != -1 || pa_end.index != -1 ||
                pa.source_offset != sram_base || pa_end.source_offset != sram_end ||
                bytes != sram_bytes || ring != (uint64_t)(sram_end - sram_base) ||
                (d[20] >> 26) || (d[8] & 0xffffu) != 0x1000u || d[13] || d[14] || d[21])
                goto fail;
            buf_a = sram;
            fmt_a = 5;
        }

        if (pb.source == 1) {
            uint32_t want35 = 0x03ffffffu | ((op.kind == 2 ? 17u : 5u) << 26);
            if ((unsigned)pb.index >= m->header.input_count ||
                pb.source_offset > in_t[pb.index].logical_bytes ||
                bytes > in_t[pb.index].logical_bytes - pb.source_offset ||
                d[33] != (plane % 64u == 0) || d[35] != want35) goto fail;
            buf_b = in_base[pb.index] + pb.source_offset;
            fmt_b = in_t[pb.index].format;
        } else {
            uint64_t ring = (uint64_t)d[33] * 32u;
            if (!sram || pb.index != -1 || pb_end.index != -1 ||
                pb.source_offset != sram_base || pb_end.source_offset != sram_end ||
                bytes != sram_bytes || ring != (uint64_t)(sram_end - sram_base) ||
                d[35] != (17u << 26) || (d[14] > sram_base && d[13] < sram_end)) goto fail;
            buf_b = sram;
            fmt_b = 5;
        }

        if (py.source == 2) {
            if (py.index || py.source_offset != written || py.source_offset > y->logical_bytes ||
                bytes > y->logical_bytes - py.source_offset ||
                d[18] != (1u << 28) || (d[19] & 0xf3ffffffu) != 0x03ffffffu) goto fail;
            buf_y = out + py.source_offset;
            fmt_y = y->format;
            written += (uint32_t)bytes;
        } else {
            uint64_t ring = (uint64_t)(d[18] & 0x03ffffffu) * 64u;
            if (py.index != -1 || py_end.index != -1 || !sram_size ||
                py.source_offset >= py_end.source_offset || py_end.source_offset > sram_size ||
                (py.source_offset & 255u) || (py_end.source_offset & 255u) ||
                ring != (uint64_t)(py_end.source_offset - py.source_offset) ||
                bytes > ring || (d[18] >> 26) != 4u || (d[19] & ~(1u << 26)) ||
                (d[14] > py.source_offset && d[13] < py_end.source_offset)) goto fail;
            /* A dispatch either produces or consumes the private INT16 image.
             * Only the last producer is live, so allocate its logical bytes. */
            if (bytes > sram_bytes) {
                uint8_t *next = realloc(sram, bytes);
                if (!next) goto fail;
                sram = next;
            }
            buf_y = sram;
            fmt_y = 5u; /* SRAM intermediate is signed fixed-point INT16. */
            sram_base = py.source_offset;
            sram_end = py_end.source_offset;
            sram_bytes = (uint32_t)bytes;
        }

        uint32_t fmt1 = d[1] & 63u, fmt3 = d[3] & 63u, fmt15 = d[15] & 0x380000u;
        uint32_t exp_a = nbg_add_left(d) >> 23;
        float scale_a, lo, hi;
        if (!sp_pow2_from_exp(exp_a, 0, &scale_a) || !sp_clamp_bounds(d, &lo, &hi)) goto fail;

        if (op.kind == 2) {
            if (fmt_a != 5u || fmt_b != 5u || fmt_y != 5u ||
                fmt1 != 0u || fmt3 != 0u || fmt15 != 0x380000u ||
                d[23] || (d[27] & ~(1u << 30)) != 0x00015000u) goto fail;
            for (uint64_t e = 0; e < elems; ++e) {
                int16_t a, b;
                memcpy(&a, buf_a + 2 * e, 2);
                memcpy(&b, buf_b + 2 * e, 2);
                float prod = ((float)a * (float)b) * scale_a;
                int16_t q = npu_output_code(prod);
                memcpy(buf_y + 2 * e, &q, 2);
            }
        } else {
            if ((d[23] & 0x01ffffffu) || (d[27] & ~((1u << 31) | (1u << 30) | (1u << 29) | 0xff0u)) != 0x00015000u ||
                ((d[27] >> 4) & 255u) != st.slot) goto fail;
            int sub = (d[27] >> 29) & 1u;
            uint32_t exp_b = nbg_add_right(d) >> 23;
            float scale_b;
            if (!sp_pow2_from_exp(exp_b, sub, &scale_b)) goto fail;
            if (fmt_y == 1u) {
                if (fmt_a != 1u || fmt_b != 1u || fmt1 != 21u || fmt3 != 4u || fmt15 != 0u)
                    goto fail;
            } else {
                uint32_t want1 = fmt_a == 1u ? 5u : 0u;
                uint32_t want3 = fmt_a == 1u ? 4u : 0u;
                uint32_t want15 = fmt_a == 1u ? 0x200000u : 0x380000u;
                if (fmt1 != want1 || fmt3 != want3 || fmt15 != want15) goto fail;
            }
            for (uint64_t e = 0; e < elems; ++e) {
                float va, vb;
                if (!read_scalar(buf_a + 2 * e, fmt_a, fmt_y == 1, &va) ||
                    !read_scalar(buf_b + 2 * e, fmt_b, fmt_y == 1, &vb)) goto fail;
                float ta = va * scale_a;
                if (ta < lo) ta = lo;
                if (ta > hi) ta = hi;
                float sum = (ta + vb * scale_b) + offset;
                if (__builtin_isnan(sum)) goto fail;
                if (fmt_y == 1u) {
                    uint16_t hy = sp_narrow(sum);
                    memcpy(buf_y + 2 * e, &hy, 2);
                } else {
                    int16_t qy = npu_output_code(sum);
                    memcpy(buf_y + 2 * e, &qy, 2);
                }
            }
        }
    }
    free(sram);
    return written == y->logical_bytes;
fail:
    free(sram);
    return 0;
}

int sp_binary(const struct nbg_model *m, const void *input, void *output, uint32_t steps)
{
    if (!m || !input || !output || !steps) return 0;
    const struct nbg_model_header *h = &m->header;
    if (!h->input_count || h->input_count > 3 || h->output_count != 1 ||
        h->pool_bytes || h->nn_bytes != 192u || h->operation_count < 2u ||
        m->sections[NBG_COEFF_TABLE].bytes || m->sections[NBG_COEFF].bytes ||
        m->sections[NBG_PPU_INSTR_TABLE].bytes || m->sections[NBG_DYNA_IO_TABLE].bytes ||
        m->sections[NBG_SH].bytes || m->sections[NBG_TP].bytes) return 0;

    struct nbg_operation init, first;
    struct nbg_span nn;
    struct nbg_tensor in_t[3], y;
    const uint8_t *in_base[3] = {NULL};
    if (!nbg_model_operation(m, 0, &init) || init.kind != 0xffffu ||
        !nbg_model_operation(m, 1, &first) || (first.kind != 6 && first.kind != 2) ||
        !nbg_model_section(m, NBG_NN, &nn) ||
        !nbg_model_tensor(m, NBG_OUTPUT, 0, &y) || !y.logical_bytes) return 0;

    const uint8_t *cursor = input;
    for (unsigned k = 0; k < h->input_count; ++k) {
        if (!nbg_model_tensor(m, NBG_INPUT, k, &in_t[k]) || !in_t[k].logical_bytes) return 0;
        in_base[k] = cursor;
        cursor += in_t[k].logical_bytes;
    }

    if (h->input_count == 1) {
        if (first.kind != 6) return 0;
        if (first.patch_count == 3)
            return run_convert(m, nn, &in_t[0], &y, in_base[0], output, steps);
        if (first.patch_count == 2 && in_t[0].format != 1)
            return run_mean(m, nn, &in_t[0], &y, input, output, steps);
        if (first.patch_count == 2)
            return run_half_reduce(m, nn, &in_t[0], &y, in_base[0], output, steps);
        return 0;
    }
    if (h->input_count == 2 && first.kind == 6 && first.patch_count == 2)
        return run_rows(m, nn, in_t, &y, in_base, output, steps);
    return run_pointwise(m, nn, in_t, &y, in_base, output, steps);
}
