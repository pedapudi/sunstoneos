#include "subsample.h"
#include "silu.h"
#include <string.h>

typedef uint32_t u32;
enum { C = NPU_DW_CHANNELS, K = NPU_DW_TAPS, X = 158, Y = X - K + 1,
       CORES = 8, PER_CORE = C / CORES, BLOCK = 6, GROUP = 9,
       PAD = (C * K + GROUP - 1) / GROUP * GROUP,
       LINE = 64, BIASES = (6 * C + LINE - 1) / LINE * LINE,
       RING = (2 * C * X + 255) & ~255,
       TABLE = SILU_WORDS * 4, TAIL = BIASES + TABLE, SRAM = 512 * 1024 };

/* Both temporal and spatial convolutions interleave groups of nine
 * taps. The temporal kernel stores one active channel per output. */
struct geometry {
    unsigned taps, block, pad;
    int diagonal;
};
static const struct geometry temporal = {K, BLOCK, PAD, 1};
static const struct geometry spatial[] = {
    [NPU_SUB_FOLD] = {5*2*2, 2, 27, 0},
    [NPU_SUB_CONV] = {C*3*3, BLOCK, C*9, 0},
    [NPU_SUB_PROJ] = {C*20, BLOCK, (C*20+8)/9*9, 0},
};

struct book {
    const struct npu_depthwise_dict *dict;
    unsigned count, rank[9];
};

/* Two common zero runs fit in one prefix. Extra runs use a 1-, 3- or
 * 4-bit index. Classes 1..6 code small signed values, 7 a full literal.
 * A missing magnitude class falls back to a literal. */
static int codebook(struct book *b, const struct npu_depthwise_dict *d, int diagonal)
{
    b->dict = d;
    unsigned n = d->runs[10] ? 18 : d->runs[4] ? 10 : d->runs[0] ? 4 : 0;
    b->count = n;
    if (diagonal && (n < 10 || d->runs[0] != 256 || d->runs[2] != 1)) return 0;
    if (!diagonal && n && d->runs[0] != 1) return 0;
    for (unsigned i = 0; i < 18; ++i) {
        if (i >= n ? d->runs[i] != 0 : !d->runs[i] || d->runs[i] > 256) return 0;
        if (i >= 3 && i < n && d->runs[i] <= d->runs[i-1]) return 0;
        if (i < n)
            for (unsigned j = 0; j < i; ++j)
                if (d->runs[i] == d->runs[j]) return 0;
    }
    for (unsigned i = 0; i < 9; i++) b->rank[i] = 8;
    for (unsigned i = 0; i < 8; ++i) {
        unsigned k = d->lengths[i];
        if (k > 8 || b->rank[k] < 8) return 0;
        b->rank[k] = i;
    }
    if (!diagonal) return n ? b->rank[0] < 8 && b->rank[7] < 8 && b->rank[8] < 8
                            : b->rank[8] == 8;
    return b->rank[0] < 2 && b->rank[1] < 2 && b->rank[7] >= 6 &&
           b->rank[7] < 8 && b->rank[8] < 8;
}

struct symbol { unsigned rank, sign, value; };
struct stream {
    const struct book *book;
    const uint8_t *in;
    uint8_t *out;
    unsigned at, limit, cycle;
    struct symbol pipe[3][2];
};

static unsigned bits(struct stream *s, unsigned v, unsigned n)
{
    if (s->at + n > s->limit) {
        s->at = s->limit + 1;
        return 0;
    }
    unsigned result = 0;
    for (unsigned j = 0; j < n; ++j, ++s->at) {
        unsigned index = s->at / 8, shift = s->at % 8;
        if (s->out && !shift) s->out[index] = 0;
        if (s->out) s->out[index] |= ((v >> j) & 1) << shift;
        else result |= ((s->in[index] >> shift) & 1) << j;
    }
    return s->out ? v : result;
}

/* Like the byte codec in conv.c, each cycle transfers two prefixes,
 * extensions of the previous pair, and payloads from two cycles ago.
 * For small INT16 values the low eight bits precede any sign and
 * magnitude bits not already folded into the prefix or extension. */
