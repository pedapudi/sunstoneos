/* Resolve image addresses only within emulator scratch. Verify
 * command and cache controls by canonical reconstruction for native
 * programs and by digest for the published legacy models. The SDK
 * image paths add semantic checks after host assembly. */
#include "legacy.h"
#include "nbg_image.h"
#include "softmax.h"
#include "sp.h"
#include "encoding.h"
#include "coeff.h"
#include "a733_storage_digest.h"
#include <string.h>

enum { CORES = 8, GROUP = NPU_COEFF_GROUP, NO_RING = (1u << 26) - 1 };

struct image {
    uint8_t *data;
    unsigned base, end, ring;
    unsigned width, height, channels, row, plane, lanes;
};

struct memory {
    uint8_t *region[9];
    unsigned size[9];
    int sdk, i8, resident;
    unsigned acc_dst; /* INT16 accumulator destination, zero for byte images. */
#ifdef NBG_MODEL_OFFLINE
    uint32_t steps;
    unsigned ports, offset[NPU_CONCAT_INPUTS + 1], input_rows;
    struct { unsigned base, end, bytes, zero; } previous;
#endif
};

/* Channel groups are adjacent in each pixel. Plane pitch is the
 * distance between successive groups, row pitch counts pixels. */
static unsigned channel(const struct image *a, unsigned c)
{
    return a->lanes == 1 ? c*a->plane : c/a->lanes*a->plane + c%a->lanes;
}

static unsigned address(const struct image *a, unsigned offset)
{
    unsigned p = a->base + offset;
    return p < a->end ? p : p - a->ring;
}

/* Each descriptor spans at most one turn of a ring. The image's starting
 * address can advance between tiles while the exclusive end stays fixed. */
static int bind_image(struct image *a, const struct memory *mem, const struct nbg_patch *base,
                      const struct nbg_patch *end, unsigned cell)
{
    unsigned region = base->source;
    if (region > 8 || !mem->region[region] || base->transformed) return 0;
    a->data = mem->region[region];
    a->base = base->source_offset;
    a->end = mem->size[region];
#ifdef NBG_MODEL_OFFLINE
    if (mem->ports && region == 1) {
        if ((unsigned)base->index >= mem->ports || a->ring) return 0;
        a->data += mem->offset[base->index];
        a->end = mem->offset[base->index + 1] - mem->offset[base->index];
    } else
#endif
    if (base->index != (region <= 2 ? 0 : -1)) return 0;
    if (a->ring && region == 1) {
        /* A padded input ring spans the entire packed tensor. No
         * logical pixel crosses its end, so only map the tensor bytes. */
        if (end->source != region || end->index || end->transformed != 1 ||
            end->source_offset != a->ring || a->ring < a->end) return 0;
        a->ring = 0;
    } else if (a->ring) {
        if (end->source != region || end->index != -1 || end->transformed != 1 ||
            end->source_offset > a->end || end->source_offset < a->ring ||
            a->base < end->source_offset - a->ring) return 0;
        a->end = end->source_offset;
    } else if (end->source) return 0;
    if (a->base >= a->end || !a->width || !a->height || !a->channels || !cell ||
        (uint64_t)cell * a->width > a->row || (uint64_t)a->row * a->height * a->lanes > a->plane) return 0;
    uint64_t span = (uint64_t)((a->channels - 1) / a->lanes) * a->plane +
                    ((uint64_t)(a->height - 1) * a->row + cell * a->width) * a->lanes;
    if (region <= 2) {
#ifdef NBG_MODEL_OFFLINE
        /* Packed input bands retain the pitch of the complete tensor. */
        if (mem->input_rows && region == 1)
            return a->plane == a->end && span <= a->end - a->base;
        /* External tiles can occupy part of a port. The readiness pass
         * checks that separate output tiles cover the full tensor. */
        if (mem->steps && !mem->sdk && (mem->ports || region == 2) &&
            !a->ring && a->lanes == 1 && a->row == (uint64_t)cell*a->width &&
            a->plane == (uint64_t)a->row*a->height)
            return span <= a->end - a->base;
#endif
        if (mem->sdk && (a->base || span != a->end)) return 0;
        return (uint64_t)a->end * a->lanes == (uint64_t)a->plane * a->channels &&
               span <= a->end - a->base;
    }
    if (a->lanes > 1 && a->ring) return 0;
    return span <= (a->ring ? a->ring : a->end - a->base);
}

/* Before computing anything, use one byte of readiness state per byte
 * of storage. Check every input before publishing any output of this op. */
enum access { READ_INPUT, WRITE_TILE, WRITE_ONCE };
static int ready(const struct image *a, unsigned cell, enum access access)
{
    for (unsigned c = 0; c < a->channels; ++c)
        for (unsigned y = 0; y < a->height; ++y)
            for (unsigned k = 0; k < a->width * cell; ++k) {
                uint8_t *p = a->data + address(a, channel(a,c) + (y*a->row + k)*a->lanes);
                if (access != READ_INPUT) {
                    if (access == WRITE_ONCE && *p) return 0;
                    *p = 1;
                } else if (!*p) return 0;
            }
    return 1;
}

/* The grouping follows Mesa etnaviv_ml_nn_v8.c. Ordinary filters interleave
 * nine taps per output. Depthwise filters stay contiguous on each core,
 * with descending channel order across the active cores of each group. */
static const uint8_t *filters(uint8_t *weights, unsigned capacity, struct nbg_span coeff,
                              unsigned outputs, unsigned taps, unsigned block,
                              unsigned zero, int depthwise, unsigned params)
{
    unsigned padded = (taps + GROUP - 1) / GROUP * GROUP;
    const uint8_t *h = coeff.data;
    if (coeff.bytes < 64 || h[0] != 0x10 || !block || !taps || outputs > capacity / taps) return NULL;
    unsigned used = outputs * taps;
    uint8_t *stream = weights + used;
    unsigned offset = 64;
    for (unsigned core = 0; core < CORES && core < outputs; ++core) {
        unsigned count = outputs / CORES + (core < outputs % CORES);
        unsigned n = 2 + count * padded;
        uint32_t bits;
        memcpy(&bits, h + 28 + 4*core, 4);
        if (n > capacity - used || bits > (n + 1) * 13 + 12) return NULL;
        unsigned bytes = (bits + 511) / 512 * 64;
        if (bytes > coeff.bytes - offset ||
            !npu_coeff_decode(h + offset, bits, h, NULL, stream, n) ||
            stream[0] + 256u * stream[1] != count) return NULL;
        offset += bytes;
        for (unsigned base = 0; base < count; base += block) {
            unsigned left = outputs - CORES * base;
            if (left > block * CORES) left = block * CORES;
            unsigned extra = left % CORES, size = left / CORES + (core < extra);
            unsigned first = CORES * base + core * (left / CORES) + (core < extra ? core : extra);
            for (unsigned j = 0; j < size; ++j) {
                unsigned o = first + j;
                if (depthwise) {
                    unsigned next = (base + j + 1) * CORES;
                    o = (next < outputs ? next : outputs) - core - 1;
                }
                if (o >= outputs) return NULL;
                const uint8_t *src = stream + 2 + base * padded;
                for (unsigned t = 0; t < padded; ++t) {
                    unsigned i = depthwise ? j*padded + t : (t/GROUP * size + j)*GROUP + t%GROUP;
                    if (t < taps) weights[o*taps+t] = src[i] + zero;
                    else if (src[i]) return NULL;
                }
            }
        }
    }
    if (coeff.bytes - offset != (outputs*params + 63)/64*64) return NULL;
    return h + offset;
}

/* The last window must fit with some legal trailing padding. A legacy
 * 3x3 tile always includes one trailing border pixel. */
