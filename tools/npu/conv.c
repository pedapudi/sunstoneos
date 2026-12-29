/* A733 8-bit convolution. The NN field layout and two-lane Huffman pipeline
 * follow Mesa's MIT-licensed etnaviv_ml_nn.c and etnaviv_ml_nn_v8.c
 * (Tomeu Vizoso, Philipp Zabel, revision 45b86c99242b). The 9.2 scale,
 * stride and cache fields below refer to target 0x1000003b. */
#include "conv.h"
#include "coeff.h"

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
           c->width >= KERNEL && c->width < 8192 && c->height >= KERNEL && c->height < 8192 &&
           c->width * c->height * c->inputs <= 512 * 1024 - 96 * 1024 - 2560 &&
           __builtin_isfinite(c->input_scale) && c->input_scale > 0 &&
           __builtin_isfinite(c->output_scale) && c->output_scale > 0;
}

/* Offset signed tensor codes by 128 to share the UINT8 arithmetic. */
static int tensor_code(const struct npu_conv *c, uint8_t byte)
{
    return c->channel_scale ? byte ^ 128 : byte;
}

static int weight(const struct npu_conv *c, uint8_t byte)
{
    return c->channel_scale ? (byte ^ 128) - 128 : byte - c->weight_zero;
}

static uint32_t multiplier(const struct npu_conv *c, unsigned o)
{
    float scale;
    if (c->channel_scale) {
        /* Per-channel scaling rounds once after the division. */
        double m = (double)c->input_scale * c->channel_scale[o] / c->output_scale;
        if (!(m > 0 && m < 2)) return 0;
        scale = (float)m;
    } else {
        /* A subnormal intermediate can lose significand bits even if
         * division brings the multiplier back into the normal range. */
        float product = c->input_scale * c->weight_scale;
        if (!__builtin_isnormal(product)) return 0;
        scale = product / c->output_scale;
    }
    /* The descriptor carries a seven-bit exponent and no sign bit. */
    if (!__builtin_isnormal(scale) || scale <= 0 || scale >= 2) return 0;
    uint32_t bits;
    memcpy(&bits, &scale, sizeof bits);
    return bits;
}

/* The core subtracts 128 from unsigned inputs and zero from signed inputs.
 * Fold the difference from the tensor zero point into the bias. */
static int parameters(const struct npu_conv *c, int32_t corrected[CORES], uint32_t scale[CORES])
{
    if (!valid_tensors(c) || !c->weights || !c->bias ||
        (c->channel_scale && (c->weight_zero || c->weight_scale != 0))) return 0;
    int zero = tensor_code(c, c->input_zero);
    unsigned n = c->inputs * TAPS;
    for (unsigned o = 0; o < c->outputs; o++) {
        scale[o] = multiplier(c, o);
        if (!scale[o]) return 0;
        int64_t b = c->bias[o], low = b, high = b;
        for (unsigned k = 0; k < n; k++) {
            int w = weight(c, c->weights[o * n + k]);
            b += (128 - zero) * w;
            low += ((w < 0 ? 255 : 0) - zero) * w;
            high += ((w < 0 ? 0 : 255) - zero) * w;
        }
        if (low < INT32_MIN || high > INT32_MAX) return 0;
        corrected[o] = (int32_t)b;
    }
    return 1;
}

struct symbol { unsigned length, value; };

unsigned npu_coeff_length(uint8_t value)
{
    unsigned bits = 0;
    for (unsigned m = value < 128 ? value : 255u - value; m; m >>= 1) bits++;
    return bits;
}

/* A zero run of length one uses symbol length 0. The final zero, kernel
 * count high byte and odd-lane padding use literal bytes. Length 7 also
 * carries every value too large for a compact sign and magnitude. */
static struct symbol symbol(uint8_t byte, unsigned i, unsigned n, int runs)
{
    unsigned mag = byte < 128 ? byte : (runs ? 256u : 255u) - byte;
    if (runs && (mag >= 64 || (!mag && (i == 1 || i + 1 >= n))))
        return (struct symbol){7, byte};
    unsigned length = npu_coeff_length(mag);
    /* Length zero is 0 or −1 without runs. Both need only a sign. */
    return (struct symbol){length, ((mag << 1) | (byte >> 7)) & ((1u << (length ? length : 1)) - 1)};
}