static struct symbol *cycle(struct stream *s)
{
    static const unsigned prefix[] = {0,1,7,3,6,2,2,2};
    static const unsigned rank[] = {0,1,7,3,0,1,4,2};
    unsigned i = s->cycle++;
    struct symbol *a = s->pipe[i % 3], *b = s->pipe[(i + 2) % 3], *c = s->pipe[(i + 1) % 3];
    for (unsigned j = 0; j < 2; ++j) {
        unsigned r = a[j].rank;
        unsigned p = bits(s, prefix[r] | (r < 2 ? a[j].sign << 2 : 0), 3);
        if (s->in) a[j] = (struct symbol){rank[p],p >> 2,0};
    }
    if (i) for (unsigned j = 0; j < 2; ++j) {
        unsigned r = b[j].rank;
        if (r < 5) continue;
        unsigned e = bits(s, r == 5 ? 1 | b[j].sign << 1 : r == 6 ? 2 : 0, 2);
        b[j].rank = e & 1 ? 5 : e ? 6 : 7;
        if (b[j].rank == 5) b[j].sign = e >> 1;
    }
    if (i < 2) return NULL;
    for (unsigned j = 0; j < 2; ++j) {
        struct symbol *v = &c[j];
        unsigned k = s->book->dict->lengths[v->rank];
        unsigned split = v->rank < 2 || v->rank == 5;
        if (s->book->count && k >= 7) {
            unsigned n = k == 7 ? 16 : s->book->count == 4 ? 1 : s->book->count == 10 ? 3 : 4;
            v->value = bits(s, v->value >> split, n - split) << split;
            if (split) v->value |= v->sign;
        } else if (k || !s->book->count) {
            unsigned low = bits(s, v->value, 8);
            if (!split) v->sign = bits(s, v->sign, 1);
            v->value = low | bits(s, v->value >> 8, k ? k - 1 : 0) << 8;
        } else if (!split) v->sign = bits(s, v->sign, 1);
    }
    return c;
}

static void emit(struct stream *s, unsigned k, unsigned sign, unsigned value, unsigned *n)
{
    s->pipe[s->cycle % 3][*n & 1] = (struct symbol){s->book->rank[k], sign, value};
    if (++*n % 2 == 0) cycle(s);
}

static unsigned magnitude_bits(unsigned high)
{
    unsigned length = 0;
    while (high) {
        ++length;
        high >>= 1;
    }
    return length;
}

/* Dense spatial kernels encode every tap, including padding. Rank the
 * signed high-byte lengths by frequency so common values need fewer
 * prefix bits. All eight lengths have codes, including unseen ones. */
static void dense_dictionary(struct npu_depthwise_dict *d, const struct geometry *g, const int16_t *w)
{
    unsigned counts[8] = {CORES + C * (g->pad - g->taps)};
    for (unsigned i = 0; i < C * g->taps; ++i) {
        int v = w[i];
        ++counts[magnitude_bits((v < 0 ? ~v : v) >> 8)];
    }
    for (unsigned i = 0; i < 8; ++i) {
        unsigned j = i;
        while (j && counts[i] > counts[d->lengths[j-1]]) {
            d->lengths[j] = d->lengths[j-1];
            --j;
        }
        d->lengths[j] = i;
    }
}

static void emit_value(struct stream *s, int value, unsigned *n)
{
    unsigned hi = (value < 0 ? ~value : value) >> 8;
    /* Without runs all eight classes describe high-byte lengths.
     * Run mode reserves classes 0 and 7 for zeros and literals. */
    if (s->book->count) ++hi;
    unsigned length = magnitude_bits(hi);
    if (s->book->count && (!value || length >= 7 || s->book->rank[length] == 8))
        emit(s, 7, value & 1, (uint16_t)value, n);
    else emit(s, length, value < 0, (hi << 8) | (value & 255), n);
}

static void zeros(struct stream *s, unsigned count, unsigned *n)
{
    const uint16_t *runs = s->book->dict->runs;
    while (count) {
        unsigned best = runs[0] == 1 ? 0 : 2;
        for (unsigned j = 0; j < s->book->count; ++j)
            if (runs[j] <= count && runs[j] > runs[best]) best = j;
        count -= runs[best];
        if (best < 2) emit(s, 0, best, 0, n);
        else emit(s, 8, best & 1, best - 2, n);
    }
}