static int extent(unsigned input, unsigned output, unsigned kernel, unsigned step, unsigned pad, int legacy, int pool)
{
    unsigned end = (output - 1) * step + kernel;
    unsigned padded = input + pad + (legacy && kernel == 3);
    if (!legacy && end > padded) return end - padded <= kernel / 2;
    return end <= padded && padded - end < step + (pool == 1); /* Drop an incomplete max-pool pair. */
}

#ifdef NBG_MODEL_OFFLINE
struct residual {
    struct image skip;
    float primary, secondary, low, high, correction;
};

/* Fused pointwise projection and residual. The first product stays
 * unrounded until the two products and the encoded offset are combined. */
static int bind_residual(struct residual *r, const uint32_t *d, const struct memory *mem,
                    const struct image *y, const struct nbg_patch *src, const struct nbg_patch *end)
{
    unsigned offset = d[36] & 65535;
    /* This profile excludes exponent extensions w27[31:30]. The low
     * correction byte must agree with its copy across w21 and w27. */
    uint32_t a = npu_coeff_multiplier(d), b = d[23] >> 2;
    if (y->lanes != 1 || (d[0] >> 2 & 15) != 1 || (d[22] & (1u << 17)) ||
        d[20] >> 30 || (d[2] & (1u << 24)) || (d[23] & 3) || d[40] != (1u << 31) ||
        (offset & 255) != ((d[21] >> 26) | ((d[27] >> 26 & 3) << 6)) ||
        offset >= 31u << 9 || b < 0x00800000 || b >= 0x40000000 ||
        d[29] >= 0x7f800000 || d[30] < 0x80000000 || d[30] >= 0xff800000) return 0;
    memcpy(&r->primary, &a, 4);
    memcpy(&r->secondary, &b, 4);
    memcpy(&r->low, d + 30, 4);
    memcpy(&r->high, d + 29, 4);
    r->correction = sp_half(offset << 1);
    struct image *z = &r->skip;
    *z = (struct image){.width=y->width, .height=y->height, .channels=y->channels,
        .row=d[32] & 65535, .plane=(d[32] >> 16) | (d[36] & 0xffff0000), .lanes=1};
    if (src->source == 3) {
        if ((d[33] & ~0x78000000u) != 1 || d[35] != 0x07ffffff) return 0;
        z->lanes += d[33] >> 27;
    } else {
        if (src->source != 8 || !d[33] || d[33] >> 26 || d[35] != 0x04000000) return 0;
        z->ring = d[33] * 32;
    }
    return z->row == z->width && bind_image(z, mem, src, end, 1) &&
           (z->data != y->data || z->end <= y->end-y->ring || y->end <= z->end-z->ring);
}

/* The SDK can flatten a pointwise plane to one row or present an entire
 * tensor as a square for a dense projection. The storage is contiguous
 * either way. Every internal read consumes the previous write in full. */
static int planar(struct memory *mem, const struct nbg_model *model, const uint32_t *d,
                  const struct image *x, const struct image *y, size_t bank)
{
    struct nbg_tensor t;
    unsigned iz = d[15] >> 2 & 255, oz = d[22] >> 8 & 255;
    if (d[24] || d[25] || x->row != x->width || x->plane != x->width*x->height ||
        y->row != y->width || y->plane != y->width*y->height ||
        (d[8] & 4095) != 4u + !x->ring || (d[22] & (1u << 16)) ||
        (uint64_t)d[11] + bank + 192 > d[12] || !!d[14] != !x->ring) return 0;
    /* Live rings, resident coefficients (including three cache lines)
     * and the external input refill window must be disjoint in SRAM. */
    const struct { unsigned lo, hi; } live[] = {
        {d[11], d[12]}, {d[13], d[14]}, {x->base, x->base+x->ring}, {y->base, y->base+y->ring}};
    for (unsigned i = 0; i < sizeof live / sizeof *live; ++i) {
        unsigned lo = live[i].lo, hi = live[i].hi;
        if (!lo && !hi) continue;
        if (lo < 96*1024 || lo >= hi || hi > mem->size[8] || ((lo | hi) & 255)) return 0;
        for (unsigned j = 0; j < i; ++j)
            if (lo < live[j].hi && live[j].lo < hi) return 0;
    }
    if (!x->ring) {
        if (!nbg_model_tensor(model, NBG_INPUT, 0, &t) || t.dimensions != 4 || t.sizes[3] != 1 ||
            t.zero_point != (int)iz || t.sizes[2] != x->channels ||
            ((t.sizes[0] != x->width || t.sizes[1] != x->height) &&
             ((d[0] >> 2 & 15) != 1 || x->height != 1))) return 0;
    } else if (x->base != mem->previous.base || x->end != mem->previous.end ||
               x->end - x->base != x->ring || mem->previous.bytes != (uint64_t)x->plane*x->channels ||
               mem->previous.zero != iz) return 0;
    if (!y->ring) {
        if (!nbg_model_tensor(model, NBG_OUTPUT, 0, &t) || t.zero_point != (int)oz) return 0;
        if (t.dimensions == 2) return y->plane == 1 && t.sizes[1] == 1;
        return t.dimensions == 4 && t.sizes[3] == 1 && t.sizes[2] == y->channels &&
               t.sizes[0] == y->width && t.sizes[1] == y->height;
    }
    if (y->end - y->base != y->ring) return 0;
    mem->previous.base = y->base;
    mem->previous.end = y->end;
    mem->previous.bytes = y->plane*y->channels;
    mem->previous.zero = oz;
    return 1;
}
#endif

/* Ordinary pool producers write their initial temporary at the low
 * SRAM base. Higher addresses start a whole-image suffix. */
static int resident_start(struct nbg_patch x, struct nbg_patch y, unsigned op)
{
    return (x.source == 3 || (!op && x.source == 1)) && y.source == 8 && y.source_offset > 96*1024;
}

