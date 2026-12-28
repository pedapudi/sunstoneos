/* A733 8-bit convolution. The NN field layout and two-lane Huffman pipeline
 * follow Mesa's MIT-licensed etnaviv_ml_nn.c and etnaviv_ml_nn_v8.c
 * (Tomeu Vizoso, Philipp Zabel, revision 45b86c99242b). The 9.2 scale,
 * stride and cache fields below refer to target 0x1000003b. */
#include "conv.h"

#include <float.h>
#include <string.h>

_Static_assert(sizeof(float) == 4 && FLT_RADIX == 2 && FLT_MANT_DIG == 24 && FLT_MAX_EXP == 128,
               "NN multipliers use binary32");

enum { CORES = 8, KERNEL = 3, TAPS = KERNEL * KERNEL, MAX_INPUTS = 4,
       MAX_CODES = 2 + TAPS * MAX_INPUTS, BLOCK = 64 };

/* One output kernel per NN core. Two bytes for the kernel count and up to
 * 36 weights each need at most five prefix bits and eight payload bits.
 * Two final pairs of three-bit prefixes drain the decoder. */
_Static_assert(MAX_CODES * 13 + 12 <= BLOCK * 8, "one coefficient block per core");

static int valid_tensors(const struct npu_conv *c)
{
    return c && c->inputs && c->inputs <= MAX_INPUTS && c->outputs && c->outputs <= CORES &&
           c->width >= KERNEL && c->width <= 16 && c->height >= KERNEL && c->height <= 16 &&
           __builtin_isfinite(c->input_scale) && c->input_scale > 0 &&
           __builtin_isfinite(c->output_scale) && c->output_scale > 0;
}

static uint32_t multiplier(const struct npu_conv *c)
{
    if (!valid_tensors(c) || !c->weights || !c->bias) return 0;
    /* The descriptor carries a seven-bit exponent and no sign bit. */
    /* A subnormal intermediate can lose significand bits even if dividing
     * by a tiny output scale would bring it back into the normal range. */
    float product = c->input_scale * c->weight_scale;
    if (!__builtin_isnormal(product)) return 0;
    float scale = product / c->output_scale;
    if (!__builtin_isnormal(scale) || scale <= 0 || scale >= 2) return 0;
    uint32_t bits;
    memcpy(&bits, &scale, sizeof bits);
    return bits;
}

/* The core subtracts 128 from each input code. Fold the difference from the
 * tensor zero point into the bias. Bound every partial sum for any UINT8 input. */
static int biases(const struct npu_conv *c, int32_t corrected[CORES])
{
    unsigned n = c->inputs * TAPS;
    for (unsigned o = 0; o < c->outputs; o++) {
        int64_t b = c->bias[o], low = b, high = b;
        for (unsigned k = 0; k < n; k++) {
            int w = c->weights[o * n + k] - c->weight_zero;
            b += (128 - c->input_zero) * w;
            low += ((w < 0 ? 255 : 0) - c->input_zero) * w;
            high += ((w < 0 ? 0 : 255) - c->input_zero) * w;
        }
        if (low < INT32_MIN || high > INT32_MAX) return 0;
        corrected[o] = (int32_t)b;
    }
    return 1;
}

struct symbol { unsigned length, value; };

/* A zero run of length one uses symbol length 0. The final zero, kernel
 * count high byte and odd-lane padding use literal bytes. Length 7 also
 * carries every value too large for a compact sign and magnitude. */
static struct symbol symbol(const struct npu_conv *c, unsigned o, unsigned i)
{
    if (!i) return (struct symbol){1, 0};  /* One kernel */
    unsigned n = c->inputs * TAPS;
    if (i == 1 || i >= 2 + n) return (struct symbol){7, 0};
    uint8_t byte = c->weights[o * n + i - 2] - c->weight_zero;
    unsigned mag = byte < 128 ? byte : 256u - byte;
    if (mag >= 64 || (!mag && i == n + 1)) return (struct symbol){7, byte};
    unsigned length = 0;
    for (unsigned m = mag; m; m >>= 1) length++;
    /* The bit length implies the leading 1. Bit zero carries the sign. */
    return (struct symbol){length, ((mag << 1) | (byte >> 7)) & ((1u << length) - 1)};
}