static void put_bits(uint8_t *data, unsigned *offset, unsigned value, unsigned count)
{
    for (unsigned i = 0; i < count; i++, (*offset)++)
        data[*offset / 8] |= ((value >> i) & 1) << (*offset % 8);
}

struct code { unsigned prefix, extra, value, bits; };

static unsigned payload_bits(unsigned length, int runs)
{
    return runs && length == 7 ? 8 : length ? length : 1;
}

static struct code encode(struct symbol s, unsigned index, int runs)
{
    /* The two shortest codes carry bit zero in the prefix. Symbol 5
     * carries it in the extension. All fields go least significant bit first. */
    static const unsigned prefix[] = {0, 1, 7, 3, 6, 2, 2, 2};
    unsigned split = index < 2 || index == 5;
    unsigned head = prefix[index] | (index < 2 ? (s.value & 1) << 2 : 0);
    unsigned ext = index == 5 ? 1 | ((s.value & 1) << 1) : index == 6 ? 2 : 0;
    return (struct code){head, ext, s.value >> split, payload_bits(s.length, runs) - split};
}

unsigned npu_coeff_encode(const uint8_t *data, unsigned n, const unsigned index[8],
                          int runs, const struct npu_coeff_groups *groups, uint8_t *out, unsigned capacity)
{
    uint8_t taps[NPU_COEFF_GROUP];
    /* Each cycle supplies the next pair of prefixes, extensions for the
     * previous pair, then payloads for the pair two cycles back. */
    struct code codes[6];
    unsigned at = 0, pad = n & 1;
    for (unsigned i = 0; i < n + pad + 4; i += 2) {
        /* At most six prefix, four extension and sixteen payload bits. */
        if (at + 26 > capacity * 8) return 0;
        for (unsigned j = i; j < i + 2; j++) {
            struct code c = {.prefix = pad << 2};
            if (j < n + pad) {
                uint8_t byte;
                if (groups && j >= 2) {
                    unsigned k = (j - 2) % NPU_COEFF_GROUP;
                    if (!k) groups->transfer(groups->context, taps);
                    byte = taps[k];
                } else byte = j < n ? data[j] : 0;
                struct symbol s = symbol(byte, j, n, runs);
                c = encode(s, index[s.length], runs);
            }
            codes[j % 6] = c;
            put_bits(out, &at, c.prefix, 3);
        }
        if (i >= 2)
            for (unsigned j = i - 2; j < i; j++) {
                struct code c = codes[j % 6];
                if (c.prefix == 2) put_bits(out, &at, c.extra, 2);
            }
        if (i >= 4)
            for (unsigned j = i - 4; j < i - 2; j++) {
                struct code c = codes[j % 6];
                put_bits(out, &at, c.value, c.bits);
            }
    }
    return at;
}

static void word(uint8_t *dest, uint32_t value)
{
    for (unsigned i = 0; i < 4; i++) dest[i] = value >> (8 * i);
}

/* Only a run table needs a reserved symbol. Rank it between unused
 * lengths and those occurring once. */
void npu_coeff_map(unsigned count[9], unsigned index[8], int runs, uint8_t *out)
{
    unsigned order[9];
    count[8] = runs;
    for (unsigned i = 0; i < 8; i++) count[i] *= 2;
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
}