static int operation(struct npu_workspace *work, const struct nbg_model *model, struct memory *mem,
                     const struct nbg_operation *op, const uint32_t d[48], int check,
                     const struct npu_cancel *cancel)
{
    struct nbg_patch src = {0}, dst = {0}, src_end = {0}, dst_end = {0};
    int fused = 0;
#ifdef NBG_MODEL_OFFLINE
    struct nbg_patch skip = {0}, skip_end = {0};
    struct residual add = {0};
#endif
    struct nbg_span coeff = {0};
    for (unsigned i = 0; i < op->patch_count; ++i) {
        struct nbg_patch p;
        if (!nbg_model_patch(model, op->first_patch + i, &p)) return 0;
        if (!p.kind && p.destination == 20 && !p.source) continue; /* command pointer */
        if (p.kind != 1 || !p.source) return 0;
        if (p.destination == 20) {
            if (coeff.data || p.source != 5 || p.source_offset || p.transformed != 1 ||
                !nbg_model_table(model, NBG_COEFF_TABLE, p.index, &coeff)) return 0;
        } else {
            struct nbg_patch *q = p.destination == 24 ? &src : p.destination == 28 ? &dst :
                                  p.destination == 84 ? &src_end : p.destination == 76 ? &dst_end : NULL;
#ifdef NBG_MODEL_OFFLINE
            if (mem->sdk == NPU_SDK_LOGITS) {
                if (p.destination == 136) q = &skip;
                if (p.destination == 140) q = &skip_end;
            }
#endif
            if (!q || q->source) return 0;
            *q = p;
        }
    }
#ifdef NBG_MODEL_OFFLINE
    fused = !!skip.source;
    if (skip_end.source && !fused) return 0;
#endif
    int last = op->index + 2 == model->header.operation_count;
#ifdef NBG_MODEL_OFFLINE
    if (mem->ports && (src.source != 1 || dst.source != 2)) return 0;
#endif
    if (src.source == 2 || dst.source == 1 || (!op->index && src.source != 1) ||
        (last && dst.source != 2) ||
        (mem->acc_dst && (src.source != 1 || dst.source != mem->acc_dst)) ||
        (mem->sdk && ((dst.source == 2) != last ||
                      (mem->sdk != NPU_SDK_SOFTMAX && op->index && src.source == 1)))) return 0;

    if (src.source == 1 && src_end.source && !npu_extended_model(model)) return 0;
    int transpose = d[0] == 0x80000000, depthwise = (d[22] >> 17) & 1;
    unsigned inputs = (d[0] >> 6) & 16383, outputs = d[4] & 16383;
    unsigned cell = transpose ? d[5] : 1, step = 1 + ((d[20] >> 30) & 1);
    struct image x = {.width=d[1] >> 6 & 8191, .height=d[1] >> 19,
        .channels=transpose || depthwise ? outputs : inputs, .row=d[16] & 65535,
        .plane=d[16] >> 16, .ring=(d[20] & NO_RING)*64};
    struct image y = {.width=d[3] >> 6 & 8191, .height=d[3] >> 19,
        .channels=outputs, .row=d[17] & 65535, .plane=d[8] >> 16, .ring=(d[18] & NO_RING)*64};
    struct npu_pool2d window;
    int max = op->kind == 2 && !coeff.data && npu_decode_maxpool_bytes(d, &window);
    int i8 = mem->i8 && !transpose;
    int acc16 = !transpose && !max && !!(d[15] & (1u << 21));
    unsigned format = d[3] & 63;
    if (acc16 != !!mem->acc_dst || (d[1] & 63) != (i8 ? 0x2a : 0) ||
        (max ? (format && !(mem->sdk && format == 8)) : format != 8) ||
        (d[19] & NO_RING) != (y.ring ? 0 : NO_RING) ||
        (d[21] & NO_RING) != (x.ring ? 0 : NO_RING)) return 0;
    /* Keep the actual convolution span before converting to stored dimensions. */
    unsigned width = y.width / step, height = y.height / step;
    int pool = npu_conv_max_pool(d);
    if (max) {
        /* The packed pitches describe the stored images. Word 3
         * excludes the unused trailing edge of a VALID input. */
        int direct = !op->index && last && src.source == 1 && dst.source == 2 &&
                     !x.ring && !y.ring;
        if (!y.row || (!direct &&
            (src.source != (x.ring ? 8u : 3u) || dst.source != (y.ring ? 8u : 3u)))) return 0;
        x.plane |= d[26] << 16;
        y.plane |= d[26] & 0xffff0000;
        y.width = y.row;
        unsigned span = y.height + window.edges.top + window.edges.bottom;
        if (span < window.kernel_height) return 0;
        y.height = 1 + (span - window.kernel_height) / window.stride;
        /* The evaluator walks packed rows, even when the descriptor omits
         * an unused trailing edge. Validate the actual write dimensions. */
        unsigned w = x.width + window.edges.left + window.edges.right;
        unsigned h = x.height + window.edges.top + window.edges.bottom;
        if (x.row != x.width || w < window.kernel_width || h < window.kernel_height ||
            y.width != 1 + (w - window.kernel_width) / window.stride ||
            y.height != 1 + (h - window.kernel_height) / window.stride) return 0;
    } else if (transpose) {
        if (coeff.data || (d[31] & 3) != 2 || x.width != y.height || x.height != y.width ||
            (d[11] >> 28) || (d[12] >> 28) || d[27] != 0x15000) return 0;
        x.row |= (d[11] & 4095) << 16;
        y.row |= (d[12] & 4095) << 16;
        x.plane |= (d[11] >> 12) << 16;
        y.plane |= (d[12] >> 12) << 16;
    } else {
        if (!coeff.data || (!pool && (d[0] & 0xf8000003) != 0xe0000002) || (d[4] & 0xc000) != 0x4000 ||
            !!(d[18] & (1u << 26)) != i8 || (i8 && (d[22] & 255)) ||
            (d[15] & (acc16 ? 0x001ffc03 : 0x003ffc03)) || (d[2] & 0x02ffffc0) ||
            (acc16 && (pool || fused || i8 || x.ring || y.ring || (d[2] & (1u << 24)))) ||
            (!fused && (d[29] != 0x7f800000 || d[30] != 0xff800000)) ||
            y.width % step || y.height % step) return 0;
        x.plane |= d[26] << 16;
        y.plane |= d[26] & 0xffff0000;
        if ((pool && (step != 1 || fused)) || (pool == 1 && ((width | height) & 1))) return 0;
        y.width = pool ? (width + (pool == 3)) / 2 : width;
        y.height = pool ? (height + (pool == 3)) / 2 : height;
    }
    x.lanes = !transpose ? 1 + (d[24] & 63) : 1;
    y.lanes = !transpose ? 1 + (d[25] & 63) : 1;
    if (acc16 && (x.lanes != 1 || y.lanes != 1)) return 0;
#ifdef NBG_MODEL_OFFLINE
    if (mem->steps && (check || mem->acc_dst == 8)) {
        /* Charge the stored window or the actual pre-pool convolution. */
        uint64_t pixels = (uint64_t)y.width * y.height * outputs;
        if (!pixels || pixels > mem->steps) return 0;
        if (max) {
            if (pixels * window.kernel_width * window.kernel_height > mem->steps) return 0;
        } else if (!transpose) {
            unsigned kw = d[0] >> 2 & 15, kh = d[8] >> 12 & 15;
            if (!kh && depthwise && kw == 3) kw = kh = 1;
            if (!kw || kw != kh || !inputs || !((d[0] >> 20) & 127) ||
                (uint64_t)width * height * outputs * kw * kh * inputs > mem->steps ||
                (d[20] & 0xb4000000u) || (!mem->sdk && (d[28] & 0x7fffffffu))) return 0;
        }
    }
    if (mem->sdk == NPU_SDK_PLANAR) {
        if (max || transpose || pool || !nbg_image_filter_controls(d, 0, 1)) return 0;
    } else if (mem->sdk && max) {
        if (mem->sdk != NPU_SDK_SOFTMAX || fused || src.source == 1 || d[24] || d[25] ||
            d[2] != 0xf8000000 || (d[3] >> 6) != (d[1] >> 6) || (d[4] & 0x3c000) != 0x4000 ||
            d[5] || d[9] || d[10] || d[15] != 0x30000000 || (d[17] >> 16) ||
            (d[18] >> 26) != 4 || (d[19] >> 28) || (d[20] >> 26) || (d[21] >> 26) ||
            d[22] != 0x20000 || d[23] || (d[28] != 0x4000000 && d[28] != 0x400001c) ||
            d[27] != ((d[28] & 0x1c) ? 0x3815000u : 0x15000u) ||
            d[29] != 0x7f800000 || d[30] != 0xff800000 || (d[31] & ~0x1ffcu) != 0xe000 ||
            (d[35] != 0x07ffffff && d[35] != (0x04000000u | d[21])))
            return 0;
        for (unsigned i = 32; i < 48; ++i)
            if (i != 35 && d[i]) return 0;
    } else if (mem->sdk) {
        if (transpose) return 0;
        if (pool) {
            if (mem->sdk != NPU_SDK_SOFTMAX || pool != 3 ||
                (d[31] & 0x7ff) != (0x284u | (width & 1) << 3 | (height & 1) << 5)) return 0;
            uint32_t conv[48];
            memcpy(conv, d, sizeof conv);
            conv[31] &= ~0x7ffu;
            if (!nbg_image_filter(conv, 0)) return 0;
        } else if (!nbg_image_filter(d, fused)) return 0;
        /* A contiguous projection either returns logits directly or
         * supplies the entire row consumed by the five Softmax passes. */
        if (last) {
            struct nbg_tensor t;
            if (fused || depthwise || (d[0] >> 2 & 15) != 1 || step != 1 ||
                y.width != 1 || y.height != 1 || y.plane != 1 || y.lanes != 1 ||
                !nbg_model_tensor(model, NBG_OUTPUT, 0, &t) || t.zero_point != (int)(d[22] >> 8 & 255))
                return 0;
        } else if (mem->sdk == NPU_SDK_SOFTMAX &&
                   op->index + SOFTMAX_STEPS + 2 == model->header.operation_count) {
            struct nbg_operation tail;
            struct nbg_patch row;
            if (y.width != 1 || y.height != 1 || y.plane != 1 || y.lanes != 1 ||
                outputs != mem->size[2] || dst.source != 8 ||
                !nbg_model_operation(model, op->index + 2, &tail) || tail.patch_count < 2 ||
                !nbg_model_patch(model, tail.first_patch + 1, &row) ||
                row.source_offset != dst.source_offset || dst_end.source != 8 ||
                (uint64_t)dst.source_offset + outputs > dst_end.source_offset) return 0;
        }
        if (src.source == 1) {
            struct nbg_tensor t;
            if (!nbg_model_tensor(model, NBG_INPUT, 0, &t) || t.dimensions != 4 || t.sizes[3] != 1 ||
                t.zero_point != (int)(d[15] >> 2 & 255) || (x.lanes > 1 && x.lanes != x.channels) ||
                t.sizes[x.lanes == 1 ? 2 : 0] != x.channels ||
                t.sizes[x.lanes == 1 ? 0 : 1] != x.width) return 0;
            if (mem->sdk == NPU_SDK_SOFTMAX && x.lanes == x.channels && x.lanes > 1) {
                unsigned pitch = x.width * x.lanes;
                if (!pitch || x.row != x.width || src.source_offset % pitch) return 0;
                unsigned row = src.source_offset / pitch;
                if (row > mem->input_rows || row > t.sizes[2] || x.height > t.sizes[2] - row) return 0;
                if (row + x.height > mem->input_rows) mem->input_rows = row + x.height;
            } else if (op->index || t.sizes[x.lanes == 1 ? 1 : 2] != x.height) return 0;
        }
    }
#endif
    unsigned out_cell = acc16 ? 2 : cell;
    if (!bind_image(&x, mem, &src, &src_end, cell) || !bind_image(&y, mem, &dst, &dst_end, out_cell))
        return 0;
    if (acc16 && ((mem->acc_dst == 2 && y.base % y.plane) || (d[19] >> 28) ||
                  (((d[19] >> 26) & 1) != (x.plane % 64 == 0)) ||
                  (((d[19] >> 27) & 1) != (y.plane % 64 == 0)))) return 0;
#ifdef NBG_MODEL_OFFLINE
    if (check && mem->sdk == NPU_SDK_PLANAR &&
        ((src.source == 8) != !!x.ring || (dst.source == 8) != !!y.ring ||
         !planar(mem, model, d, &x, &y, coeff.bytes))) return 0;
    if (fused && (src.source != 8 || dst.source != 8 || !x.ring || !y.ring ||
                  (x.end > y.end-y.ring && y.end > x.end-x.ring) ||
                  !bind_residual(&add, d, mem, &y, &skip, &skip_end) ||
                  (check && !ready(&add.skip, 1, READ_INPUT)))) return 0;
#endif
    if (max) {
        /* A rolling input window can straddle the end of SRAM. */
        uint64_t xe = x.base + (uint64_t)x.plane*(outputs-1) + x.width*x.height;
        uint64_t ye = y.base + (uint64_t)y.plane*(outputs-1) + y.width*y.height;
        uint64_t stop = xe, wrap = 0;
        if (xe > x.end) {
            if (!mem->sdk || !x.ring || x.width*x.height > sizeof work->decoded.subsample.weights)
                return 0;
            stop = x.end;
            wrap = xe - x.ring;
        }
        if (ye > y.end || (x.data == y.data &&
            ((x.base < ye && y.base < stop) || (wrap && x.end - x.ring < ye && y.base < wrap))))
            return 0;
    }
    if (check && !mem->sdk && model->header.version == NBG_MODEL_DIRECTORY_VERSION) {
        /* Only native schedules mark a resident suffix by SRAM offset.
         * Published graphs can place ordinary tiles at the same offsets.
         * A resident input must come from this suffix and must survive
         * every intervening kernel cache refill. */
        if (resident_start(src, dst, op->index)) {
            mem->resident = 1;
            memset(mem->region[8], 0, mem->size[8]);
        }
        if (mem->resident && d[12]) {
            if (d[12] > mem->size[8]) return 0;
            memset(mem->region[8], 0, d[12]);
        }
    }
    if (check) {
        enum access write = WRITE_TILE;
#ifdef NBG_MODEL_OFFLINE
        if (mem->steps && !mem->sdk && dst.source == 2) write = WRITE_ONCE;
#endif
        return ready(&x, cell, READ_INPUT) && ready(&y, out_cell, write);
    }
    if (max) {
        window.channels = 1;
        for (unsigned c = 0; c < outputs; ++c) {
            unsigned at = address(&x, c*x.plane);
            const uint8_t *plane = x.data + at;
            if (x.width*x.height > x.end-at) {
                uint8_t *linear = (uint8_t *)work->decoded.subsample.weights;
                memcpy(linear, plane, x.end-at);
                memcpy(linear + (x.end-at), x.data + (x.end-x.ring), x.width*x.height - (x.end-at));
                plane = linear;
            }
            if (!npu_pool_evaluate(window, plane,
                                  y.data + y.base + (size_t)c*y.plane)) return 0;
        }
        return 1;
    }
    if (transpose) {
        for (unsigned c = 0; c < outputs; ++c)
            for (unsigned v = 0; v < x.height; ++v)
                for (unsigned u = 0; u < x.width; ++u)
                    for (unsigned k = 0; k < cell; ++k)
                        y.data[address(&y,c*y.plane+u*y.row+v*cell+k)] =
                            x.data[address(&x,c*x.plane+v*x.row+u*cell+k)];
        return 1;
    }

    unsigned kw = d[0] >> 2 & 15, kh = d[8] >> 12 & 15;
    if (!kh && depthwise && kw == 3) kw = kh = 1; /* Scalar depthwise rescale. */
    unsigned taps = kw * kh * inputs;
    unsigned px = -d[2] & 7, py = -(d[2] >> 3) & 7;
    int legacy = model->header.version == NBG_MODEL_VERSION;
    unsigned iz = d[15] >> 2 & 255, oz = d[22] >> 8 & 255;
    unsigned scale = npu_coeff_multiplier(d);
    if (!kw || kw != kh || (depthwise && inputs != 1) ||
        (acc16 && (oz || scale != 0x3f800000)) ||
        (legacy && (px > 1 || py > 1)) ||
        !extent(x.width, width, kw, step, px, legacy, pool) || !extent(x.height, height, kh, step, py, legacy, pool)) return 0;
    if (acc16) {
        struct nbg_tensor tx, ty;
        if (!nbg_model_tensor(model, NBG_INPUT, 0, &tx) || !nbg_model_tensor(model, NBG_OUTPUT, 0, &ty) ||
            tx.dimensions != 4 || tx.sizes[3] != 1 || tx.zero_point != (int)iz ||
            tx.sizes[0] != x.width || tx.sizes[1] != x.height || tx.sizes[2] != x.channels ||
            ty.dimensions != 4 || ty.sizes[3] != 1 ||
            ty.sizes[0] != y.width || ty.sizes[1] != y.height || (mem->acc_dst == 2 && y.channels > ty.sizes[2])) return 0;
    }
    /* Convert signed codes to offset binary for the same multiply and
     * clamp. Word 22 already holds the offset output zero. INT8 stores
     * a multiplier beside each corrected bias. */
    int mask = i8 ? 128 : 0, wz = i8 ? 128 : (int)(d[22] & 255);
    unsigned params = i8 ? 8 : 4;
    uint8_t *weights = (uint8_t *)work->decoded.subsample.weights;
    const uint8_t *bias = filters(weights, sizeof work->decoded.subsample.weights, coeff, outputs, taps,
                                  d[0] >> 20 & 127, wz, depthwise, params);
    if (!bias) return 0;
    for (unsigned o = 0; o < outputs; ++o) {
        if (npu_cancelled(cancel)) return 0;
        int32_t b;
        memcpy(&b, bias + params*o, 4);
        if (i8) memcpy(&scale, bias + params*o + 4, 4);
        if (scale < 0x00800000 || scale >= 0x40000000) return 0;
        /* Accumulate a short row at a time. Reuse each weight across
         * adjacent pixels and keep the input stride inside the plane. */
        enum { TILE = 32 }; /* 256 bytes of stack */
        for (unsigned v = 0; v < height; ++v) {
            for (unsigned u = 0; u < width; u += TILE) {
                int64_t sum[TILE];
                unsigned n = width - u < TILE ? width - u : TILE;
                for (unsigned i = 0; i < n; ++i) sum[i] = b;
                const uint8_t *w = weights + o*taps;
                for (unsigned c = 0; c < inputs; ++c) {
                    unsigned plane = channel(&x, depthwise ? o : c);
                    for (unsigned r = 0; r < kh; ++r) {
                        unsigned row = v*step + r - py;
                        for (unsigned s = 0; s < kw; ++s) {
                            unsigned col = u*step + s - px;
                            int weight = *w++ - wz;
                            if (row < x.height && col < x.width && col + (n-1)*step < x.width) {
                                unsigned pos = plane + (row*x.row + col)*x.lanes;
                                for (unsigned i = 0; i < n; ++i)
                                    sum[i] += ((x.data[address(&x, pos + i*step*x.lanes)] ^ mask) - 128) * weight;
                            } else {
                                for (unsigned i = 0; i < n; ++i, col += step) {
                                    int pixel = row < x.height && col < x.width ?
                                        x.data[address(&x, plane + (row*x.row + col)*x.lanes)] : iz;
                                    sum[i] += ((pixel ^ mask) - 128) * weight;
                                }
                            }
                        }
                    }
                }
                for (unsigned i = 0; i < n; ++i) {
                    if (acc16) {
                        if (sum[i] < INT32_MIN || sum[i] > INT32_MAX) return 0;
                        int16_t code16 = sum[i] < INT16_MIN ? INT16_MIN :
                                         sum[i] > INT16_MAX ? INT16_MAX : (int16_t)sum[i];
                        memcpy(y.data + address(&y, channel(&y, o) + v*y.row + (u + i)*2), &code16, 2);
                        continue;
                    }
                    int64_t value;
#ifdef NBG_MODEL_OFFLINE
                    if (fused) {
                        const struct image *z = &add.skip;
                        unsigned pos = channel(z,o) + (v*z->row + u+i)*z->lanes;
                        double a = (double)sum[i] * add.primary;
                        if (a < add.low) a = add.low;
                        if (a > add.high) a = add.high;
                        double b = z->data[address(z,pos)] * (double)add.secondary;
                        value = npu_residual_code(a, b, add.correction) + (int)oz;
                    } else
#endif
                        value = npu_rescale(sum[i], scale) + oz;
                    if ((d[2] & (1u << 24)) && value < oz) value = oz;
                    uint8_t code = value < 0 ? 0 : value > 255 ? 255 : value;
                    if (!pool) {
                        y.data[address(&y, channel(&y,o) + (v*y.row + u+i)*y.lanes)] = code ^ mask;
                        continue;
                    }
                    struct npu_windows a = npu_windows(u+i, width, pool);
                    struct npu_windows b = npu_windows(v, height, pool);
                    for (unsigned row = b.first; row <= b.last; ++row)
                        for (unsigned col = a.first; col <= a.last; ++col) {
                            unsigned index = address(&y, channel(&y,o) + (row*y.row + col)*y.lanes);
                            if ((row == b.start && col == a.start) || code > (y.data[index] ^ mask))
                                y.data[index] = code ^ mask;
                        }
                }
            }
        }
    }
    return 1;
}

