/* Resolve UINT8 image addresses only within emulator scratch. Verify
 * command and cache controls by canonical reconstruction for native
 * programs and by digest for the published legacy model. */
#include "legacy.h"
#include "encoding.h"
#include "coeff.h"
#include "a733_storage_digest.h"
#include <string.h>

enum { CORES = 8, GROUP = NPU_COEFF_GROUP, NO_RING = (1u << 26) - 1 };

struct image {
    uint8_t *data;
    unsigned base, end, ring;
    unsigned width, height, channels, row, plane;
};

struct memory {
    uint8_t *region[9];
    unsigned size[9];
};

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
    if (region > 8 || !mem->region[region] || base->transformed ||
        base->index != (region <= 2 ? 0 : -1)) return 0;
    a->data = mem->region[region];
    a->base = base->source_offset;
    a->end = mem->size[region];
    if (a->ring) {
        if (end->source != region || end->index != -1 || end->transformed != 1 ||
            end->source_offset > a->end || end->source_offset < a->ring ||
            a->base < end->source_offset - a->ring) return 0;
        a->end = end->source_offset;
    } else if (end->source) return 0;
    if (a->base >= a->end || !a->width || !a->height || !a->channels || !cell ||
        (uint64_t)cell * a->width > a->row || (uint64_t)a->row * a->height > a->plane) return 0;
    uint64_t span = (uint64_t)(a->channels - 1) * a->plane +
                    (uint64_t)(a->height - 1) * a->row + cell * a->width;
    if (region <= 2) return !a->base && span == a->end && span == (uint64_t)a->plane * a->channels;
    return span <= (a->ring ? a->ring : a->end - a->base);
}

/* Before computing anything, use one byte of readiness state per byte
 * of storage. Check every input before publishing any output of this op. */
static int ready(const struct image *a, unsigned cell, int write)
{
    for (unsigned c = 0; c < a->channels; ++c)
        for (unsigned y = 0; y < a->height; ++y)
            for (unsigned k = 0; k < a->width * cell; ++k) {
                uint8_t *p = a->data + address(a, c*a->plane + y*a->row + k);
                if (write) *p = 1;
                else if (!*p) return 0;
            }
    return 1;
}

/* The grouping follows Mesa etnaviv_ml_nn_v8.c. Ordinary filters interleave
 * nine taps per output. Depthwise filters stay contiguous on each core,
 * with descending channel order across the active cores of each group. */
static const uint8_t *filters(int16_t *weights, unsigned capacity, struct nbg_span coeff,
                              unsigned outputs, unsigned taps, unsigned block,
                              unsigned zero, int depthwise)
{
    unsigned padded = (taps + GROUP - 1) / GROUP * GROUP;
    const uint8_t *h = coeff.data;
    if (coeff.bytes < 64 || h[0] != 0x10 || !block || !taps || outputs > capacity / taps) return NULL;
    unsigned used = outputs * taps;
    uint8_t *stream = (uint8_t *)(weights + used);
    unsigned offset = 64;
    for (unsigned core = 0; core < CORES && core < outputs; ++core) {
        unsigned count = outputs / CORES + (core < outputs % CORES);
        unsigned n = 2 + count * padded;
        uint32_t bits;
        memcpy(&bits, h + 28 + 4*core, 4);
        if (n > 2 * (capacity - used) || bits > (n + 1) * 13 + 12) return NULL;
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
                    if (t < taps) weights[o*taps+t] = (int)(uint8_t)(src[i] + zero) - (int)zero;
                    else if (src[i]) return NULL;
                }
            }
        }
    }
    if (coeff.bytes - offset != (outputs*4 + 63)/64*64) return NULL;
    return h + offset;
}

/* The last output window must fit and one more step must not. Native
 * padding is symmetric. A legacy 3x3 tile can take its leading row from
 * the preceding tile and still use one trailing border pixel. */
static int extent(unsigned input, unsigned output, unsigned kernel, unsigned step, unsigned pad, int legacy)
{
    unsigned end = (output - 1) * step + kernel;
    unsigned padded = input + pad + (legacy ? (kernel == 3) : pad);
    return end <= padded && padded - end < step;
}