static void coefficients(const struct npu_conv *c, const int32_t bias[CORES],
                         const uint32_t scale[CORES], uint8_t *out)
{
    out[0] = 1 << 4;  /* Header version 1, byte coefficients */
    /* A run table costs a payload bit on large coefficients. Omit
     * it entirely for dense kernels with no zero weights. */
    int runs = memchr(c->weights, c->weight_zero, c->outputs * c->inputs * TAPS) != NULL;
    if (runs) {
        out[1] = 4;
        out[3] = 1;
        out[4] = 1;
        out[5] = 2;
    }

    unsigned count[9] = {0}, index[8] = {0};
    unsigned n = 2 + c->inputs * TAPS;
    uint8_t data[CORES][MAX_CODES] = {0};
    for (unsigned o = 0; o < c->outputs; o++) {
        data[o][0] = 1;
        for (unsigned i = 2; i < n; i++) data[o][i] = c->weights[o * (n - 2) + i - 2] - c->weight_zero;
        /* A run table encodes an odd lane's padding as a literal. */
        for (unsigned i = 0; i < n + (runs && (n & 1)); i++)
            count[symbol(data[o][i], i, n, runs).length]++;
    }
    npu_coeff_map(count, index, runs, out);
    for (unsigned o = 0; o < c->outputs; o++) {
        unsigned bits = npu_coeff_encode(data[o], n, index, runs, NULL, out + BLOCK * (o + 1), BLOCK);
        word(out + 28 + 4 * o, bits);
        uint8_t *p = out + BLOCK * (c->outputs + 1) + (c->channel_scale ? 8 : 4) * o;
        word(p, (uint32_t)bias[o]);
        if (c->channel_scale) word(p + 4, scale[o]);
    }
}

/* The A733 SDK uses 32 by 16 pre-pooling tiles for a 32-wide
 * stride-two 3x3 layer. Keep that footprint for larger images. */
uint32_t npu_conv_tile(unsigned width, unsigned height)
{
    unsigned x = width < 32 ? width : 32, y = height < 16 ? height : 16;
    return y << 25 | x << 18;
}

int npu_conv_lower(const struct npu_conv *c, struct npu_conv_code *code)
{
    uint32_t scales[CORES];
    int32_t bias[CORES];
    if (!code || !parameters(c, bias, scales)) return 0;
    memset(code, 0, sizeof *code);
    coefficients(c, bias, scales, code->coeff);
    uint32_t scale = scales[0];
    code->coeff_bytes = BLOCK * (c->outputs + 2);

    unsigned x = c->width, y = c->height, u = x - 2, v = y - 2;
    unsigned in = x * y * c->inputs, out = u * v * c->outputs;
    uint32_t *d = code->descriptor;
    /* One kernel per core. The loader patches words 5 to 7.
     * The descriptor uses the first output multiplier in both modes.
     * INT8 sets three type fields and enables per-channel parameters. */
    d[0] = (7u << 29) | (1u << 20) | (c->inputs << 6) | (KERNEL << 2) | 2u;
    d[1] = (y << 19) | (x << 6) | (c->channel_scale ? 0x2a : 0);
    d[2] = ((scale >> 23) << 27) | ((scale & 1) << 26);
    d[3] = (v << 19) | (u << 6) | (1u << 3);
    d[4] = npu_conv_tile(u, v) | (1u << 14) | c->outputs;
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
    d[18] = (1u << 28) | (c->channel_scale ? 1u << 26 : 0);
    /* Disabled rings. In the 8-bit fixtures, bits 26 and 27 track complete
     * cache lines in the input and output tensors respectively. */
    const uint32_t disabled = (1u << 26) - 1;
    d[19] = disabled | ((in % 64 == 0) << 26) | ((out % 64 == 0) << 27);
    d[21] = disabled;
    d[22] = (((scale >> 15) & 255) << 18) | (tensor_code(c, c->output_zero) << 8) | c->weight_zero;
    d[26] = (x * y >> 16) | ((u * v) & 0xffff0000);
    d[27] = 0x15000;
    d[29] = 0x7f800000; /* Unbounded clamp */
    d[30] = 0xff800000;
    d[35] = disabled | (1u << 26);
    return 1;
}

/* Multiply by the 24-bit significand and round once, nearest with ties to
 * even. A linear accumulator is bounded by 2032 * 2^22 + 2^31 in magnitude.
 * Its 34 magnitude bits give a product of at most 58 bits. */
int64_t npu_rescale(int64_t acc, uint32_t scale)
{
    unsigned shift = 127 + 23 - (scale >> 23);
    if (shift >= 64) return 0;
    uint64_t p = (uint64_t)(acc < 0 ? -acc : acc) * ((scale & 0x7fffff) | 0x800000);
    uint64_t q = p >> shift;
    uint64_t half = UINT64_C(1) << (shift - 1);
    uint64_t rem = p & (2 * half - 1);
    if (rem > half || (rem == half && (q & 1))) q++;
    return acc < 0 ? -(int64_t)q : (int64_t)q;
}