int npu_published_model(const struct nbg_model *model)
{
    /* LeNet is the only extended graph with verified dispatch, SRAM aliases
     * and duplicated SP program loads. Keep the complete model pinned. */
    static const uint8_t lenet[32] = {
        0xe5,0xec,0xb5,0x1b,0xdb,0xea,0x03,0x0e,
        0x3a,0x2c,0x21,0xaf,0x7f,0x03,0xdf,0x70,
        0x2b,0x0e,0x89,0xe5,0x5b,0x15,0xfb,0x91,
        0x15,0xa0,0x54,0x38,0x20,0x77,0x13,0x6b
    };
    static const uint8_t shuffle[32] = {
        0xfc,0x0d,0x50,0xbd,0xc8,0x63,0xe4,0xdf,
        0xc7,0x4e,0xef,0x6d,0xad,0x9d,0x34,0x65,
        0x5c,0x56,0x0e,0x75,0x9a,0x2f,0x42,0x69,
        0x79,0xa0,0x1c,0x50,0x5f,0xa9,0xb9,0x5f
    };
    uint8_t digest[32];
    storage_digest_bytes(model->data, model->bytes, digest);
    return !memcmp(digest, npu_extended_model(model) ? lenet : shuffle, sizeof digest);
}

/* SP stores the high exponent bit in word 27. */
static uint32_t sp_multiplier(const uint32_t d[48])
{
    return npu_coeff_multiplier(d) | (d[27] & (1u << 30));
}

