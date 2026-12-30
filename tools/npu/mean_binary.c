/* Direct packet emulator for byte reduction and lookup SP dispatches.
 * Decodes load-state packets, SP program pairs, patches and descriptors
 * directly from the NBG binary without calling the compiler or checking names. */
#include "nbg_model.h"
#include "nbg_pointwise.h"
#include "sp.h"
#include "activation.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum { MEAN_V11_LANES = 64 * 16, MEAN_SRAM_BASE = 96 * 1024 };

struct sp_state {
    uint32_t slot;
    uint32_t lo[4], hi[4];
    uint32_t desc_patch_off;
};

struct reduce_pass {
    uint32_t w, h, n, tx, ty;
    uint32_t row_stride, plane_stride, in_off;
    int in_sign, xz, clamp;
    float lo, hi;
};

struct store_pass {
    uint32_t n, out_plane_stride, out_off;
    int out_sign, yz_biased, clamp;
    float gain, lo, hi;
};

static uint32_t load_u32(const unsigned char *p)
{
    uint32_t v;
    memcpy(&v, p, sizeof v);
    return v;
}

static int valid_sram_window(const struct nbg_model *m, const uint32_t d[48])
{
    if (!d[13] && !d[14]) return 1;
    return d[13] >= MEAN_SRAM_BASE && d[13] <= d[14] && d[14] <= m->header.vip_sram_bytes;
}

static int reserved_words_zero(const uint32_t d[48], uint32_t word23)
{
    static const uint8_t unused[] = {5, 6, 7, 9, 10, 11, 12, 24, 25, 32, 33, 34};
    if (d[23] != word23) return 0;
    for (size_t i = 0; i < sizeof unused; ++i)
        if (d[unused[i]]) return 0;
    for (unsigned i = 36; i < 48; ++i)
        if (d[i]) return 0;
    return 1;
}

/* Parse Vivante LOAD_STATE packets and recover SP program slot, four
 * 64-bit program words (three control pairs plus one loop instruction),
 * execution mode, and the descriptor-address patch destination. */
static int decode_sp_state(struct nbg_span state, int is_last, struct sp_state *out)
{
    if (!state.data || state.bytes < 8 || (state.bytes & 3u)) return 0;
    uint32_t words = (uint32_t)(state.bytes / 4);
    uint32_t pos = 0, cur_lo = 0, flags = 0, commit = 0, more = 0;
    unsigned pairs = 0;
    int has_slot = 0, have_lo = 0, has_flags = 0, has_commit = 0, has_desc = 0, has_kick = 0;
    memset(out, 0, sizeof *out);

    while (pos < words) {
        uint32_t cmd = load_u32(state.data + pos * 4);
        ++pos;
        if ((cmd & 0xfc000000u) != 0x08000000u) return 0;
        uint32_t count = (cmd >> 16) & 0x3ffu;
        uint32_t reg = cmd & 0xffffu;
        if (!count || count > words - pos) return 0;
        for (uint32_t k = 0; k < count; ++k) {
            uint32_t r = reg + k;
            uint32_t off = (pos + k) * 4;
            uint32_t val = load_u32(state.data + off);
            switch (r) {
            case 0x0e5bu:
                if (has_slot || pairs || val > 255u) return 0;
                out->slot = val;
                has_slot = 1;
                break;
            case 0x0e5cu:
                if (!has_slot || have_lo || pairs == 4 || has_desc) return 0;
                cur_lo = val;
                have_lo = 1;
                break;
            case 0x0e5du:
                if (!have_lo) return 0;
                out->lo[pairs] = cur_lo;
                out->hi[pairs] = val;
                ++pairs;
                have_lo = 0;
                break;
            case 0x0e4cu:
                if (has_flags || have_lo) return 0;
                flags = val;
                has_flags = 1;
                break;
            case 0x0e5au:
                if (has_commit || have_lo) return 0;
                commit = val;
                has_commit = 1;
                break;
            case 0x0428u:
                if (has_desc || have_lo) return 0;
                out->desc_patch_off = off;
                more = val;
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
            if (pos >= words || load_u32(state.data + pos * 4)) return 0;
            ++pos;
        }
    }
    if (!has_slot || have_lo || pairs != 4 || !has_flags || !has_commit || !has_desc) return 0;
    if ((flags != 0x0493e040u && flags != 0x04b3e040u) || commit != 0x00451440u) return 0;
    return (more == 0 && has_kick) || (more == 1 && !has_kick && !is_last);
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
        !decode_sp_state(state, 0, &st) ||
        !decode_patches(m, &op, st.desc_patch_off, 24u, 1u, &r->in_off)) return 0;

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
        d[35] != 0x07ffffffu || !reserved_words_zero(d, 0) || !valid_sram_window(m, d)) return 0;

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
        ((d[4] >> 14) & 15u) != 1u || !r->n || r->n > MEAN_V11_LANES ||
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
        !decode_sp_state(state, is_last, &st) ||
        !decode_patches(m, &op, st.desc_patch_off, 28u, 2u, &s->out_off)) return 0;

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
        d[35] != 0x07ffffffu || !reserved_words_zero(d, 0) || !valid_sram_window(m, d)) return 0;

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