/* Interleave groups within a block. A literal ends each padded kernel. */
static unsigned encode(struct stream *s, const struct geometry *g, unsigned core, const int16_t *w)
{
    unsigned n = 0, gap = 0;
    emit_value(s, PER_CORE, &n);
    for (unsigned base = 0; base < PER_CORE; base += g->block) {
        unsigned size = PER_CORE - base < g->block ? PER_CORE - base : g->block;
        for (unsigned group = 0; group < g->pad; group += GROUP) {
            for (unsigned j = 0; j < size; j++) {
                unsigned channel = base * CORES + core * size + j;
                unsigned start = g->diagonal ? channel * K : 0;
                const int16_t *row = w + channel * g->taps;
                int last = group + GROUP == g->pad;
                if (!last && (group + GROUP <= start || group >= start + g->taps)) {
                    gap += GROUP;
                    continue;
                }
                for (unsigned k = group; k < group + GROUP; ++k) {
                    int v = k >= start && k < start + g->taps ? row[k-start] : 0;
                    if (!v && s->book->count && k + 1 < g->pad) ++gap;
                    else {
                        zeros(s, gap, &n);
                        gap = 0;
                        emit_value(s, v, &n);
                    }
                }
            }
        }
    }
    unsigned odd = n % 2;
    if (odd) emit_value(s, 0, &n);
    for (unsigned j = 0; j < 4; ++j) emit(s, s->book->dict->lengths[0], odd, 0, &n);
    return s->at <= s->limit ? s->at : 0;
}

static int decode(struct stream *s, const struct geometry *g, unsigned core, int16_t *w)
{
    unsigned count = 0, pos = 0;
    while (s->at < s->limit) {
        struct symbol *pair = cycle(s);
        if (!pair) continue;
        for (unsigned j = 0; j < 2; j++) {
            struct symbol v = pair[j];
            unsigned k = s->book->dict->lengths[v.rank];
            if (s->book->count && (k == 0 || k == 8)) {
                pos += s->book->dict->runs[k ? v.value + 2 : v.sign];
                if (pos > g->pad * PER_CORE) return 0;
                continue;
            }
            int value = (int16_t)v.value;
            if (!s->book->count || k != 7) {
                int high = k ? (1 << (k - 1)) + (v.value >> 8) : 0;
                if (!s->book->count) high++;
                value = 256 * (v.sign ? -high : high - 1) + (v.value & 255);
            }
            if (!count++) {
                if (value != PER_CORE || pos) return 0;
                continue;
            }
            if (pos >= g->pad * PER_CORE) {
                if (value || pos != g->pad * PER_CORE) return 0;
                ++pos; /* Odd lane padding. */
                continue;
            }
            if (value) {
                unsigned base = pos / (g->block * g->pad) * g->block, local = pos - base * g->pad;
                unsigned size = PER_CORE - base < g->block ? PER_CORE - base : g->block;
                unsigned channel = base * CORES + core * size + local / GROUP % size;
                unsigned tap = local / (GROUP * size) * GROUP + local % GROUP;
                unsigned start = g->diagonal ? channel * K : 0;
                if (tap < start || tap >= start + g->taps) return 0;
                w[channel * g->taps + tap - start] = value;
            }
            ++pos;
        }
    }
    return count && s->at == s->limit && pos >= g->pad * PER_CORE;
}

/* The NN subtracts 128 from each input. Compensate in the 48-bit
 * bias. A 3520-tap sum fits int32, but its correction need not. */
static int64_t correction(const int16_t *w, unsigned taps)
{
    int sum = 0;
    for (unsigned j = 0; j < taps; j++) sum += w[j];
    return INT64_C(128) * sum;
}

/* At most five prefix and sixteen payload bits per symbol, including
 * the kernel count and odd lane, followed by four drain prefixes. */
static unsigned stream_limit(const struct geometry *g)
{
    return (PER_CORE * g->pad + 2) * 21 + 12;
}