/* Tiles that share a coefficient table entry also share the filter
 * geometry and quantization. The first use supplies the top padding.
 * Recover the INT32 bias for (x - input_zero) * (w - weight_zero)
 * by undoing the core's fixed subtraction of 128. */
size_t npu_legacy_parameters(struct npu_workspace *work, const struct nbg_model *model)
{
    struct nbg_span desc;
    if (!work || !model || (model->header.version != NBG_MODEL_VERSION && !npu_extended_model(model)) ||
        !npu_published_model(model) || !nbg_model_section(model, NBG_NN, &desc))
        return 0;
    uint8_t *out = (uint8_t *)work->decoded.canonical;
    size_t used = 0;
    unsigned bank = 0;
    for (unsigned i = 1; i < model->header.operation_count; ++i) {
        struct nbg_operation op;
        if (!nbg_model_operation(model, i, &op)) return 0;
        if (npu_extended_model(model) && op.kind == 6) {
            /* The last two banks are interpolation tables. Export the
             * exact scales at the two ends of the convolution chain. */
            uint32_t d[48];
            struct nbg_tensor input;
            if (model->header.operation_count - i != SOFTMAX_STEPS ||
                bank + 2 != model->sections[NBG_COEFF_TABLE].bytes / 8 ||
                op.index >= desc.bytes / sizeof d || !nbg_model_tensor(model, NBG_INPUT, 0, &input) ||
                sizeof work->decoded.canonical - used < 8) return 0;
            memcpy(d, desc.data + op.index * sizeof d, sizeof d);
            uint32_t scales[] = {input.scale_bits, sp_multiplier(d)};
            memcpy(out + used, scales, sizeof scales);
            return used + sizeof scales;
        }
        for (unsigned j = 0; j < op.patch_count; ++j) {
            struct nbg_patch p;
            if (!nbg_model_patch(model, op.first_patch + j, &p)) return 0;
            if (p.source != 5 || p.index < (int)bank) continue;
            uint32_t d[48];
            struct nbg_span coeff;
            if (p.index != (int)bank || op.index >= desc.bytes / sizeof d ||
                !nbg_model_table(model, NBG_COEFF_TABLE, bank++, &coeff)) return 0;
            memcpy(d, desc.data + op.index * sizeof d, sizeof d);
            unsigned inputs = (d[0] >> 6) & 16383, outputs = d[4] & 16383;
            unsigned k = (d[8] >> 12) & 15, depthwise = (d[22] >> 17) & 1;
            if (!k && depthwise) k = 1;
            unsigned taps = k * k * inputs;
            unsigned xz = (d[15] >> 2) & 255, wz = d[22] & 255, yz = (d[22] >> 8) & 255;
            if ((d[2] & (1u << 24)) && yz) return 0; /* UINT8 clamp supplies ReLU at zero. */
            uint8_t *weights = (uint8_t *)work->decoded.subsample.weights;
            const uint8_t *bias = filters(weights, sizeof work->decoded.subsample.weights, coeff, outputs, taps,
                                          (d[0] >> 20) & 127, wz, depthwise, 4);
            if (npu_extended_model(model)) {
                uint32_t image[] = {d[1] >> 6 & 8191, d[1] >> 19, npu_conv_max_pool(d)};
                if (sizeof image > sizeof work->decoded.canonical - used) return 0;
                memcpy(out + used, image, sizeof image);
                used += sizeof image;
            }
            const uint32_t header[] = {outputs, inputs, k, depthwise ? outputs : 1,
                                       1 + ((d[20] >> 30) & 1), (d[2] & 7) == 7,
                                       xz, wz, yz, npu_coeff_multiplier(d)};
            if (!bias || sizeof header + (taps + 4) * outputs > sizeof work->decoded.canonical - used)
                return 0;
            memcpy(out + used, header, sizeof header);
            used += sizeof header;
            for (unsigned o = 0; o < outputs; ++o) {
                int32_t b;
                memcpy(&b, bias + 4*o, 4);
                int64_t value = b;
                for (unsigned t = 0; t < taps; ++t) {
                    int w = weights[o*taps + t] - (int)wz;
                    out[used + o*taps + t] = weights[o*taps + t];
                    value -= (128 - (int)xz) * w;
                }
                if (value < INT32_MIN || value > INT32_MAX) return 0;
                b = (int32_t)value;
                memcpy(out + used + outputs*taps + 4*o, &b, 4);
            }
            used += outputs * (taps + 4);
        }
    }
    return bank == model->sections[NBG_COEFF_TABLE].bytes / 8 ? used : 0;
}