static int evaluate(const struct npu_conv *c, const uint8_t *input, uint8_t *output, unsigned pad)
{
    uint32_t scales[CORES];
    int32_t bias[CORES];
    if (!input || !output || !parameters(c, bias, scales)) return 0;
    unsigned width = c->width, height = c->height;
    unsigned stride = 1 + pad;
    for (unsigned o = 0; o < c->outputs; o++) {
        for (unsigned y = 0; y < height + 2*pad - 2; y += stride) {
            for (unsigned x = 0; x < width + 2*pad - 2; x += stride) {
                int64_t acc = bias[o];
                const uint8_t *w = c->weights + o * c->inputs * TAPS;
                for (unsigned i = 0; i < c->inputs; i++) {
                    const uint8_t *p = input + i * height * width;
                    for (unsigned r = 0; r < KERNEL; r++)
                        for (unsigned s = 0; s < KERNEL; s++) {
                            unsigned u = x + s - pad, v = y + r - pad;
                            uint8_t a = u < width && v < height ? p[v * width + u] : c->input_zero;
                            acc += (tensor_code(c, a) - 128) * weight(c, *w++);
                        }
                }
                int64_t value = npu_rescale(acc, scales[o]) + tensor_code(c, c->output_zero);
                *output++ = tensor_code(c, value < 0 ? 0 : value > 255 ? 255 : (uint8_t)value);
            }
        }
    }
    return 1;
}

int npu_conv_run(const struct npu_conv *c, const uint8_t *input, uint8_t *output)
{
    return evaluate(c, input, output, 0);
}

int npu_conv_subsample(const struct npu_conv *c, const uint8_t *input, uint8_t *output)
{
    return evaluate(c, input, output, 1);
}