static int operation(struct npu_workspace *work, const struct nbg_model *model, const struct memory *mem,
                     const struct nbg_operation *op, const uint32_t d[48], int check,
                     const struct npu_cancel *cancel)
{
    struct nbg_patch src = {0}, dst = {0}, src_end = {0}, dst_end = {0};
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
            if (!q || q->source) return 0;
            *q = p;
        }
    }
    if (src.source == 2 || dst.source == 1 || (src.source == 1) != (op->index == 0) ||
        (dst.source == 2) != (op->index + 2 == model->header.operation_count)) return 0;

    int transpose = d[0] == 0x80000000, depthwise = (d[22] >> 17) & 1;
    unsigned inputs = (d[0] >> 6) & 16383, outputs = d[4] & 16383;
    unsigned cell = transpose ? d[5] : 1, step = 1 + ((d[20] >> 30) & 1);
    struct image x = {.width=d[1] >> 6 & 8191, .height=d[1] >> 19,
        .channels=transpose || depthwise ? outputs : inputs, .row=d[16] & 65535,
        .plane=d[16] >> 16, .ring=(d[20] & NO_RING)*64};
    struct image y = {.width=d[3] >> 6 & 8191, .height=d[3] >> 19,
        .channels=outputs, .row=d[17] & 65535, .plane=d[8] >> 16, .ring=(d[18] & NO_RING)*64};
    if ((d[1] & 63) || (d[3] & 63) != 8 || (d[19] & NO_RING) != (y.ring ? 0 : NO_RING) ||
        (d[21] & NO_RING) != (x.ring ? 0 : NO_RING)) return 0;
    if (transpose) {
        if (coeff.data || (d[31] & 3) != 2 || x.width != y.height || x.height != y.width ||
            (d[11] >> 28) || (d[12] >> 28) || d[27] != 0x15000) return 0;
        x.row |= (d[11] & 4095) << 16;
        y.row |= (d[12] & 4095) << 16;
        x.plane |= (d[11] >> 12) << 16;
        y.plane |= (d[12] >> 12) << 16;
    } else {
        if (!coeff.data || (d[0] & 0xf8000003) != 0xe0000002 || (d[4] & 0xc000) != 0x4000 ||
            (d[18] & (1u << 26)) || (d[15] & 0x003ffc03) || (d[2] & 0x02ffffc0) ||
            d[29] != 0x7f800000 || d[30] != 0xff800000 ||
            y.width % step || y.height % step) return 0;
        x.plane |= d[26] << 16;
        y.plane |= d[26] & 0xffff0000;
        y.width /= step;
        y.height /= step;
    }
    if (!bind_image(&x, mem, &src, &src_end, cell) || !bind_image(&y, mem, &dst, &dst_end, cell))
        return 0;
    if (check) return ready(&x, cell, 0) && ready(&y, cell, 1);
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
        (legacy && (px > 1 || py > 1)) || scale < 0x00800000 || scale >= 0x40000000 ||
        !extent(x.width, y.width, kw, step, px, legacy) || !extent(x.height, y.height, kh, step, py, legacy)) return 0;
    /* Reserve a contiguous prefix of the existing INT16 scratch for decoded
     * weights. filters() fits the current byte stream into the unused tail. */
    int16_t *weights = work->decoded.subsample.weights;
    const uint8_t *bias = filters(weights, NPU_SUB_WEIGHTS, coeff, outputs, taps,
                                  d[0] >> 20 & 127, d[22] & 255, depthwise);
    if (!bias) return 0;
    for (unsigned o = 0; o < outputs; ++o) {
        if (npu_cancelled(cancel)) return 0;
        int32_t b;
        memcpy(&b, bias + 4*o, 4);
        /* Accumulate a short row at a time. Reuse each weight across
         * adjacent pixels and keep the input stride inside the plane. */
        enum { TILE = 32 }; /* 256 bytes of stack */
        for (unsigned v = 0; v < y.height; ++v) {
            for (unsigned u = 0; u < y.width; u += TILE) {
                int64_t sum[TILE];
                unsigned n = y.width - u < TILE ? y.width - u : TILE;
                for (unsigned i = 0; i < n; ++i) sum[i] = b;
                const int16_t *w = weights + o*taps;
                for (unsigned c = 0; c < inputs; ++c) {
                    unsigned plane = (depthwise ? o : c) * x.plane;
                    for (unsigned r = 0; r < kh; ++r) {
                        unsigned row = v*step + r - py;
                        for (unsigned s = 0; s < kw; ++s) {
                            unsigned col = u*step + s - px;
                            int weight = *w++;
                            if (row < x.height && col < x.width && col + (n-1)*step < x.width) {
                                unsigned pos = plane + row*x.row + col;
                                for (unsigned i = 0; i < n; ++i)
                                    sum[i] += (x.data[address(&x, pos + i*step)] - 128) * weight;
                            } else {
                                for (unsigned i = 0; i < n; ++i, col += step) {
                                    int pixel = row < x.height && col < x.width ?
                                        x.data[address(&x, plane + row*x.row + col)] : iz;
                                    sum[i] += (pixel - 128) * weight;
                                }
                            }
                        }
                    }
                }
                for (unsigned i = 0; i < n; ++i) {
                    int64_t value = npu_rescale(sum[i], scale) + oz;
                    if ((d[2] & (1u << 24)) && value < oz) value = oz;
                    y.data[address(&y,o*y.plane+v*y.row+u+i)] = value < 0 ? 0 : value > 255 ? 255 : value;
                }
            }
        }
    }
    return 1;
}