static int execute_pair(const struct reduce_pass *r, const struct store_pass *s,
                        const uint8_t *in, uint8_t *out)
{
    float v11[MEAN_V11_LANES];
    int in_mask = r->in_sign ? 128 : 0;
    int out_mask = s->out_sign ? 128 : 0;

    for (uint32_t ch = 0; ch < r->n; ++ch) {
        const uint8_t *plane = in + r->in_off + (uint64_t)ch * r->plane_stride;
        float acc = 0.0f;
        for (uint32_t y0 = 0; y0 < r->h; y0 += r->ty) {
            uint32_t y1 = y0 + r->ty < r->h ? y0 + r->ty : r->h;
            for (uint32_t x0 = 0; x0 < r->w; x0 += r->tx) {
                uint32_t x1 = x0 + r->tx < r->w ? x0 + r->tx : r->w;
                float lanes[16];
                unsigned lane = 0;
                for (uint32_t py = y0; py < y1; ++py) {
                    const uint8_t *row = plane + (uint64_t)py * r->row_stride;
                    for (uint32_t px = x0; px < x1; ++px) {
                        int centered = (int)(row[px] ^ in_mask) - in_mask - r->xz;
                        float v = (float)centered;
                        if (r->clamp) {
                            if (v < r->lo) v = r->lo;
                            if (v > r->hi) v = r->hi;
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
        load_u32(table.data + 4096) != 0x22000000u ||
        load_u32(table.data + 4100) || load_u32(table.data + 4104)) return 0;
    uint8_t codes[256];
    for (unsigned i = 0; i < 256; ++i) {
        uint32_t raw = load_u32(table.data + 4 * (768 + i));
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
            !decode_sp_state(state, 1, &st)) return 0;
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
            !reserved_words_zero(d, 0x0e000002u) || !valid_sram_window(m, d)) return 0;
        const uint32_t dest[] = {st.desc_patch_off, 24, 28, 20};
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

int mean_binary(const struct nbg_model *m, const void *input, void *output, uint32_t steps)
{
    if (!m || !input || !output || !steps) return 0;
    if (m->header.input_count != 1 || m->header.output_count != 1 ||
        m->header.pool_bytes || m->header.nn_bytes != 192u ||
        m->header.operation_count < 3u || ((m->header.operation_count - 1u) & 1u)) return 0;
    if (m->sections[NBG_COEFF_TABLE].bytes || m->sections[NBG_COEFF].bytes ||
        m->sections[NBG_PPU_INSTR_TABLE].bytes || m->sections[NBG_DYNA_IO_TABLE].bytes ||
        m->sections[NBG_SH].bytes || m->sections[NBG_TP].bytes) return 0;

    struct nbg_operation init;
    struct nbg_span nn;
    struct nbg_tensor x, y;
    if (!nbg_model_operation(m, 0, &init) || init.kind != 0xffffu ||
        !nbg_model_section(m, NBG_NN, &nn) ||
        !nbg_model_tensor(m, NBG_INPUT, 0, &x) ||
        !nbg_model_tensor(m, NBG_OUTPUT, 0, &y) ||
        (x.format != 2u && x.format != 3u) || (y.format != 2u && y.format != 3u) ||
        !x.logical_bytes || !y.logical_bytes) return 0;

    /* Each pair writes the next group of channels. The caller discards
     * partial data on failure, so decode each packet just once. */
    uint32_t count = m->header.operation_count, written = 0;
    for (uint32_t i = 1; i < count; i += 2) {
        struct reduce_pass r;
        struct store_pass s;
        if (!decode_reduce(m, nn, &x, i, steps, &r) ||
            !decode_store(m, nn, &y, i + 1, i + 2 == count, r.n, steps, &s) ||
            s.out_off != written || s.out_plane_stride != 1 ||
            !execute_pair(&r, &s, input, output)) return 0;
        written += s.n;
    }
    return written == y.logical_bytes;
}