static void put_bits(uint8_t *data, unsigned *offset, unsigned value, unsigned count)
{
    for (unsigned i = 0; i < count; i++, (*offset)++)
        data[*offset / 8] |= ((value >> i) & 1) << (*offset % 8);
}

struct code { unsigned prefix, extra, value, bits; };

static unsigned payload_bits(unsigned length)
{
    return length == 7 ? 8 : length ? length : 1;
}

static struct code encode(struct symbol s, unsigned index)
{
    /* The two shortest codes carry bit zero in the prefix. Symbol 5
     * carries it in the extension. All fields go least significant bit first. */
    static const unsigned prefix[] = {0, 1, 7, 3, 6, 2, 2, 2};
    unsigned split = index < 2 || index == 5;
    unsigned head = prefix[index] | (index < 2 ? (s.value & 1) << 2 : 0);
    unsigned ext = index == 5 ? 1 | ((s.value & 1) << 1) : index == 6 ? 2 : 0;
    return (struct code){head, ext, s.value >> split, payload_bits(s.length) - split};
}

static unsigned stream(const struct npu_conv *c, unsigned o, const unsigned index[8], uint8_t *out)
{
    unsigned n = 2 + c->inputs * TAPS;
    struct code codes[MAX_CODES + 4];
    unsigned pad = n & 1;
    n += pad;
    for (unsigned i = 0; i < n; i++) {
        struct symbol s = symbol(c, o, i);
        codes[i] = encode(s, index[s.length]);
    }
    for (unsigned i = n; i < n + 4; i++) codes[i] = (struct code){.prefix = pad << 2};

    /* Each cycle supplies the next pair of prefixes, extensions for the
     * previous pair, then payloads for the pair two cycles back. */
    unsigned at = 0;
    for (unsigned i = 0; i < n + 4; i += 2) {
        for (unsigned j = i; j < i + 2; j++) put_bits(out, &at, codes[j].prefix, 3);
        if (i >= 2)
            for (unsigned j = i - 2; j < i; j++)
                if (codes[j].prefix == 2) put_bits(out, &at, codes[j].extra, 2);
        if (i >= 4)
            for (unsigned j = i - 4; j < i - 2; j++) put_bits(out, &at, codes[j].value, codes[j].bits);
    }
    return at;
}

static void word(uint8_t *dest, uint32_t value)
{
    for (unsigned i = 0; i < 4; i++) dest[i] = value >> (8 * i);
}

static void coefficients(const struct npu_conv *c, const int32_t bias[CORES], uint8_t *out)
{
    out[0] = 1 << 4;  /* Header version 1, byte coefficients */
    out[1] = 4;       /* Run-length table for single zeros */
    out[2] = 0;
    out[3] = 1;
    out[4] = 1;
    out[5] = 2;

    /* Assign common lengths to the short prefixes. Rank the reserved
     * length 8 between unused lengths and lengths that occur once. */
    unsigned count[9] = {[8] = 1}, order[9], index[8] = {0};
    unsigned n = 2 + c->inputs * TAPS;
    for (unsigned o = 0; o < c->outputs; o++)
        for (unsigned i = 0; i < n + (n & 1); i++) count[symbol(c, o, i).length] += 2;
    for (unsigned i = 0; i < 9; i++) order[i] = i;
    for (unsigned i = 0; i < 8; i++) {
        unsigned best = i;
        for (unsigned j = i + 1; j < 9; j++)
            if (count[order[j]] > count[order[best]]) best = j;
        unsigned v = order[best];
        order[best] = order[i];
        order[i] = v;
    }
    for (unsigned i = 0; i < 8; i++) {
        if (order[i] < 8) index[order[i]] = i;
        out[20 + i / 2] |= order[i] << (4 * (i & 1));
    }
    for (unsigned o = 0; o < c->outputs; o++) {
        unsigned bits = stream(c, o, index, out + BLOCK * (o + 1));
        word(out + 28 + 4 * o, bits);
        word(out + BLOCK * (c->outputs + 1) + 4 * o, (uint32_t)bias[o]);
    }
}

