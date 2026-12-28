#include "depthwise.h"
#include "silu.h"
#include <string.h>

typedef uint32_t u32;
enum { C = NPU_DW_CHANNELS, K = NPU_DW_TAPS, X = 158, Y = X - K + 1,
       CORES = 8, PER_CORE = C / CORES, BLOCK = 6, GROUP = 9,
       PAD = (C * K + GROUP - 1) / GROUP * GROUP,
       LINE = 64, BIASES = (6 * C + LINE - 1) / LINE * LINE,
       RING = (2 * C * X + 255) & ~255,
       TABLE = SILU_WORDS * 4, TAIL = BIASES + TABLE, SRAM = 512 * 1024 };

struct book {
    const struct npu_depthwise_dict *dict;
    unsigned count, rank[9];
};

/* Two common zero runs fit in one prefix. Extra runs use a 3- or
 * 4-bit index. Classes 1..6 code small signed values, 7 a full literal.
 * A missing magnitude class falls back to a literal. */
static int codebook(struct book *b, const struct npu_depthwise_dict *d)
{
    static const struct npu_depthwise_dict standard = {
        {256, (BLOCK - 1) * GROUP, 1,2,4,8,16,32,64,128}, {0,1,2,3,4,5,8,7}
    };
    /* Default runs span one full group of idle kernels and use
     * binary decomposition for any remaining gap. */
    static const struct npu_depthwise_dict empty = {0};
    b->dict = memcmp(d, &empty, sizeof empty) ? d : &standard;
    d = b->dict;
    unsigned n = d->runs[10] ? 18 : 10;
    b->count = n;
    if (d->runs[0] != 256 || d->runs[2] != 1) return 0;
    for (unsigned i = 0; i < 18; ++i) {
        if (i >= n ? d->runs[i] != 0 : !d->runs[i] || d->runs[i] > 256) return 0;
        if (i >= 3 && i < n && d->runs[i] <= d->runs[i-1]) return 0;
        if (i < n && i && (d->runs[i] == 256 || (i >= 2 && d->runs[i] == d->runs[1]))) return 0;
    }
    for (unsigned i = 0; i < 9; i++) b->rank[i] = 8;
    for (unsigned i = 0; i < 8; ++i) {
        unsigned k = d->lengths[i];
        if (k > 8 || b->rank[k] < 8) return 0;
        b->rank[k] = i;
    }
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
        if (k == 8) {
            unsigned n = s->book->count == 10 ? 3 : 4;
            v->value = bits(s, v->value >> split, n - split) << split;
            if (split) v->value |= v->sign;
        } else if (k == 7) v->value = bits(s, v->value, 16);
        else if (k) {
            unsigned low = bits(s, v->value, 8);
            if (!split) v->sign = bits(s, v->sign, 1);
            v->value = low | bits(s, v->value >> 8, k - 1) << 8;
        }
    }
    return c;
}

static void emit(struct stream *s, unsigned k, unsigned sign, unsigned value, unsigned *n)
{
    s->pipe[s->cycle % 3][*n & 1] = (struct symbol){s->book->rank[k], sign, value};
    if (++*n % 2 == 0) cycle(s);
}

static void emit_value(struct stream *s, int value, unsigned *n)
{
    unsigned hi = (value < 0 ? ~value : value) >> 8;
    unsigned length = 0;
    for (unsigned x = hi + 1; x; x >>= 1) ++length;
    if (!value || length >= 7 || s->book->rank[length] == 8)
        emit(s, 7, 0, (uint16_t)value, n);
    else emit(s, length, value < 0, ((hi + 1) << 8) | (value & 255), n);
}

static void zeros(struct stream *s, unsigned count, unsigned *n)
{
    const uint16_t *runs = s->book->dict->runs;
    while (count) {
        unsigned best = 2;
        if (count >= 256) best = 0;
        else {
            for (unsigned j = 3; j < s->book->count && runs[j] <= count; ++j) best = j;
            if (runs[1] <= count && runs[1] > runs[best]) best = 1;
        }
        count -= runs[best];
        if (best < 2) emit(s, 0, best, 0, n);
        else emit(s, 8, best & 1, best - 2, n);
    }
}

/* Each kernel spans all C input channels. Only its own channel has
 * taps. Interleave nine positions per kernel, first in blocks of six
 * kernels and finally four. A literal ends each padded kernel. */