static uint32_t read_word(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static unsigned get_bits(const uint8_t *p, unsigned *offset, unsigned bits, unsigned count)
{
    unsigned value = 0;
    if (*offset + count > bits) {
        *offset = bits + 1;
        return 0;
    }
    for (unsigned i = 0; i < count; i++, (*offset)++)
        value |= ((p[*offset / 8] >> (*offset % 8)) & 1u) << i;
    return value;
}

int npu_coeff_decode(const uint8_t *p, unsigned bits, const uint8_t header[64],
                     const struct npu_coeff_groups *groups, uint8_t *data, unsigned n)
{
    if (n < 2 || bits > UINT32_MAX - 32 || (groups && (n - 2) % NPU_COEFF_GROUP)) return 0;
    uint32_t map = read_word(header + 20);
    unsigned runs = header[1], pos = 0;
    /* Class 0 selects the first two zero runs. Class 8 indexes the
     * remaining entries. Each table byte stores the run length minus one. */
    unsigned extra = runs == 4 ? 1 : runs == 6 ? 2 : runs == 10 ? 3 : runs == 18 ? 4 : 0;
    if (runs && !extra) return 0;
    uint8_t taps[NPU_COEFF_GROUP];
    unsigned prefix[6], at = 0;
    for (unsigned i = 0; at < bits; i += 2) {
        for (unsigned j = i; j < i + 2; j++) prefix[j % 6] = get_bits(p, &at, bits, 3);
        if (i >= 2)
            for (unsigned j = i - 2; j < i; j++)
                if (prefix[j % 6] == 2) prefix[j % 6] |= get_bits(p, &at, bits, 2) << 3;
        if (i < 4) continue;
        for (unsigned j = i - 4; j < i - 2; j++) {
            static const unsigned base[8] = {0, 1, 7, 3, 0, 1, 4, 2};
            unsigned h = prefix[j % 6], index = base[h & 7];
            if ((h & 7) == 2 && (h >> 3)) index = (h & 8) ? 5 : 6;
            unsigned length = (map >> (4 * index)) & 15;
            if (length > (runs ? 8u : 7u)) return 0;
            unsigned split = index < 2 || index == 5;
            unsigned width = length == 8 ? extra : payload_bits(length, runs);
            unsigned v = get_bits(p, &at, bits, width - split);
            if (at > bits) return 0;
            if (split) v = (v << 1) | (h >> (index == 5 ? 4 : 2));
            uint8_t byte;
            unsigned count = 1;
            if (runs && (length == 0 || length == 8)) {
                count = 1u + header[2 + (length ? 2 : 0) + v];
                byte = 0;
            } else if (length && (!runs || length < 7)) {
                int mag = (1 << (length - 1)) | (v >> 1);
                byte = (uint8_t)((v & 1) ? -mag - !runs : mag);
            } else byte = (uint8_t)(runs ? v : -v);
            if (pos == n) return (j & 1) && !byte && count == 1 && at == bits;
            if (count > n - pos) return 0;
            for (; count; --count, ++pos) {
                if (groups && pos >= 2) {
                    unsigned k = (pos - 2) % NPU_COEFF_GROUP;
                    taps[k] = byte;
                    if (k + 1 == NPU_COEFF_GROUP) groups->transfer(groups->context, taps);
                } else data[pos] = byte;
            }
        }
    }
    return pos == n && at == bits;
}

int npu_conv_unpack(const uint32_t d[48], const uint8_t *coeff, uint32_t coeff_bytes,
                    struct npu_conv *c, uint8_t weights[288], int32_t bias[8],
                    float channel_scale[8])
{
    if (!valid_tensors(c) || !d || !coeff || !weights || !bias ||
        coeff_bytes != (c->outputs + 2) * BLOCK) return 0;
    struct npu_conv result = *c;
    result.weights = weights;
    result.bias = bias;
    result.channel_scale = channel_scale;
    result.weight_zero = (uint8_t)d[22];
    result.input_scale = result.output_scale = 1;
    uint32_t scale = npu_coeff_multiplier(d);
    if (channel_scale) result.weight_scale = 0;
    else memcpy(&result.weight_scale, &scale, sizeof scale);

    unsigned taps = TAPS * c->inputs;
    for (unsigned o = 0; o < c->outputs; o++) {
        uint8_t data[MAX_CODES];
        unsigned bits = read_word(coeff + 28 + 4 * o);
        if (bits > BLOCK * 8 || !npu_coeff_decode(coeff + (o + 1) * BLOCK, bits,
            coeff, NULL, data, 2 + taps)) return 0;
        const uint8_t *p = coeff + BLOCK * (c->outputs + 1) + (channel_scale ? 8 : 4) * o;
        uint32_t stored = read_word(p);
        if (channel_scale) {
            scale = read_word(p + 4);
            memcpy(channel_scale + o, &scale, sizeof scale);
        }
        int64_t b = (int64_t)stored - ((int64_t)(stored >> 31) << 32);
        for (unsigned k = 0; k < taps; k++) {
            /* Coefficients store (code - zero) modulo 256. The descriptor's
             * zero point recovers the full UINT8 code before signed widening. */
            uint8_t byte = data[2 + k] + result.weight_zero;
            weights[o * taps + k] = byte;
            b -= (128 - tensor_code(&result, c->input_zero)) * weight(&result, byte);
        }
        if (b < INT32_MIN || b > INT32_MAX) return 0;
        bias[o] = (int32_t)b;
    }
    *c = result;
    return 1;
}

int npu_conv_decode(const uint32_t d[48], const uint8_t *coeff, uint32_t coeff_bytes,
                    struct npu_conv *c, uint8_t weights[288], int32_t bias[8],
                    float channel_scale[8])
{
    if (!c) return 0;
    struct npu_conv result = *c;
    if (!npu_conv_unpack(d, coeff, coeff_bytes, &result, weights, bias, channel_scale)) return 0;
    /* Match the complete descriptor and coefficient stream, including the
     * tensor geometry, zero points, mode bits, run table and padding. */
    struct npu_conv_code code;
    if (!npu_conv_lower(&result, &code) || memcmp(code.descriptor, d, sizeof code.descriptor) ||
        memcmp(code.coeff, coeff, coeff_bytes)) return 0;
    *c = result;
    return 1;
}