int npu_conv_lower(const struct npu_conv *c, struct npu_conv_code *code)
{
    uint32_t scale = multiplier(c);
    int32_t bias[CORES];
    if (!code || !scale || !biases(c, bias)) return 0;
    memset(code, 0, sizeof *code);
    coefficients(c, bias, code->coeff);
    code->coeff_bytes = BLOCK * (c->outputs + 2);

    unsigned x = c->width, y = c->height, u = x - 2, v = y - 2;
    unsigned in = x * y * c->inputs, out = u * v * c->outputs;
    uint32_t *d = code->descriptor;
    /* One tile and one kernel per core. The loader patches words 5 to 7.
     * Fixed mode bits in words 0 (bit 30), 18, 27 and 35 are shared by
     * the UINT8 convolution graphs. Their individual effects are unknown. */
    d[0] = (7u << 29) | (1u << 20) | (c->inputs << 6) | (KERNEL << 2) | 2u;
    d[1] = (y << 19) | (x << 6);
    d[2] = ((scale >> 23) << 27) | ((scale & 1) << 26);
    d[3] = (v << 19) | (u << 6) | (1u << 3);
    d[4] = (v << 25) | (u << 18) | (1u << 14) | c->outputs;
    d[8] = (u * v << 16) | (KERNEL << 12) | 5u; /* Full image and kernel caches */

    /* SRAM offsets for this profile. Keep the first 96 KiB reserved,
     * allocate the image in 256-byte bursts, then the 2560-byte kernel cache. */
    d[13] = 96 * 1024;
    d[14] = d[13] + ((in + 255u) & ~255u);
    d[11] = d[14];
    d[12] = d[11] + 2560;
    code->sram_bytes = d[12];

    d[15] = (scale & (3u << 28)) | (((scale >> 1) & 63) << 22) | ((unsigned)c->input_zero << 2);
    d[16] = (x * y << 16) | x;
    d[17] = ((scale >> 7) << 24) | u;
    d[18] = 1u << 28;
    /* Disabled rings. In the UINT8 fixtures, bits 26 and 27 track complete
     * cache lines in the input and output tensors respectively. */
    const uint32_t disabled = (1u << 26) - 1;
    d[19] = disabled | ((in % 64 == 0) << 26) | ((out % 64 == 0) << 27);
    d[21] = disabled;
    d[22] = (((scale >> 15) & 255) << 18) | ((unsigned)c->output_zero << 8) | c->weight_zero;
    d[27] = 0x15000;
    d[29] = 0x7f800000; /* Unbounded clamp */
    d[30] = 0xff800000;
    d[35] = disabled | (1u << 26);
    return 1;
}

/* Multiply by the 24-bit significand and round once, nearest with ties to
 * even. The signed product fits in 55 magnitude bits. */
static int64_t rescale(int64_t acc, uint32_t scale)
{
    unsigned shift = 127 + 23 - (scale >> 23);
    if (shift > 55) return 0;
    uint64_t p = (uint64_t)(acc < 0 ? -acc : acc) * ((scale & 0x7fffff) | 0x800000);
    uint64_t q = p >> shift;
    uint64_t half = UINT64_C(1) << (shift - 1);
    uint64_t rem = p & (2 * half - 1);
    if (rem > half || (rem == half && (q & 1))) q++;
    return acc < 0 ? -(int64_t)q : (int64_t)q;
}

int npu_conv_run(const struct npu_conv *c, const uint8_t *input, uint8_t *output)
{
    uint32_t scale = multiplier(c);
    int32_t bias[CORES];
    if (!input || !output || !scale || !biases(c, bias)) return 0;
    unsigned width = c->width, height = c->height;
    for (unsigned o = 0; o < c->outputs; o++) {
        for (unsigned y = 0; y < height - 2; y++) {
            for (unsigned x = 0; x < width - 2; x++) {
                int64_t acc = bias[o];
                const uint8_t *w = c->weights + o * c->inputs * TAPS;
                for (unsigned i = 0; i < c->inputs; i++) {
                    const uint8_t *p = input + (i * height + y) * width + x;
                    for (unsigned r = 0; r < KERNEL; r++)
                        for (unsigned s = 0; s < KERNEL; s++)
                            acc += (p[r * width + s] - 128) * (*w++ - c->weight_zero);
                }
                int64_t value = rescale(acc, scale) + c->output_zero;
                *output++ = value < 0 ? 0 : value > 255 ? 255 : (uint8_t)value;
            }
        }
    }
    return 1;
}