static unsigned encode(struct stream *s, unsigned core, const int16_t *w)
{
    unsigned n = 0, gap = 0;
    emit_value(s, PER_CORE, &n);
    for (unsigned base = 0; base < PER_CORE; base += BLOCK) {
        unsigned size = PER_CORE - base < BLOCK ? PER_CORE - base : BLOCK;
        for (unsigned group = 0; group < PAD; group += GROUP) {
            for (unsigned j = 0; j < size; j++) {
                unsigned channel = base * CORES + core * size + j;
                unsigned start = channel * K;
                int last = group + GROUP == PAD;
                if (!last && (group + GROUP <= start || group >= start + K)) {
                    gap += GROUP;
                    continue;
                }
                for (unsigned k = group; k < group + GROUP; ++k) {
                    int v = k >= start && k < start + K ? w[k] : 0;
                    if (!v && k + 1 < PAD) ++gap;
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

static int decode(struct stream *s, unsigned core, int16_t *w)
{
    unsigned count = 0, pos = 0;
    while (s->at < s->limit) {
        struct symbol *pair = cycle(s);
        if (!pair) continue;
        for (unsigned j = 0; j < 2; j++) {
            struct symbol v = pair[j];
            unsigned k = s->book->dict->lengths[v.rank];
            if (k == 0 || k == 8) {
                pos += s->book->dict->runs[k ? v.value + 2 : v.sign];
                if (pos > PAD * PER_CORE) return 0;
                continue;
            }
            int value = (int16_t)v.value;
            if (k != 7) {
                int high = (1 << (k - 1)) + (v.value >> 8);
                value = 256 * (v.sign ? -high : high - 1) + (v.value & 255);
            }
            if (!count++) {
                if (value != PER_CORE || pos) return 0;
                continue;
            }
            if (pos >= PAD * PER_CORE) {
                if (value || pos != PAD * PER_CORE) return 0;
                ++pos; /* Odd lane padding. */
                continue;
            }
            if (value) {
                unsigned base = pos / (BLOCK * PAD) * BLOCK, local = pos - base * PAD;
                unsigned size = PER_CORE - base < BLOCK ? PER_CORE - base : BLOCK;
                unsigned channel = base * CORES + core * size + local / GROUP % size;
                unsigned tap = local / (GROUP * size) * GROUP + local % GROUP;
                if (tap < channel * K || tap >= (channel + 1) * K) return 0;
                w[tap] = value;
            }
            ++pos;
        }
    }
    return count && s->at == s->limit && pos >= PAD * PER_CORE;
}

static int64_t correction(const int16_t *w)
{
    int sum = 0;
    for (unsigned j = 0; j < K; j++) sum += w[j];
    return 128 * sum;
}

int npu_depthwise_lower(const struct npu_depthwise *p, u32 d[48], uint8_t *coeff,
                        u32 capacity, u32 *bytes)
{
    struct book b;
    if (!p || !p->weights || !p->bias || !d || !coeff || !bytes || (uintptr_t)coeff % 4 ||
        capacity < LINE + TAIL || !codebook(&b, &p->dict)) return 0;
    if (capacity > SRAM) capacity = SRAM;
    memset(coeff, 0, LINE);
    coeff[0] = 1u << 4 | 1u << 1; /* Version one, INT16. */
    coeff[1] = b.count;
    for (unsigned i = 0; i < b.count; i++) coeff[2+i] = b.dict->runs[i] - 1;
    for (unsigned i = 0; i < 8; i++) coeff[20+i/2] |= b.dict->lengths[i] << (i%2 * 4);
    unsigned pos = LINE;
    for (unsigned i = 0; i < CORES; i++) {
        struct stream s = {.book=&b, .out=coeff+pos, .limit=(capacity-pos-TAIL)*8};
        u32 n = encode(&s, i, p->weights);
        u32 size = (n + 511) / 512 * LINE;
        if (!n || size > capacity - pos - TAIL) return 0;
        memcpy(coeff + 28 + i*4, &n, 4);
        memset(coeff + pos + (n+7)/8, 0, size - (n+7)/8);
        pos += size;
    }
    memset(coeff + pos, 0, BIASES);
    for (unsigned i = 0; i < C; i++) {
        int64_t v = p->bias[i] + correction(p->weights + i*K);
        memcpy(coeff + pos + 6*i, &v, 6);
    }
    pos += BIASES;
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
    if (!coeff || !weights || !bias || !out || bytes > SRAM || bytes < LINE + TAIL ||
        coeff[0] != 0x12 || (coeff[1] != 10 && coeff[1] != 18)) return 0;
    struct npu_depthwise p = {.input_fl=out->input_fl, .weights=weights, .bias=bias};
    for (unsigned i = 0; i < coeff[1]; i++) p.dict.runs[i] = 1u + coeff[2+i];
    for (unsigned i = 0; i < 8; i++) p.dict.lengths[i] = (coeff[20+i/2] >> (i%2 * 4)) & 15;
    struct book b;
    if (!codebook(&b, &p.dict)) return 0;
    memset(weights, 0, C*K*sizeof *weights);
    unsigned pos = LINE;
    for (unsigned i = 0; i < CORES; i++) {
        u32 n;
        memcpy(&n, coeff + 28 + i*4, 4);
        if (!n || n > (bytes - pos - TAIL) * 8) return 0;
        unsigned size = (n + 511) / 512 * LINE;
        struct stream s = {.book=&b, .in=coeff+pos, .limit=n};
        if (size > bytes - pos - TAIL || !decode(&s, i, weights)) return 0;
        pos += size;
    }
    if (bytes - pos != TAIL) return 0;
    for (unsigned i = 0; i < C; i++) {
        int64_t v = 0;
        memcpy(&v, coeff + pos + 6*i, 6);
        v -= (v >> 47) << 48;
        v -= correction(weights + K*i);
        if (v < INT32_MIN || v > INT32_MAX) return 0;
        bias[i] = v;
    }
    unsigned acc;
    if (!silu_decode((const void *)(coeff + pos + BIASES), &acc, &p.pre_fl, &p.output_fl) ||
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