static int encode_kernels(const struct geometry *g, const struct npu_subsample_kernel *p,
                          uint8_t *coeff, u32 capacity, u32 *bytes)
{
    struct book b;
    if (!p || !p->weights || !p->bias || !coeff || !bytes || capacity < LINE + BIASES) return 0;
    /* Temporal runs span one group of idle kernels. Powers of two
     * cover the remaining gap. Dense kernels use the tap histogram. */
    static const struct npu_depthwise_dict standard = {
        {256, (BLOCK - 1) * GROUP, 1,2,4,8,16,32,64,128}, {0,1,2,3,4,5,8,7}
    };
    struct npu_depthwise_dict dense = {0};
    const struct npu_depthwise_dict *dict = &p->dict;
    if (!memcmp(dict, &dense, sizeof dense)) {
        if (!g->diagonal) dense_dictionary(&dense, g, p->weights);
        dict = g->diagonal ? &standard : &dense;
    }
    if (!codebook(&b, dict, g->diagonal)) return 0;
    memset(coeff, 0, LINE);
    coeff[0] = 1u << 4 | 1u << 1; /* Version one, INT16. */
    coeff[1] = b.count;
    for (unsigned i = 0; i < b.count; i++) coeff[2+i] = b.dict->runs[i] - 1;
    for (unsigned i = 0; i < 8; i++) coeff[20+i/2] |= b.dict->lengths[i] << (i%2 * 4);
    unsigned pos = LINE;
    for (unsigned i = 0; i < CORES; i++) {
        unsigned available = capacity - pos - BIASES;
        unsigned limit = stream_limit(g);
        if (available < (limit + 7) / 8) limit = available * 8;
        struct stream s = {.book=&b, .out=coeff+pos, .limit=limit};
        u32 n = encode(&s, g, i, p->weights);
        u32 size = (n + 511) / 512 * LINE;
        if (!n || size > capacity - pos - BIASES) return 0;
        memcpy(coeff + 28 + i*4, &n, 4);
        memset(coeff + pos + (n+7)/8, 0, size - (n+7)/8);
        pos += size;
    }
    memset(coeff + pos, 0, BIASES);
    for (unsigned i = 0; i < C; i++) {
        int64_t v = p->bias[i] + correction(p->weights + i*g->taps, g->taps);
        memcpy(coeff + pos + 6*i, &v, 6);
    }
    pos += BIASES;
    *bytes = pos;
    return 1;
}

static int decode_kernels(const struct geometry *g, const uint8_t *coeff, u32 bytes,
                          struct npu_subsample_kernel *out, int16_t *weights, int32_t *bias)
{
    if (!coeff || !weights || !bias || !out || bytes < LINE + BIASES || coeff[0] != 0x12 || coeff[1] > 18) return 0;
    *out = (struct npu_subsample_kernel){.weights=weights, .bias=bias};
    for (unsigned i = 0; i < coeff[1]; i++) out->dict.runs[i] = 1u + coeff[2+i];
    for (unsigned i = 0; i < 8; i++) out->dict.lengths[i] = (coeff[20+i/2] >> (i%2 * 4)) & 15;
    struct book b;
    if (!codebook(&b, &out->dict, g->diagonal) || b.count != coeff[1]) return 0;
    memset(weights, 0, C*g->taps*sizeof *weights);
    unsigned pos = LINE;
    for (unsigned i = 0; i < CORES; i++) {
        u32 n;
        memcpy(&n, coeff + 28 + i*4, 4);
        if (!n || n > stream_limit(g)) return 0;
        unsigned size = (n + 511) / 512 * LINE;
        struct stream s = {.book=&b, .in=coeff+pos, .limit=n};
        if (size > bytes - pos - BIASES || !decode(&s, g, i, weights)) return 0;
        pos += size;
    }
    if (bytes - pos != BIASES) return 0;
    for (unsigned i = 0; i < C; i++) {
        int64_t v = 0;
        memcpy(&v, coeff + pos + 6*i, 6);
        v -= (v >> 47) << 48;
        v -= correction(weights + g->taps*i, g->taps);
        if (v < INT32_MIN || v > INT32_MAX) return 0;
        bias[i] = v;
    }
    return 1;
}

u32 npu_subsample_weights(enum npu_subsample_stage stage)
{
    return (unsigned)stage <= NPU_SUB_PROJ ? C * spatial[stage].taps : 0;
}