static int published_model(const struct nbg_model *model)
{
    /* Only this published network has verified legacy dispatch flags.
     * Its weights and operations are decoded from the graph itself. */
    static const uint8_t published[32] = {
        0xfc,0x0d,0x50,0xbd,0xc8,0x63,0xe4,0xdf,
        0xc7,0x4e,0xef,0x6d,0xad,0x9d,0x34,0x65,
        0x5c,0x56,0x0e,0x75,0x9a,0x2f,0x42,0x69,
        0x79,0xa0,0x1c,0x50,0x5f,0xa9,0xb9,0x5f
    };
    uint8_t digest[32];
    storage_digest_bytes(model->data, model->bytes, digest);
    return !memcmp(digest, published, sizeof digest);
}

/* Tiles that share a coefficient table entry also share the filter
 * geometry and quantization. The first use supplies the top padding.
 * Recover the INT32 bias for (x - input_zero) * (w - weight_zero)
 * by undoing the core's fixed subtraction of 128. */
size_t npu_legacy_parameters(struct npu_workspace *work, const struct nbg_model *model)
{
    struct nbg_span desc;
    if (!work || !model || !published_model(model) || !nbg_model_section(model, NBG_NN, &desc))
        return 0;
    uint8_t *out = (uint8_t *)work->decoded.canonical;
    size_t used = 0;
    unsigned bank = 0;
    for (unsigned i = 1; i < model->header.operation_count; ++i) {
        struct nbg_operation op;
        if (!nbg_model_operation(model, i, &op)) return 0;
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
            int16_t *weights = work->decoded.subsample.weights;
            const uint8_t *bias = filters(weights, NPU_SUB_WEIGHTS, coeff, outputs, taps,
                                          (d[0] >> 20) & 127, wz, depthwise);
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
                    int w = weights[o*taps + t];
                    out[used + o*taps + t] = w + wz;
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
    unsigned step, bank;
};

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
    if (op.kind == 8) {
        d[0] = d[4];
        d[1] = d[5];
        d[2] = (d[16] >> 16) | ((d[11] >> 12) << 16);
        d[3] = (d[8] >> 16) | ((d[12] >> 12) << 16);
        return 1;
    }
    struct nbg_span coeff;
    if (op.kind != 2 || !nbg_model_table(m, NBG_COEFF_TABLE, r->bank++, &coeff)) return 0;
    s->coeff = coeff.data;
    s->bytes = coeff.bytes;
    return 1;
}