struct vision_reader {
    const struct nbg_model *model;
    struct nbg_span desc;
    unsigned step, bank, resident;
};

static int vision_add(const struct vision_reader *r, unsigned step)
{
    uint32_t word;
    if (step >= r->desc.bytes / 192) return 0;
    memcpy(&word, r->desc.data + step*192, sizeof word);
    return word == 0x80100046;
}

/* A pitched SRAM store at the end of a private chain retains a
 * complete image. Read the descriptor geometry before placing its
 * first temporary. No address patch is trusted for placement. */
static uint32_t retained(const struct vision_reader *r)
{
    for (unsigned i = r->step-1; i < r->desc.bytes / 192; ++i) {
        uint32_t d[48];
        memcpy(d, r->desc.data + i*192, sizeof d);
        if (!(d[18] & NO_RING) || (i >= r->step && !(d[20] & NO_RING))) break;
        uint32_t step = 1 + (d[20] >> 30 & 1);
        uint32_t plane = ((d[3] >> 6 & 8191) / step) * ((d[3] >> 19) / step);
        struct npu_pool2d window;
        if (npu_decode_maxpool_bytes(d, &window)) {
            uint32_t rows = (d[3] >> 19) + window.edges.top + window.edges.bottom;
            if (rows < window.kernel_height) return 0;
            plane = (d[17] & 65535) * (1 + (rows - window.kernel_height) / window.stride);
        }
        uint32_t pitch = (d[8] >> 16) | (d[26] & 0xffff0000);
        if (pitch > plane && !npu_conv_max_pool(d)) return (d[18] & NO_RING) * 64;
    }
    return 0;
}

static int read_vision(void *context, struct npu_vision_step *s)
{
    struct vision_reader *r = context;
    struct nbg_operation op;
    struct nbg_patch x, y;
    const struct nbg_model *m = r->model;
    uint32_t *d = s->words;
    memcpy(d, r->desc.data + r->step * sizeof s->words, sizeof s->words);
    if (!nbg_model_operation(m, ++r->step, &op) ||
        !nbg_model_patch(m, op.first_patch + 1, &x) ||
        !nbg_model_patch(m, op.first_patch + 2, &y)) return 0;
    s->src = x.source == 8 ? UINT32_MAX : x.source_offset;
    s->dst = y.source == 8 ? UINT32_MAX : y.source_offset;
    if (resident_start(x, y, op.index)) r->resident = 1;
    if (r->resident) {
        s->height = UINT32_MAX;
        s->src = x.source_offset;
        s->dst = y.source_offset;
        if (y.source == 8) {
            struct nbg_patch end;
            if (!nbg_model_patch(m, op.first_patch + 3 + (x.source == 8), &end)) return 0;
            s->dst_pitch = end.source_offset;
            s->src_pitch = end.source_offset - (d[18] & NO_RING)*64;
        }
    } else if (op.kind == 2 && d[0] != 0x80100046) {
        s->src_pitch = (d[16] >> 16) | (d[26] << 16);
        s->dst_pitch = (d[8] >> 16) | (d[26] & 0xffff0000);
    }
    if (op.kind == 8) {
        d[0] = d[4];
        d[1] = d[5];
        d[2] = (d[16] >> 16) | ((d[11] >> 12) << 16);
        d[3] = (d[8] >> 16) | ((d[12] >> 12) << 16);
        return 1;
    }
    struct npu_pool2d p;
    if (op.kind == 2 && npu_decode_maxpool_bytes(d, &p)) {
        s->encoded = 1;
        if (!r->resident && x.source != 8) s->ring_bytes = retained(r);
        return 1;
    }
    struct nbg_span coeff;
    if (op.kind == 2 && d[0] == 0x80100046) {
        if (r->resident) {
            struct nbg_patch other;
            if (!nbg_model_patch(m, op.first_patch + 5, &other)) return 0;
            s->src_pitch = other.source_offset;
        }
        if (x.source == 1) {
            s->src = UINT32_MAX;
            s->halo = VISION_INPUT;
        }
        s->encoded = 1;
        return 1;
    }
    if (op.kind != 2 || !nbg_model_table(m, NBG_COEFF_TABLE, r->bank++, &coeff)) return 0;
    s->encoded = 1;
    s->halo = (x.source == 1 ? VISION_INPUT : 0) | (y.source == 2 ? VISION_OUTPUT : 0);
    if (!r->resident && vision_add(r, r->step)) s->halo |= VISION_PROJECTION;
    if (x.source == 1 && d[24] == 2) {
        if (s->src % 3 || s->src_pitch % 3) return 0;
        s->src /= 3;
        s->src_pitch /= 3;
    }
    /* A partial channel bank writes fewer planes than the ring owns.
     * Reconstruct the start from the preceding banks, never the patch. */
    uint64_t ring = (uint64_t)(d[18] & NO_RING)*64;
    if (!r->resident && x.source != 8) s->ring_bytes = retained(r);
    else if (!r->resident && ring > (((uint64_t)s->dst_pitch * (d[4] & 16383) + 255u) & ~UINT64_C(255)))
        s->ring_bytes = ring;
    s->coeff = coeff.data;
    s->bytes = coeff.bytes;
    return 1;
}