int npu_subsample_encode(enum npu_subsample_stage stage, const struct npu_subsample_kernel *kernel,
                         uint8_t *coeff, u32 capacity, u32 *bytes)
{
    return (unsigned)stage <= NPU_SUB_PROJ &&
           encode_kernels(&spatial[stage], kernel, coeff, capacity, bytes);
}

int npu_subsample_decode(enum npu_subsample_stage stage, const uint8_t *coeff, u32 bytes,
                         struct npu_subsample_kernel *kernel, int16_t *weights, int32_t *bias)
{
    return (unsigned)stage <= NPU_SUB_PROJ &&
           decode_kernels(&spatial[stage], coeff, bytes, kernel, weights, bias);
}

int npu_depthwise_lower(const struct npu_depthwise *p, u32 d[48], uint8_t *coeff,
                        u32 capacity, u32 *bytes)
{
    if (!p || !d || !bytes || (uintptr_t)coeff % 4 || capacity < LINE + TAIL) return 0;
    if (capacity > SRAM) capacity = SRAM;
    struct npu_subsample_kernel k = {p->weights, p->bias, p->dict};
    u32 pos;
    if (!encode_kernels(&temporal, &k, coeff, capacity - TABLE, &pos)) return 0;
    if (!silu_table(p->input_fl, p->weight_fl, p->pre_fl, p->output_fl, (u32 *)(coeff + pos))) return 0;
    *bytes = pos + TABLE;

    /* The kernel cache follows the input ring and excludes the SiLU
     * table. Reserve up to three extra lines for a four-line burst. */
    memset(d, 0, 48 * sizeof *d);
    d[0] = 7u << 29 | BLOCK << 20 | C << 6 | (K & 15) << 2 | 2;
    d[1] = 1u << 19 | X << 6;
    d[2] = (127u & 31) << 27;
    d[3] = 1u << 19 | Y << 6 | 1u << 3;
    d[4] = 1u << 25 | 64u << 18 | 1u << 14 | C;
    d[8] = 2*Y << 16 | 1u << 12 | 4;
    d[11] = 96 * 1024 + RING;
    d[12] = d[11] + ((pos + 3*LINE + 255) & ~255u);
    if (d[12] > SRAM - 2*C*Y) return 0;
    d[15] = 3u << 28 | 7u << 19;
    d[16] = 2*X << 16 | 2*X;
    d[17] = 2*Y;
    d[18] = 1u << 28 | 2*C*Y / LINE;
    d[20] = 3u << 27 | RING / LINE;
    d[23] = 2;
    d[27] = 0x15000 | (K >> 4) << 21;
    d[29] = 0x7f800000;
    d[30] = 0xff800000;
    d[31] = 15u << 11 | 1;
    d[35] = (1u << 27) - 1;
    return 1;
}

int npu_depthwise_decode(const uint8_t *coeff, u32 bytes, struct npu_depthwise *out,
                         int16_t *weights, int32_t *bias)
{
    struct npu_subsample_kernel k;
    if (!out || bytes > SRAM || bytes < LINE + TAIL ||
        !decode_kernels(&temporal, coeff, bytes - TABLE, &k, weights, bias)) return 0;
    struct npu_depthwise p = {.input_fl=out->input_fl, .weights=weights, .bias=bias, .dict=k.dict};
    unsigned acc;
    if (!silu_decode((const void *)(coeff + bytes - TABLE), &acc, &p.pre_fl, &p.output_fl) ||
        acc < p.input_fl || acc - p.input_fl > 15) return 0;
    p.weight_fl = acc - p.input_fl;
    *out = p;
    return 1;
}

int npu_depthwise_run(const struct npu_depthwise *p, const u32 *table,
                      const int16_t *input, int16_t *output)
{
    if (!p || !p->weights || !p->bias || !table || !input || !output) return 0;
    for (unsigned c = 0; c < C; c++)
        for (unsigned i = 0; i < Y; i++) {
            int64_t acc = p->bias[c];
            for (unsigned j = 0; j < K; j++) acc += p->weights[c*K+j] * input[c*X+i+j];
            output[c*Y+i] = silu_evaluate(table, acc);
        }
    return 1;
}