static int canonical_vision(struct npu_workspace *w, const struct nbg_model *m,
                            const struct nbg_tensor *x, const struct nbg_tensor *y)
{
    struct vision_reader r = {.model=m};
    unsigned steps = m->header.operation_count - 1;
    if (!nbg_model_section(m, NBG_NN, &r.desc) || r.desc.bytes != (uint64_t)steps * 192) return 0;
    unsigned kernels = m->sections[NBG_COEFF_TABLE].bytes / 8;
    unsigned patches = m->sections[NBG_PATCH].bytes / 28, base = 1 + 3*steps + kernels;
    if (patches < base || (patches - base) % 2) return 0;
    struct npu_vision_layout layout = {steps, kernels, (patches-base)/2, x->scale_bits, y->scale_bits, y->dimensions};
    size_t bytes = npu_vision(&w->decoded, layout, read_vision, &r);
    return bytes == m->bytes && !memcmp(w->decoded.canonical, m->data, bytes);
}

static int images(struct npu_workspace *work, const struct nbg_model *model, uint8_t *base,
                  const uint8_t *input, uint8_t *output, const struct npu_cancel *cancel)
{
    const struct nbg_model_header *h = &model->header;
    struct nbg_span desc;
    struct nbg_tensor x, y;
    if (h->target != 0x1000003b || h->nn_bytes != 192 ||
        h->input_count != 1 || h->output_count != 1 || h->operation_count < 2 ||
        !nbg_model_tensor(model, NBG_INPUT, 0, &x) || !nbg_model_tensor(model, NBG_OUTPUT, 0, &y) ||
        !x.logical_bytes || !y.logical_bytes || x.format != 2 || y.format != 2 ||
        x.quantization != 2 || y.quantization != 2 ||
        !nbg_model_section(model, NBG_NN, &desc) || desc.bytes / 192 != h->operation_count - 1)
        return 0;
    if (work) {
        if (h->version == NBG_MODEL_VERSION) {
            if (!published_model(model)) return 0;
        } else if (h->version != NBG_MODEL_DIRECTORY_VERSION || !canonical_vision(work, model, &x, &y))
            return 0;
    }

    /* Relocation sources 1/2 are the ports, 3 is the external pool and 8
     * is VIP SRAM. Reuse the canonical-graph buffer for their disjoint spans. */
    struct memory mem = {.size={[1]=x.logical_bytes,[2]=y.logical_bytes,
                                [3]=h->pool_bytes,[8]=h->vip_sram_bytes}};
    size_t bytes = 0;
    for (unsigned i = 0; i < 9; ++i) {
        if (mem.size[i] > NPU_GRAPH_BYTES - bytes) return 0;
        if (mem.size[i]) mem.region[i] = base + bytes;
        bytes += mem.size[i];
    }
    memset(base, 0, bytes);
    memset(mem.region[1], 1, x.logical_bytes);
    for (int check = 1; check >= 0; --check) {
        if (!work && !check) return 1;
        if (!check) memcpy(mem.region[1], input, x.logical_bytes);
        for (unsigned i = 1; i < h->operation_count; ++i) {
            struct nbg_operation op;
            uint32_t d[48];
            if (npu_cancelled(cancel) || !nbg_model_operation(model, i, &op) ||
                (op.kind != 2 && op.kind != 8) || op.index != i-1) return 0;
            memcpy(d, desc.data + (i-1)*sizeof d, sizeof d);
            if (!operation(work, model, &mem, &op, d, check, cancel)) return 0;
        }
    }
    memcpy(output, mem.region[2], y.logical_bytes);
    return 1;
}

int npu_vision_ready(const struct nbg_model *model, uint8_t *memory)
{
    return images(NULL, model, memory, NULL, NULL, NULL);
}

int npu_legacy(struct npu_workspace *work, const struct nbg_model *model,
               const uint8_t *input, uint8_t *output, const struct npu_cancel *cancel)
{
    return work && model && input && output &&
           images(work, model, (uint8_t *)work->decoded.canonical, input, output, cancel);
}