static int canonical_vision(struct npu_workspace *w, struct npu_buffer graph, const struct nbg_model *m,
                            const struct nbg_tensor *x, const struct nbg_tensor *y)
{
    struct vision_reader r = {.model=m};
    unsigned steps = m->header.operation_count - 1;
    if (!nbg_model_section(m, NBG_NN, &r.desc) || r.desc.bytes != (uint64_t)steps * 192) return 0;
    unsigned kernels = m->sections[NBG_COEFF_TABLE].bytes / 8;
    unsigned patches = m->sections[NBG_PATCH].bytes / 28, base = 1 + 3*steps + kernels;
    /* A partial store has an end patch but no consumer until the final
     * strip. Count consumers independently of the number of stores. */
    unsigned adds = 0, links = 0, internal = 0;
    for (unsigned i = 0; i < steps; ++i) {
        uint32_t word;
        memcpy(&word, r.desc.data + i*192 + 20*4, 4);
        int add = vision_add(&r, i);
        links += add || (word & NO_RING);
        adds += add;
        if (add && (word & NO_RING)) {
            memcpy(&word, r.desc.data + i*192 + 18*4, 4);
            internal += !!(word & NO_RING);
        }
    }
    if (adds && adds + kernels != steps) return 0;
    base += adds + internal;
    if (patches < base + 2*links) return 0;
    uint32_t residual = adds ? (uint32_t)y->zero_point + (y->format == 3 ? 128 : 0) + 1 : 0;
    if (internal) residual = UINT32_MAX;
    uint32_t lanes;
    if (!steps) return 0;
    memcpy(&lanes, r.desc.data + 24*4, 4);
    struct npu_vision_layout layout = {steps, kernels, links, x->scale_bits,
                                       y->scale_bits, y->dimensions, residual, patches-base-2*links, lanes == 2};
    size_t bytes = npu_vision(graph, &w->decoded, layout, read_vision, &r);
    return bytes == m->bytes && !memcmp(graph.words, m->data, bytes);
}

/* The final five SP passes reduce a packed row of UINT8 logits. Read
 * their two tables into aligned scratch above the live image storage. */
static int classifier(const struct nbg_model *m, const struct memory *mem, unsigned first,
                      const uint32_t *d, uint32_t *tables, int check)
{
    struct nbg_operation op;
    struct nbg_patch src;
    unsigned cols = (d[1] >> 6) & 8191;
    if (!nbg_model_operation(m, first, &op) || op.kind != 6 || op.patch_count < 2 ||
        !nbg_model_patch(m, op.first_patch + 1, &src) || src.source != 8 ||
        src.source_offset > mem->size[8] || cols > mem->size[8] - src.source_offset ||
        cols * (mem->sdk ? 1 : 2) != mem->size[2]) return 0;
    const uint8_t *logits = mem->region[8] + src.source_offset;
    uint32_t bits = sp_multiplier(d);
    float scale;
    memcpy(&scale, &bits, sizeof scale);
#ifdef NBG_MODEL_OFFLINE
    if (mem->sdk) {
        if (!softmax_sdk(m, first, src.source_offset, cols, scale, d[15] >> 2 & 255,
                         d[4] >> 18 & 127, tables, logits, check ? NULL : mem->region[2])) return 0;
        if (!check) return 1;
    }
#endif
    if (check) {
        for (unsigned i = 0; i < cols; ++i) if (!logits[i]) return 0;
        return 1;
    }
    for (unsigned i = 0; i < 2; ++i) {
        struct nbg_patch coeff;
        struct nbg_span bank;
        if (!nbg_model_operation(m, first + 2 + i, &op) || op.kind != 6 || !op.patch_count ||
            !nbg_model_patch(m, op.first_patch + op.patch_count - 1, &coeff) ||
            coeff.source != 5 || !nbg_model_table(m, NBG_COEFF_TABLE, coeff.index, &bank) ||
            bank.bytes != SOFTMAX_TABLE_WORDS * sizeof(uint32_t)) return 0;
        memcpy(tables + i * (SOFTMAX_TABLE_BYTES / 4), bank.data, bank.bytes);
    }
    return softmax_evaluate(tables, cols, logits, mem->region[2], scale, d[15] >> 2 & 255, 0, 0);
}

static int images(struct npu_workspace *work, const struct nbg_model *model,
                  const uint8_t *input, uint8_t *output, const struct npu_cancel *cancel, int sdk,
                  struct npu_buffer graph, uint32_t steps)
{
    const struct nbg_model_header *h = &model->header;
    struct nbg_span desc;
    struct nbg_tensor x, y;
    int extended = npu_extended_model(model);
    if (h->target != 0x1000003b || h->nn_bytes != 192 ||
        (!steps && h->input_count != 1) || h->output_count != 1 || h->operation_count < 2 ||
        !nbg_model_tensor(model, NBG_INPUT, 0, &x) || !nbg_model_tensor(model, NBG_OUTPUT, 0, &y) ||
        !x.logical_bytes || !y.logical_bytes || x.quantization != 2 ||
        (x.format != 2 && (x.format != 3 || sdk || h->version != NBG_MODEL_DIRECTORY_VERSION)))
        return 0;
    int acc = steps && !sdk && !extended && h->version == NBG_MODEL_DIRECTORY_VERSION &&
              x.format == 2 && y.format == 5 &&
              y.quantization == 2 && y.scale_bits == 0x3f800000 && !y.zero_point &&
              h->input_count == 1 && !h->pool_bytes;
    if ((extended ? (y.format != 1 || y.quantization || h->operation_count <= SOFTMAX_STEPS) :
                    (!acc && (y.format != x.format || y.quantization != 2))) ||
        !nbg_model_section(model, NBG_NN, &desc) || desc.bytes / 192 != h->operation_count - 1)
        return 0;
    if (sdk) {
        if (h->version != NBG_MODEL_DIRECTORY_VERSION ||
            (sdk != NPU_SDK_PLANAR && (y.dimensions != 2 || y.sizes[1] != 1)) ||
            x.scale_bits < 0x00800000 || x.scale_bits >= 0x7f800000 ||
            y.scale_bits < 0x00800000 || y.scale_bits >= 0x7f800000) return 0;
        if (sdk == NPU_SDK_SOFTMAX && (h->operation_count < SOFTMAX_STEPS + 2 ||
            y.scale_bits != 0x3b800000 || y.zero_point)) return 0;
    } else if (steps) {
        if (h->version != NBG_MODEL_DIRECTORY_VERSION) return 0;
    } else if (work) {
        if (h->version == NBG_MODEL_VERSION || extended) {
            if (!npu_published_model(model)) return 0;
        } else if (h->version != NBG_MODEL_DIRECTORY_VERSION || !canonical_vision(work, graph, model, &x, &y))
            return 0;
    }