static uint32_t read_word(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static unsigned get_bits(const uint8_t *p, unsigned *offset, unsigned count)
{
    unsigned value = 0;
    for (unsigned i = 0; i < count; i++, (*offset)++)
        value |= ((p[*offset / 8] >> (*offset % 8)) & 1u) << i;
    return value;
}

/* The number of pairs comes from the input depth. Even a malformed stream
 * can consume at most MAX_CODES * 13 + 12 bits in its 64-byte block. */
static int decode_stream(const uint8_t *coeff, unsigned o, unsigned taps, uint8_t data[MAX_CODES])
{
    const uint8_t *p = coeff + (o + 1) * BLOCK;
    uint32_t map = read_word(coeff + 20);
    unsigned n = 2 + taps + (taps & 1), at = 0;
    unsigned prefix[MAX_CODES + 4];
    for (unsigned i = 0; i < n + 4; i += 2) {
        for (unsigned j = i; j < i + 2; j++) prefix[j] = get_bits(p, &at, 3);
        if (i >= 2 && i <= n)
            for (unsigned j = i - 2; j < i; j++)
                if (prefix[j] == 2) prefix[j] |= get_bits(p, &at, 2) << 3;
        if (i < 4) continue;
        for (unsigned j = i - 4; j < i - 2; j++) {
            static const unsigned base[8] = {0, 1, 7, 3, 0, 1, 4, 2};
            unsigned h = prefix[j], index = base[h & 7];
            if ((h & 7) == 2 && (h >> 3)) index = (h & 8) ? 5 : 6;
            unsigned length = (map >> (4 * index)) & 15;
            if (length > 7) return 0;
            unsigned split = index < 2 || index == 5;
            unsigned v = get_bits(p, &at, payload_bits(length) - split);
            if (split) v = (v << 1) | (h >> (index == 5 ? 4 : 2));
            if (length && length < 7) {
                int mag = (1 << (length - 1)) | (v >> 1);
                data[j] = (uint8_t)((v & 1) ? -mag : mag);
            } else data[j] = (uint8_t)v;
        }
    }
    return at == read_word(coeff + 28 + 4 * o);
}

int npu_conv_decode(const uint32_t d[48], const uint8_t *coeff, uint32_t coeff_bytes,
                    struct npu_conv *c, uint8_t weights[288], int32_t bias[8])
{
    if (!valid_tensors(c) || !d || !coeff || !weights || !bias ||
        coeff_bytes != (c->outputs + 2) * BLOCK) return 0;
    struct npu_conv result = *c;
    result.weights = weights;
    result.bias = bias;
    result.weight_zero = (uint8_t)d[22];
    result.input_scale = result.output_scale = 1;
    uint32_t scale = (d[15] & (3u << 28)) | ((d[2] >> 27) << 23) |
                     (((d[22] >> 18) & 255) << 15) | ((d[17] >> 24) << 7) |
                     (((d[15] >> 22) & 63) << 1) | ((d[2] >> 26) & 1);
    memcpy(&result.weight_scale, &scale, sizeof scale);

    unsigned taps = TAPS * c->inputs;
    for (unsigned o = 0; o < c->outputs; o++) {
        uint8_t data[MAX_CODES];
        if (!decode_stream(coeff, o, taps, data)) return 0;
        uint32_t stored = read_word(coeff + BLOCK * (c->outputs + 1) + 4 * o);
        int64_t b = (int64_t)stored - ((int64_t)(stored >> 31) << 32);
        for (unsigned k = 0; k < taps; k++) {
            uint8_t weight = data[2 + k] + result.weight_zero;
            weights[o * taps + k] = weight;
            b -= (128 - c->input_zero) * (weight - result.weight_zero);
        }
        if (b < INT32_MIN || b > INT32_MAX) return 0;
        bias[o] = (int32_t)b;
    }
    /* Match the complete descriptor and coefficient stream, including the
     * tensor geometry, zero points, mode bits, run table and padding. */
    struct npu_conv_code code;
    if (!npu_conv_lower(&result, &code) || memcmp(code.descriptor, d, sizeof code.descriptor) ||
        memcmp(code.coeff, coeff, coeff_bytes)) return 0;
    *c = result;
    return 1;
}
