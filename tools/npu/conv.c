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

enum { CORES = 8, BLOCK = 64, CACHE = 512 * 1024, BASE = 96 * 1024 };

static unsigned kernel(const struct npu_conv *c) { return c->kernel ? c->kernel : 3; }
static unsigned stride(const struct npu_conv *c) { return c->stride ? c->stride : 1; }
static unsigned planes(const struct npu_conv *c) { return c->groups > 1 ? 1 : c->inputs; }
static unsigned taps(const struct npu_conv *c) { return planes(c) * kernel(c) * kernel(c); }

unsigned npu_conv_extent(const struct npu_conv *c, unsigned input)
{
    unsigned total = input + 2 * c->pad;
    return total < kernel(c) ? 0 : 1 + (total - kernel(c)) / stride(c);
}

static int valid_tensors(const struct npu_conv *c)
{
    if (!c || !c->inputs || c->inputs >= 16384 || !c->outputs || c->outputs > NPU_CONV_OUTPUTS ||
        !c->width || c->width >= 8192 || !c->height || c->height >= 8192 ||
        kernel(c) > 7 || !(kernel(c) & 1) || c->pad > kernel(c)/2 || stride(c) > 2 ||
        (c->groups > 1 && (c->groups != c->inputs || c->outputs != c->inputs || c->channel_scale)) ||
        taps(c) > NPU_CONV_WEIGHTS / c->outputs ||
        c->width * c->height > (CACHE - BASE - 2560) / c->inputs) return 0;
    unsigned x = npu_conv_extent(c, c->width), y = npu_conv_extent(c, c->height);
    return x && y && x * stride(c) < 8192 && y * stride(c) < 8192 &&
           x * y <= UINT32_MAX / c->outputs &&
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

static int valid_parameters(const struct npu_conv *c)
{
    return valid_tensors(c) && c->weights && c->bias &&
           (!c->channel_scale || (!c->weight_zero && c->weight_scale == 0));
}

/* The core subtracts 128 from unsigned inputs and zero from signed inputs.
 * Fold the difference from the tensor zero point into the bias. */
static int parameters(const struct npu_conv *c, unsigned o, int32_t *corrected, uint32_t *scale)
{
    *scale = multiplier(c, o);
    if (!*scale) return 0;
    int zero = tensor_code(c, c->input_zero);
    unsigned n = taps(c);
    int64_t b = c->bias[o], low = b, high = b;
    for (unsigned k = 0; k < n; k++) {
        int w = weight(c, c->weights[o * n + k]);
        b += (128 - zero) * w;
        low += ((w < 0 ? 255 : 0) - zero) * w;
        high += ((w < 0 ? 0 : 255) - zero) * w;
    }
    if (low < INT32_MIN || high > INT32_MAX) return 0;
    *corrected = (int32_t)b;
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
static struct symbol symbol(uint8_t byte, int literal_zero, int runs)
{
    unsigned mag = byte < 128 ? byte : (runs ? 256u : 255u) - byte;
    if (runs && (mag >= 64 || (!mag && literal_zero)))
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
                if (groups && j >= 2 && j < n) {
                    unsigned k = (j - 2) % NPU_COEFF_GROUP;
                    if (!k) groups->transfer(groups->context, taps);
                    byte = taps[k];
                } else byte = j < n ? data[j] : 0;
                struct symbol s = symbol(byte, j == 1 || j + 1 >= n, runs);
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

static unsigned aligned(unsigned n) { return (n + BLOCK - 1) & ~(BLOCK - 1); }

/* Pointwise filters have no halo. Use up to 64 adjacent pixels per
 * accumulator row, interleaving two or four short rows as in Etnaviv v8.
 * A budget of 32 rows preserves the proven 2048 accumulators per core.
 * Reserve at least two rows per filter and balance the last two groups. */
static int pointwise(const struct npu_conv *c)
{
    return kernel(c) == 1 && stride(c) == 1 && c->groups <= 1 && !c->channel_scale;
}

static unsigned kernels(const struct npu_conv *c)
{
    unsigned n = assigned(c->outputs, 0);
    if (!pointwise(c)) return n < 4 ? n : 4;
    unsigned groups = (n + 15) / 16;
    return (n + groups - 1) / groups;
}

static struct kernel_stream kernel_stream(const struct npu_conv *c, unsigned core)
{
    return (struct kernel_stream){core, taps(c), c->outputs, kernels(c),
                                  .src=(const int8_t *)c->weights, .zero=c->weight_zero,
                                  .depthwise=c->groups > 1};
}

static unsigned coefficients(const struct npu_conv *c, uint32_t *first_scale,
                             uint8_t *out, unsigned capacity)
{
    unsigned step = c->channel_scale ? 8 : 4, params = aligned(step * c->outputs);
    unsigned n = taps(c), cores = c->outputs < CORES ? c->outputs : CORES;
    if (capacity < BLOCK + params) return 0;
    /* Two count bytes, up to one odd lane, at most thirteen bits per
     * symbol and twelve bits to drain the decoder. */
    unsigned symbols = 3 + assigned(c->outputs, 0) * padded(n);
    unsigned limit = BLOCK + params + cores * aligned((symbols*13 + 12 + 7)/8);
    if (capacity > limit) capacity = limit;
    memset(out, 0, capacity);
    out[0] = 1 << 4;
    int runs = (c->groups > 1 && n == 1) || memchr(c->weights, c->weight_zero, c->outputs * n) != NULL;
    if (runs) {
        out[1] = 4;
        out[3] = out[4] = 1;
        out[5] = 2;
    }

    unsigned count[9] = {0}, index[8] = {0};
    /* Count symbols in stream order. A zero at the end of a core's
     * final group is a literal, even if it came from kernel padding. */
    for (unsigned i = 0; i < cores; ++i) {
        unsigned num = assigned(c->outputs, i);
        count[symbol(num, 0, runs).length]++;
        count[symbol(num >> 8, 1, runs).length]++;
        unsigned length = num * padded(n);
        struct kernel_stream stream = kernel_stream(c, i);
        for (unsigned j = 0; j < length; j += NPU_COEFF_GROUP) {
            uint8_t group[NPU_COEFF_GROUP];
            interleave(&stream, group);
            for (unsigned k = 0; k < NPU_COEFF_GROUP; ++k)
                count[symbol(group[k], j + k + 1 == length, runs).length]++;
        }
        if (runs && (length & 1)) count[7]++;
    }
    npu_coeff_map(count, index, runs, out);
    unsigned pos = BLOCK;
    for (unsigned i = 0; i < cores; ++i) {
        unsigned num = assigned(c->outputs, i);
        uint8_t data[2] = {num, num >> 8};
        struct kernel_stream s = kernel_stream(c, i);
        const struct npu_coeff_groups groups = {interleave, &s};
        unsigned bits = npu_coeff_encode(data, 2 + num*padded(n), index, runs, &groups,
                                         out + pos, capacity - pos);
        unsigned size = aligned((bits + 7) / 8);
        if (!bits || size > capacity - pos) return 0;
        word(out + 28 + 4*i, bits);
        pos += size;
    }
    if (params > capacity - pos) return 0;
    for (unsigned o = 0; o < c->outputs; ++o) {
        uint8_t *p = out + pos + step*o;
        int32_t bias;
        uint32_t scale;
        if (!parameters(c, o, &bias, &scale)) return 0;
        if (!o) *first_scale = scale;
        word(p, (uint32_t)bias);
        if (c->channel_scale) word(p + 4, scale);
    }
    return pos + params;
}

/* The A733 SDK uses 32 by 16 pre-pooling tiles for a 32-wide
 * stride-two 3x3 layer. Keep that footprint for larger images. */
static uint32_t npu_conv_tile(const struct npu_conv *c, unsigned width, unsigned height)
{
    unsigned x = width < 32 ? width : 32, y = height < 16 ? height : 16;
    if (pointwise(c)) {
        unsigned rows = width <= 16 ? 4 : width <= 32 ? 2 : 1;
        x = width < 64 ? width : 64;
        y = (32 / kernels(c)) * rows;
        if (y > 127) y = 127; /* Seven-bit tile height. */
        if (y > height) y = height;
    }
    return y << 25 | x << 18;
}

uint32_t npu_conv_lower(const struct npu_conv *c, uint32_t d[48], uint8_t *coeff,
                        uint32_t capacity, uint32_t *sram)
{
    if (!d || !coeff || !sram || !valid_parameters(c)) return 0;
    uint32_t scale = 0;
    unsigned bytes = coefficients(c, &scale, coeff, capacity);
    if (!bytes) return 0;
    unsigned x = c->width, y = c->height, u = npu_conv_extent(c, x), v = npu_conv_extent(c, y);
    /* Depthwise mode requires a spatial filter. Put scalar gains at
     * the center of a 3x3 filter and extend the halo by one pixel. */
    unsigned scalar = c->groups > 1 && kernel(c) == 1;
    unsigned k = scalar ? 3 : kernel(c), pad = c->pad + scalar;
    unsigned in = x * y * c->inputs, step = stride(c), offset = -pad & 7;
    memset(d, 0, 48 * sizeof *d);
    /* The loader patches words 5 to 7.
     * The descriptor uses the first output multiplier in both modes.
     * INT8 sets three type fields and enables per-channel parameters. */
    d[0] = (7u << 29) | (kernels(c) << 20) | (planes(c) << 6) | (k << 2) | 2u;
    d[1] = (y << 19) | (x << 6) | (c->channel_scale ? 0x2a : 0);
    d[2] = ((scale >> 23) << 27) | ((scale & 1) << 26) | offset << 3 | offset;
    /* First-pixel pooling picks the top left result of each stride-two pair. */
    d[3] = (v*step << 19) | (u*step << 6) | (1u << 3);
    /* The border fields describe the halo, independently of pooling. */
    d[4] = npu_conv_tile(c, u*step, v*step) | (1u << 14) | c->outputs;
    if (pad) d[4] |= 3u << 16;
    d[8] = (u * v << 16) | (k << 12) | 5u; /* Full image and kernel caches */

    /* SRAM offsets for this profile. Keep the first 96 KiB reserved,
     * allocate the image in 256-byte bursts, then the kernel cache.
     * Reserve three trailing cache lines for a four-line burst. */
    d[13] = BASE;
    d[14] = d[13] + ((in + 255u) & ~255u);
    d[11] = d[14];
    unsigned cache = (bytes + 3*BLOCK + 255) & ~255u;
    d[12] = d[11] + (cache < 2560 ? 2560 : cache);
    if (d[12] > CACHE) return 0;
    *sram = d[12];

    d[15] = (scale & (3u << 28)) | (((scale >> 1) & 63) << 22) | ((unsigned)c->input_zero << 2);
    d[16] = (x * y << 16) | x;
    d[17] = ((scale >> 7) << 24) | u;
    d[18] = (1u << 28) | (c->channel_scale ? 1u << 26 : 0);
    if (pad) d[18] |= 3u << 29;
    if (step == 2) d[20] = 1u << 30;
    /* Disabled rings. In the 8-bit fixtures, bits 26 and 27 track complete
     * cache lines per channel. An aligned total can hide short planes. */
    const uint32_t disabled = (1u << 26) - 1;
    d[19] = disabled | ((x * y % 64 == 0) << 26) | ((u * v % 64 == 0) << 27);
    d[21] = disabled;
    d[22] = (((scale >> 15) & 255) << 18) | (tensor_code(c, c->output_zero) << 8) | c->weight_zero;
    d[26] = (x * y >> 16) | ((u * v) & 0xffff0000);
    d[27] = 0x15000;
    if (c->groups > 1) {
        d[22] |= 1u << 17; /* One filter and one input plane per output. */
        d[27] |= 1u << 21;
    }
    d[29] = 0x7f800000; /* Unbounded clamp */
    d[30] = 0xff800000;
    d[35] = disabled | (1u << 26);
    return bytes;
}

/* Multiply by the 24-bit significand and round once, nearest with ties to
 * even. A linear accumulator is bounded by 8191 * 2^22 + 2^31 in magnitude.
 * Its 36 magnitude bits give a product of at most 60 bits. */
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

int npu_conv_run(const struct npu_conv *c, const uint8_t *input, uint8_t *output)
{
    if (!input || !output || !valid_parameters(c)) return 0;
    unsigned width = c->width, height = c->height;
    unsigned step = stride(c), pad = c->pad, k = kernel(c);
    for (unsigned o = 0; o < c->outputs; o++) {
        int32_t bias;
        uint32_t scale;
        if (!parameters(c, o, &bias, &scale)) return 0;
        for (unsigned y = 0; y < height + 2*pad + 1 - k; y += step) {
            for (unsigned x = 0; x < width + 2*pad + 1 - k; x += step) {
                int64_t acc = bias;
                const uint8_t *w = c->weights + o * taps(c);
                for (unsigned i = 0; i < planes(c); i++) {
                    const uint8_t *p = input + (c->groups > 1 ? o : i) * height * width;
                    for (unsigned r = 0; r < k; r++)
                        for (unsigned s = 0; s < k; s++) {
                            unsigned u = x + s - pad, v = y + r - pad;
                            uint8_t a = u < width && v < height ? p[v * width + u] : c->input_zero;
                            acc += (tensor_code(c, a) - 128) * weight(c, *w++);
                        }
                }
                int64_t value = npu_rescale(acc, scale) + tensor_code(c, c->output_zero);
                *output++ = tensor_code(c, value < 0 ? 0 : value > 255 ? 255 : (uint8_t)value);
            }
        }
    }
    return 1;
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
                    struct npu_conv *c, uint8_t *weights, int32_t *bias, float *channel_scale)
{
    if (!valid_tensors(c) || !d || !coeff || !weights || !bias || coeff_bytes < BLOCK) return 0;
    struct npu_conv result = *c;
    result.weights = weights;
    result.bias = bias;
    result.channel_scale = channel_scale;
    result.weight_zero = (uint8_t)d[22];
    result.input_scale = result.output_scale = 1;
    uint32_t scale = npu_coeff_multiplier(d);
    if (channel_scale) result.weight_scale = 0;
    else memcpy(&result.weight_scale, &scale, sizeof scale);

    unsigned n = taps(c), pos = BLOCK, step = channel_scale ? 8 : 4;
    for (unsigned i = 0; i < CORES && i < c->outputs; ++i) {
        unsigned num = assigned(c->outputs, i), length = 2 + num*padded(n);
        uint8_t data[2];
        unsigned bits = read_word(coeff + 28 + 4*i);
        if (bits > (length + 1)*13 + 12) return 0;
        unsigned size = aligned((bits + 7) / 8);
        struct kernel_stream s = {i, n, c->outputs, kernels(&result), .dst=(int8_t *)weights,
                                  .zero=result.weight_zero, .depthwise=c->groups > 1};
        const struct npu_coeff_groups groups = {interleave, &s};
        if (size > coeff_bytes - pos ||
            !npu_coeff_decode(coeff + pos, bits, coeff, &groups, data, length) ||
            (data[0] | (unsigned)data[1] << 8) != num) return 0;
        pos += size;
    }
    if (coeff_bytes - pos != aligned(step*c->outputs)) return 0;
    for (unsigned o = 0; o < c->outputs; o++) {
        const uint8_t *p = coeff + pos + step*o;
        uint32_t stored = read_word(p);
        if (channel_scale) {
            scale = read_word(p + 4);
            memcpy(channel_scale + o, &scale, sizeof scale);
        }
        int64_t b = (int64_t)stored - ((int64_t)(stored >> 31) << 32);
        for (unsigned k = 0; k < n; k++)
            b -= (128 - tensor_code(&result, c->input_zero)) * weight(&result, weights[o*n + k]);
        if (b < INT32_MIN || b > INT32_MAX) return 0;
        bias[o] = (int32_t)b;
    }
    *c = result;
    return 1;
}