    /* Relocation sources 1/2 are the ports, 3 is the external pool and 8
     * is VIP SRAM. Reconstruction has finished, so its buffer is free now. */
    uint8_t *base = (uint8_t *)graph.words;
    struct memory mem = {.sdk=sdk,.i8=x.format == 3,.acc_dst=acc ? 2 : 0,.size={[1]=x.logical_bytes,[2]=y.logical_bytes,
                                [3]=h->pool_bytes,[8]=h->vip_sram_bytes}};
#ifdef NBG_MODEL_OFFLINE
    mem.steps = steps;
    if (h->input_count > 1) {
        if (sdk || extended || h->input_count > NPU_CONCAT_INPUTS || h->pool_bytes) return 0;
        mem.ports = h->input_count;
        for (unsigned i = 0; i < mem.ports; ++i) {
            struct nbg_tensor t;
            if (!nbg_model_tensor(model, NBG_INPUT, i, &t) || t.format != x.format ||
                t.quantization != 2 || !t.logical_bytes || t.logical_bytes > UINT32_MAX - mem.offset[i])
                return 0;
            mem.offset[i + 1] = mem.offset[i] + t.logical_bytes;
        }
        mem.size[1] = mem.offset[mem.ports];
    }
#endif
    size_t bytes = 0;
    for (unsigned i = 0; i < 9; ++i) {
        if (mem.size[i] > graph.bytes - bytes) return 0;
        if (mem.size[i]) mem.region[i] = base + bytes;
        bytes += mem.size[i];
    }
    int softmax = extended || sdk == NPU_SDK_SOFTMAX;
    if (softmax && (!work || SOFTMAX_COEFF_BYTES > graph.bytes - bytes)) return 0;
    memset(base, 0, bytes);
    memset(mem.region[1], 1, mem.size[1]);
    for (int check = 1; check >= 0; --check) {
        if (!work && !check) return 1;
        if (!check) memcpy(mem.region[1], input, mem.size[1]);
#ifdef NBG_MODEL_OFFLINE
        mem.input_rows = 0;
#endif
        for (unsigned i = 1; i < h->operation_count; ++i) {
            struct nbg_operation op;
            uint32_t d[48];
            if (npu_cancelled(cancel) || !nbg_model_operation(model, i, &op) ||
                op.index != i-1) return 0;
            memcpy(d, desc.data + (i-1)*sizeof d, sizeof d);
            if (!sdk && op.kind == 2 && d[0] == 0x80100046) {
                if (h->input_count != 1 || mem.acc_dst) return 0;
                if (steps && x.logical_bytes > steps) return 0;
                if (d[18] & NO_RING) {
                    /* All three rings hold full contiguous planes. Check
                     * both writers, including the retained skip. */
                    struct nbg_patch a, b, dst;
                    uint64_t n = (uint64_t)(d[1] >> 6 & 8191)*(d[1] >> 19)*(d[4] & 16383);
                    if (!mem.resident || !n || n > mem.size[8] ||
                        !nbg_model_patch(model, op.first_patch+1, &a) || a.source != 8 ||
                        !nbg_model_patch(model, op.first_patch+2, &dst) || dst.source != 8 ||
                        !nbg_model_patch(model, op.first_patch+5, &b) || b.source != 8 ||
                        a.source_offset > mem.size[8]-n || b.source_offset > mem.size[8]-n ||
                        dst.source_offset > mem.size[8]-n) return 0;
                    uint8_t *x0 = mem.region[8]+a.source_offset, *x1 = mem.region[8]+b.source_offset;
                    uint8_t *out = mem.region[8]+dst.source_offset;
                    if (check) {
                        if (memchr(x0, 0, n) || memchr(x1, 0, n)) return 0;
                        memset(out, 1, n);
                    } else npu_add_image(d, x0, x1, out, n);
                    continue;
                }
                /* Only the projected operand is compact. Advance one full
                 * plane per channel on the two external images. */
                struct nbg_patch p, dst;
                int secondary = d[33] > 1;
                unsigned pitch = x.sizes[0]*x.sizes[1], plane = x.sizes[0]*(d[1] >> 19);
                uint64_t n = (uint64_t)plane*x.sizes[2];
                if (!plane || plane > pitch || !n || n > mem.size[8] || mem.size[2] != mem.size[1] ||
                    (uint64_t)pitch*x.sizes[2] != mem.size[1] ||
                    !nbg_model_patch(model, op.first_patch + (secondary ? 4 : 1), &p) || p.source != 8 ||
                    !nbg_model_patch(model, op.first_patch+2, &dst) || dst.source != 2 ||
                    dst.source_offset > pitch-plane || p.source_offset > mem.size[8] - n) return 0;
                uint8_t *projected = mem.region[8] + p.source_offset;
                if (check && memchr(projected, 0, n)) return 0;
                for (unsigned c = 0; c < x.sizes[2]; ++c) {
                    unsigned at = dst.source_offset + c*pitch;
                    if (check) memset(mem.region[2] + at, 1, plane);
                    else {
                        const uint8_t *a = projected + c*plane, *b = mem.region[1] + at;
                        npu_add_image(d, secondary ? b : a, secondary ? a : b, mem.region[2] + at, plane);
                    }
                }
                continue;
            }
            if (softmax && h->operation_count - i == SOFTMAX_STEPS) {
                if (steps && (d[1] >> 6 & 8191) > steps) return 0;
                uint32_t *tables = graph.words + (graph.bytes - SOFTMAX_COEFF_BYTES)/4;
                if (!classifier(model, &mem, i, d, tables, check)) return 0;
                break;
            }
            if (op.kind != 2 && (sdk || mem.acc_dst || op.kind != 8)) return 0;
            if (!operation(work, model, &mem, &op, d, check, cancel)) return 0;
        }
#ifdef NBG_MODEL_OFFLINE
        if (mem.input_rows && mem.input_rows != x.sizes[2]) return 0;
#endif
        if (check && !softmax && memchr(mem.region[2], 0, y.logical_bytes)) return 0;
    }
    memcpy(output, mem.region[2], y.logical_bytes);
    return 1;
}

int npu_legacy(struct npu_workspace *work, const struct nbg_model *model,
               const uint8_t *input, uint8_t *output, const struct npu_cancel *cancel)
{
    return work && model && input && output &&
           images(work, model, input, output, cancel, 0,
                  (struct npu_buffer){work->decoded.canonical, sizeof work->decoded.canonical}, 0);
}

#ifdef NBG_MODEL_OFFLINE
int npu_host_accumulate(struct npu_workspace *work, const struct nbg_model *model,
                        const struct nbg_operation *op, uint8_t *input, uint8_t *sram,
                        uint32_t steps)
{
    struct nbg_span nn;
    struct nbg_tensor x, y;
    uint32_t d[48];
    if (!steps || model->header.nn_bytes != sizeof d ||
        !nbg_model_section(model, NBG_NN, &nn) || ((uint64_t)op->index + 1)*sizeof d > nn.bytes ||
        !nbg_model_tensor(model, NBG_INPUT, 0, &x) || x.format != 2 || x.quantization != 2 ||
        !nbg_model_tensor(model, NBG_OUTPUT, 0, &y) || (y.format != 2 && y.format != 3) ||
        y.quantization != 2) return 0;
    memcpy(d, nn.data + op->index*sizeof d, sizeof d);
    /* Both images are disjoint and the whole input port is initialized. */
    struct memory mem = {.acc_dst=8, .steps=steps, .region={[1]=input, [8]=sram},
                         .size={[1]=x.logical_bytes, [8]=model->header.vip_sram_bytes}};
    return operation(work, model, &mem, op, d, 0, NULL);
}

int npu_host_vision(struct npu_workspace *work, const struct nbg_model *model,
                    const uint8_t *input, uint8_t *output, struct npu_buffer graph, int sdk, uint32_t steps)
{
    return images(work, model, input, output, NULL, sdk, graph, steps);
}
#endif
