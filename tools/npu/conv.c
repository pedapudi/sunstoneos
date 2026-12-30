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

enum { CORES = 8, BLOCK = 64, CACHE = 512 * 1024, BASE = 96 * 1024, MIN_CACHE = 2560 };

static unsigned kernel(const struct npu_conv *c) { return c->kernel ? c->kernel : 3; }
static unsigned stride(const struct npu_conv *c) { return c->stride ? c->stride : 1; }
/* The descriptor counts pixels before either first-pixel or max pooling. */
static unsigned spacing(const struct npu_conv *c) { return c->max_pool ? 2 : stride(c); }
static unsigned planes(const struct npu_conv *c) { return c->groups > 1 ? 1 : c->inputs; }
static unsigned taps(const struct npu_conv *c) { return planes(c) * kernel(c) * kernel(c); }

static unsigned span(const struct npu_conv *c, unsigned total)
{
    unsigned n = total < kernel(c) ? 0 : 1 + (total - kernel(c)) / stride(c);
    return c->max_pool == 1 ? n & ~1u : n * stride(c);
}

static unsigned extent(const struct npu_conv *c, unsigned total)
{
    return (span(c, total) + (c->max_pool == 3)) / spacing(c);
}

unsigned npu_conv_width(const struct npu_conv *c)
{
    return extent(c, c->width + c->pads.left + c->pads.right);
}

unsigned npu_conv_height(const struct npu_conv *c)
{
    return extent(c, c->height + c->pads.top + c->pads.bottom);
}

/* The NN stores signed starting offsets and the span of complete windows.
 * Trailing padding beyond the last tap never contributes to a result. */
void npu_conv_geometry(struct npu_conv *c, const uint32_t d[48])
{
    c->kernel = d[0] >> 2 & 15;
    c->stride = 1 + (d[20] >> 30 & 1);
    unsigned left = -d[2] & 7, top = -(d[2] >> 3) & 7;
    unsigned end_x = (d[3] >> 6 & 8191) + c->kernel - c->stride;
    unsigned end_y = (d[3] >> 19) + c->kernel - c->stride;
    unsigned x = c->width + left, y = c->height + top;
    c->pads = (struct npu_conv_pads){top, left, end_y > y ? end_y - y : 0, end_x > x ? end_x - x : 0};
}

static int valid_shape(const struct npu_conv *c)
{
    if (!c || !c->inputs || c->inputs >= 16384 || !c->outputs ||
        !c->width || c->width >= 8192 || !c->height || c->height >= 8192 ||
        kernel(c) > 7 || !(kernel(c) & 1) || stride(c) > 2 ||
        c->pads.top > kernel(c)/2 || c->pads.left > kernel(c)/2 ||
        c->pads.bottom > kernel(c)/2 || c->pads.right > kernel(c)/2 ||
        (c->max_pool && c->max_pool != 1 && c->max_pool != 3) ||
        (c->max_pool && (stride(c) != 1 || c->channel_scale || c->groups > 1)) ||
        (c->accumulator && (c->max_pool || c->channel_scale || c->output_zero ||
                            c->output_scale != 1 || c->weight_scale != 1)) ||
        (c->groups > 1 && (c->groups != c->inputs || c->outputs != c->inputs)) ||
        c->width * c->height > UINT32_MAX / c->inputs) return 0;
    unsigned x = npu_conv_width(c), y = npu_conv_height(c);
    return x && y && x * stride(c) < 8192 && y * stride(c) < 8192 &&
           x * y <= UINT32_MAX / c->outputs / (c->accumulator ? 2 : 1) &&
           __builtin_isfinite(c->input_scale) && c->input_scale > 0 &&
           __builtin_isfinite(c->output_scale) && c->output_scale > 0;
}

static int valid_tensors(const struct npu_conv *c)
{
    if (!valid_shape(c) || c->outputs > NPU_CONV_OUTPUTS) return 0;
    unsigned capacity = !c->channel_scale && c->groups <= 1 && (kernel(c) == 1 || spacing(c) == 1) ?
                        NPU_CONV_SINGLE : NPU_CONV_WEIGHTS;
    return taps(c) <= capacity / c->outputs;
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
    if (c->accumulator) return 0x3f800000; /* Keep input scale as port metadata only. */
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
    unsigned magnitude = value < 128 ? value : 255u - value;
    /* A low sentinel gives zero its correct length without clz(0). */
    return 31u - __builtin_clz((magnitude << 1) | 1u);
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

/* A cycle appends at most 26 bits after up to seven carried bits. */
static void put_bits(uint64_t *pending, unsigned *used, unsigned value, unsigned count)
{
    *pending |= (uint64_t)value << *used;
    *used += count;
}

struct code { uint8_t prefix, extra, split, bits, value; };

static unsigned payload_bits(unsigned length, int runs)
{
    return runs && length == 7 ? 8 : length ? length : 1;
}

static unsigned split_bit(unsigned rank) { return rank < 2 || rank == 5; }

unsigned npu_coeff_encode(const uint8_t *data, unsigned n, const unsigned index[8],
                          int runs, const struct npu_coeff_groups *groups, uint8_t *out, unsigned capacity)
{
    /* The two shortest prefixes and extension 5 carry the low bit.
     * The dictionary is fixed for the stream. Index by length and sign. */
    static const unsigned prefix[] = {0,1,7,3,6,2,2,2};
    struct code table[8][2];
    for (unsigned len = 0; len < 8; ++len) {
        unsigned r = index[len], split = split_bit(r);
        if (r >= 8) return 0;
        for (unsigned sign = 0; sign < 2; ++sign)
            table[len][sign] = (struct code){
                prefix[r] | (r < 2 ? sign << 2 : 0),
                r == 5 ? 1 | (sign << 1) : r == 6 ? 2 : 0,
                split, payload_bits(len, runs) - split, 0};
    }
    uint8_t taps[NPU_COEFF_GROUP];
    /* Each cycle supplies the next pair of prefixes, extensions for the
     * previous pair, then payloads for the pair two cycles back. */
    struct code codes[6];
    uint64_t pending = 0;
    unsigned used = 0, bytes = 0, pad = n & 1;
    for (unsigned i = 0; i < n + pad + 4; i += 2) {
        /* At most six prefix, four extension and sixteen payload bits. */
        if ((used + 26 + 7) / 8 > capacity - bytes) return 0;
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
                c = table[s.length][s.value & 1];
                c.value = s.value >> c.split;
            }
            codes[j % 6] = c;
            put_bits(&pending, &used, c.prefix, 3);
        }
        if (i >= 2)
            for (unsigned j = i - 2; j < i; j++) {
                struct code c = codes[j % 6];
                if (c.prefix == 2) put_bits(&pending, &used, c.extra, 2);
            }
        if (i >= 4)
            for (unsigned j = i - 4; j < i - 2; j++) {
                struct code c = codes[j % 6];
                put_bits(&pending, &used, c.value, c.bits);
            }
        while (used >= 8) {
            out[bytes++] |= pending;
            pending >>= 8;
            used -= 8;
        }
    }
    if (used) out[bytes] |= pending;
    return bytes * 8 + used;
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

/* The coefficient stream and the descriptor must use the same group
 * size. Each core has 32 accumulator rows of 64 lanes. */
struct tile { unsigned x, y, kernels; };

static struct tile tiling(const struct npu_conv *c)
{
    unsigned step = spacing(c), n = assigned(c->outputs, 0);
    unsigned width = npu_conv_width(c) * step;
    unsigned height = npu_conv_height(c) * step;
    /* Overlapping 3x3 maxima need one extra convolution pixel on
     * each axis. Keep complete strides within the 32x16 accumulator. */
    unsigned overlap = c->max_pool == 3;
    unsigned x = width < 32 ? width : 32 - 2 * overlap;
    unsigned y = height < 16 ? height : 16 - 2 * overlap;
    /* Budget the spatial input and its full filter halo against this
     * profile's 640-byte window. Keep complete strides in each tile. */
    unsigned halo = kernel(c) - 1 + overlap;
    if (halo) {
        unsigned rows = 640 / (x + halo) - halo;
        if (y > rows) y = rows - rows % step;
    }
    /* Per-channel multipliers apply after accumulation. They change
     * parameter storage, not the number of live accumulator lines. */
    int spatial = c->groups <= 1 && !c->channel_scale && !c->max_pool &&
                  kernel(c) == 3 && step == 1 && x <= 16;
    if (!spatial && c->groups <= 1 && (kernel(c) != 1 || c->max_pool))
        return (struct tile){x, y, n < 4 ? n : 4};

    /* Interleaved rows cannot straddle an accumulator line. A stride
     * of two discards pixels before this allocation. */
    int point = !spatial && step == 1 && c->groups <= 1;
    if (point) x = width < 64 ? width : 64;
    unsigned rows = x / step <= 16 ? 4 : x / step <= 32 ? 2 : 1;
    unsigned lines = (y / step + rows - 1) / rows;
    /* A narrow spatial tile can pack four or eight rows in 64 lanes.
     * Budget the full 16-row height even on clipped strips so one
     * interleaved coefficient stream serves every vertical cut. */
    if (spatial) lines = 16 / (x <= 8 ? 8 : 4);
    if (point) {
        /* Avoid rereading a complete coefficient bank for a second
         * spatial tile. Allow one doubling of the input passes (16 to
         * 8 kernels per core) if it fits the entire plane. */
        lines = (height + rows - 1) / rows;
        if (width > x || lines > 4) lines = 2;
    }
    unsigned limit = 32 / lines;
    if (limit > 32 * 6 / 9) limit = 32 * 6 / 9;
    unsigned groups = (n + limit - 1) / limit;
    unsigned kernels = (n + groups - 1) / groups;
    if (point) {
        y = (32 / kernels) * rows;
        if (y > 127) y = 127; /* Seven-bit tile height. */
        if (y > height) y = height;
    }
    return (struct tile){x, y, kernels};
}

/* Keep every input plane when it fits. Otherwise the NN can refill a
 * pair of spatial tiles from external memory. Each plane includes the
 * filter halo and rounds up to a 16-byte group. Shrinking the tile by
 * whole strides leaves the coefficient grouping and arithmetic intact. */
static unsigned input_cache(const struct npu_conv *c, struct tile *tile, unsigned k, unsigned space)
{
    unsigned image = c->width * c->height * c->inputs;
    if (image <= space) return (image + 255u) & ~255u;
    unsigned pixels = (space / (2 * c->inputs)) & ~15u;
    unsigned halo = k - 1 + (c->max_pool == 3), step = spacing(c);
    /* Preserve horizontal locality unless even one row cannot fit. */
    unsigned cols = pixels / (step + halo);
    if (cols < step + halo) return 0;
    cols -= halo;
    if (tile->x > cols) tile->x = cols - cols % step;
    unsigned rows = pixels / (tile->x + halo);
    rows -= halo;
    if (tile->y > rows) tile->y = rows - rows % step;
    unsigned area = (tile->x + halo) * (tile->y + halo);
    return (2 * ((area + 15) & ~15u) * c->inputs + 255) & ~255u;
}

/* The plain stream assigns the shortest prefixes to the most common
 * lengths. Its average cost cannot exceed the cost of assigning them
 * to the longest payloads instead. Pairing payloads 7,6,5,4,3,2,1,1
 * with prefix costs 2,2,3,3,3,4,5,5 bounds every pair by nine bits.
 * The run encoding is chosen only if it fits in the same space. */
static unsigned filter_bytes(const struct npu_conv *c)
{
    return (c->channel_scale ? 8 : 4) + (9 * padded(taps(c)) + 7) / 8;
}

/* Include the header, three read-ahead lines, bias and cache alignment.
 * Each core adds two count bytes, one odd lane, drain bits and alignment. */
static unsigned bank_overhead(unsigned cores)
{
    return 4*BLOCK + (BLOCK - 1) + cores * ((3*13 + 12 + 7)/8 + BLOCK - 1);
}

unsigned npu_conv_block(const struct npu_conv *c)
{
    if (!valid_shape(c) || c->groups > 1) return 0;
    unsigned fixed = bank_overhead(CORES) + 255;
    unsigned each = filter_bytes(c);
    unsigned minimum = (fixed + each + 255) & ~255u;
    if (minimum < MIN_CACHE) minimum = MIN_CACHE;
    if (minimum >= CACHE - BASE) return 0;
    struct tile tile = tiling(c);
    tile.y = spacing(c); /* A final partial bank can use a different group size. */
    unsigned image = input_cache(c, &tile, kernel(c), CACHE - BASE - minimum);
    if (!image) return 0;
    unsigned block = (CACHE - BASE - image - fixed) / each;
    if (block > NPU_CONV_WEIGHTS / taps(c)) block = NPU_CONV_WEIGHTS / taps(c);
    if (block > NPU_CONV_OUTPUTS) block = NPU_CONV_OUTPUTS;
    /* Leave incomplete core groups only in the final bank. */
    if (block >= CORES) block -= block % CORES;
    return block;
}

/* Exact upper bound on the aligned kernel cache window for n filters,
 * matching coefficients() and layout()'s read-ahead and 256-byte rounding. */
static unsigned resident_cache_bound(const struct npu_conv *c, unsigned n)
{
    unsigned cores = n < CORES ? n : CORES;
    unsigned fixed = bank_overhead(cores);
    unsigned cache = (fixed + n * filter_bytes(c) + 255) & ~255u;
    return cache < MIN_CACHE ? MIN_CACHE : cache;
}

/* True when every bank up to n filters keeps a single spatial tile and
 * fits the whole input alongside its output, so layout() streams weights. */
static int resident_streamed(const struct npu_conv *c, unsigned n, unsigned output)
{
    if (spacing(c) != 1) return 0;
    if (CACHE - BASE - MIN_CACHE < output ||
        c->width * c->height * c->inputs > CACHE - BASE - MIN_CACHE - output) return 0;
    unsigned u = npu_conv_width(c), v = npu_conv_height(c);
    if (kernel(c) == 1) {
        if (u > 64 || v > 127) return 0;
        unsigned rows = u <= 16 ? 4 : u <= 32 ? 2 : 1;
        unsigned lines = (v + rows - 1) / rows;
        return lines <= 4 || assigned(n, 0) <= 32 / lines;
    }
    struct tile tile = tiling(c);
    return tile.x == u && tile.y == v;
}

static int resident_fits(const struct npu_conv *c, unsigned n)
{
    unsigned k = kernel(c), u = npu_conv_width(c), v = npu_conv_height(c);
    unsigned output = (2 * u * v * n + 255) & ~255u;
    if (output >= CACHE - BASE) return 0;
    unsigned cache = resident_streamed(c, n, output) ? MIN_CACHE : resident_cache_bound(c, n);
    if (cache >= CACHE - BASE - output) return 0;
    unsigned space = CACHE - BASE - cache - output;
    struct tile orig = tiling(c), tile = orig;
    if (!input_cache(c, &tile, k, space)) return 0;
    /* Smaller pointwise tiles cost no halo refills. Keep spatial
     * tiles whole so overlapping windows do not reread extra rows. */
    return k == 1 || (tile.x == orig.x && tile.y == orig.y);
}

/* Budget the input cache, one coefficient bank and the contiguous
 * halfword planes consumed by the following shader. */
unsigned npu_conv_resident_block(const struct npu_conv *c)
{
    if (!valid_shape(c) || !c->accumulator || c->groups > 1) return 0;
    unsigned plane = 2 * npu_conv_width(c) * npu_conv_height(c);
    if (plane > CACHE - BASE - MIN_CACHE) return 0;
    unsigned lo = 0, hi = (CACHE - BASE - MIN_CACHE) / plane;
    if (hi > NPU_CONV_WEIGHTS / taps(c)) hi = NPU_CONV_WEIGHTS / taps(c);
    if (hi > NPU_CONV_OUTPUTS) hi = NPU_CONV_OUTPUTS;
    while (lo < hi) {
        unsigned mid = lo + (hi - lo + 1) / 2;
        if (resident_fits(c, mid)) lo = mid;
        else hi = mid - 1;
    }
    return lo;
}

static struct kernel_stream kernel_stream(const struct npu_conv *c, unsigned core)
{
    return (struct kernel_stream){core, taps(c), c->outputs, tiling(c).kernels,
                                  .src=(const int8_t *)c->weights, .zero=c->weight_zero,
                                  .depthwise=c->groups > 1};
}

struct dictionary {
    unsigned count[CORES][8], index[8];
    uint8_t header[24];
};

static void tally(struct dictionary table[2], unsigned core, uint8_t byte, int literal_zero)
{
    table[0].count[core][npu_coeff_length(byte)]++;
    table[1].count[core][symbol(byte, literal_zero, 1).length]++;
}

/* The dictionary is shared but each core drains and aligns independently.
 * Price the prefixes, extensions and payloads before emitting either mode. */
static unsigned stream_bytes(struct dictionary *table, unsigned cores, int runs)
{
    unsigned total[9] = {0}, bytes = 0;
    for (unsigned i = 0; i < cores; ++i)
        for (unsigned l = 0; l < 8; ++l)
            total[l] += table->count[i][l];
    npu_coeff_map(total, table->index, runs, table->header);
    for (unsigned i = 0; i < cores; ++i) {
        unsigned bits = 12;
        for (unsigned l = 0; l < 8; ++l) {
            unsigned rank = table->index[l];
            unsigned cost = 3 + 2*(rank >= 5) + payload_bits(l, runs) - split_bit(rank);
            bits += table->count[i][l] * cost;
        }
        bytes += aligned((bits + 7) / 8);
    }
    return bytes;
}

static unsigned coefficients(const struct npu_conv *c, uint8_t *out, unsigned capacity)
{
    unsigned step = c->channel_scale ? 8 : 4, params = aligned(step * c->outputs);
    unsigned n = taps(c), cores = c->outputs < CORES ? c->outputs : CORES;
    if (capacity < BLOCK + params) return 0;
    struct dictionary table[2] = {0};
    /* Count symbols in stream order. A zero at the end of a core's
     * final group is a literal, even if it came from kernel padding. */
    for (unsigned i = 0; i < cores; ++i) {
        unsigned num = assigned(c->outputs, i);
        tally(table, i, num, 0);
        tally(table, i, num >> 8, 1);
        unsigned length = num * padded(n);
        struct kernel_stream stream = kernel_stream(c, i);
        uint8_t group[NPU_COEFF_GROUP] = {0};
        for (unsigned j = 0; j < length; j += NPU_COEFF_GROUP) {
            interleave(&stream, group);
            for (unsigned k = 0; k < NPU_COEFF_GROUP; ++k)
                tally(table, i, group[k], j + k + 1 == length);
        }
        if (length & 1) tally(table, i, 0, 1);
    }
    unsigned plain = stream_bytes(&table[0], cores, 0);
    unsigned with_runs = stream_bytes(&table[1], cores, 1);
    int runs = with_runs < plain;
    /* Preserve the original mode on ties. */
    if (with_runs == plain)
        runs = (c->groups > 1 && n == 1) || memchr(c->weights, c->weight_zero, c->outputs * n);
    unsigned bytes = BLOCK + params + (runs ? with_runs : plain);
    if (bytes > capacity) return 0;
    memset(out, 0, bytes);
    out[0] = 1 << 4;
    if (runs) {
        out[1] = 4;
        out[3] = out[4] = 1;
        out[5] = 2;
    }
    memcpy(out + 20, table[runs].header + 20, 4);
    unsigned pos = BLOCK;
    for (unsigned i = 0; i < cores; ++i) {
        unsigned num = assigned(c->outputs, i);
        uint8_t data[2] = {num, num >> 8};
        struct kernel_stream s = kernel_stream(c, i);
        const struct npu_coeff_groups groups = {interleave, &s};
        unsigned bits = npu_coeff_encode(data, 2 + num*padded(n), table[runs].index, runs, &groups,
                                         out + pos, bytes - pos);
        unsigned size = aligned((bits + 7) / 8);
        if (!bits || size > bytes - pos) return 0;
        word(out + 28 + 4*i, bits);
        pos += size;
    }
    if (params != bytes - pos) return 0;
    for (unsigned o = 0; o < c->outputs; ++o) {
        uint8_t *p = out + pos + step*o;
        int32_t bias;
        uint32_t scale;
        if (!parameters(c, o, &bias, &scale)) return 0;
        word(p, (uint32_t)bias);
        if (c->channel_scale) word(p + 4, scale);
    }
    return bytes;
}

static int layout(const struct npu_conv *c, uint32_t d[48], uint32_t bytes,
                  uint32_t *sram, uint32_t *resident)
{
    uint32_t scale = multiplier(c, 0);
    unsigned x = c->width, y = c->height, u = npu_conv_width(c), v = npu_conv_height(c);
    /* Depthwise mode requires a spatial filter. Put scalar gains at
     * the center of a 3x3 filter and extend the halo by one pixel. */
    unsigned scalar = c->groups > 1 && kernel(c) == 1;
    unsigned k = scalar ? 3 : kernel(c), left = c->pads.left + scalar, top = c->pads.top + scalar;
    unsigned in = x * y * c->inputs, step = spacing(c);
    unsigned signs = (left != 0) | ((top != 0) << 1);
    memset(d, 0, 48 * sizeof *d);
    /* The loader patches words 5 to 7.
     * The descriptor uses the first output multiplier in both modes.
     * INT8 sets three type fields and enables per-channel parameters. */
    struct tile tile = tiling(c);
    uint32_t mode = (c->max_pool == 1 ? 6u : 7u) << 29;
    if (c->max_pool) mode |= 1u << 27;
    d[0] = mode | (tile.kernels << 20) | (planes(c) << 6) | (k << 2) | 2u;
    d[1] = (y << 19) | (x << 6) | (c->channel_scale ? 0x2a : 0);
    d[2] = ((scale >> 23) << 27) | ((scale & 1) << 26) | (-top & 7) << 3 | (-left & 7);
    /* The descriptor spans complete windows before pooling. Row and
     * plane pitches describe the stored image after pooling. */
    unsigned width = span(c, x + c->pads.left + c->pads.right);
    unsigned height = span(c, y + c->pads.top + c->pads.bottom);
    d[3] = (height << 19) | (width << 6) | (1u << 3);
    /* The border fields describe the halo, independently of pooling. */
    d[4] = (1u << 14) | c->outputs;
    d[4] |= signs << 16;
    unsigned row = c->accumulator ? 2 * u : u, plane = row * v;
    d[8] = (plane << 16) | (k << 12) | 5u; /* Image and kernel caches */

    /* Reserve the private result before sizing caches and input refills.
     * Changing the spatial tile leaves the encoded kernel grouping intact. */
    unsigned output = resident ? plane * c->outputs : 0;
    if (output > CACHE - BASE) return 0;
    output = (output + 255) & ~255u;
    /* SRAM offsets for this profile. Keep the first 96 KiB reserved,
     * allocate the image in 256-byte bursts, then the kernel cache.
     * Reserve three trailing cache lines for a four-line burst. */
    unsigned cache = (bytes + 3*BLOCK + 255) & ~255u;
    /* Each coefficient is used just once for a single spatial tile.
     * Stream regular filters larger than the staging window only when the
     * whole input plane still fits alongside the private result. */
    if (c->groups <= 1 && !c->channel_scale && !c->max_pool && step == 1 &&
        tile.x == u && tile.y == v && cache > MIN_CACHE &&
        CACHE - BASE - MIN_CACHE >= output && in <= CACHE - BASE - MIN_CACHE - output) {
        d[8] &= ~4u;
        cache = 0;
    }
    if (cache < MIN_CACHE) cache = MIN_CACHE;
    if (cache >= CACHE - BASE - output) return 0;
    unsigned image = input_cache(c, &tile, k, CACHE - BASE - cache - output);
    if (!image) return 0;
    d[4] |= tile.y << 25 | tile.x << 18;
    d[13] = BASE;
    d[11] = d[14] = BASE + image;
    d[12] = d[11] + cache;
    if (resident) *resident = d[12];
    *sram = d[12] + output;

    d[15] = (scale & (3u << 28)) | (((scale >> 1) & 63) << 22) | ((unsigned)c->input_zero << 2);
    if (c->accumulator) d[15] |= 1u << 21;
    d[16] = (x * y << 16) | x;
    d[17] = ((scale >> 7) << 24) | row;
    d[18] = (1u << 28) | (c->channel_scale ? 1u << 26 : 0);
    d[18] |= signs << 29;
    if (c->max_pool) {
        d[31] = 1u << 2;
        /* SAME_UPPER always pads right and bottom. Odd spans also pad the start. */
        if (c->max_pool == 3) d[31] |= (width & 1) << 3 | (height & 1) << 5 | 1u << 7 | 1u << 9;
    } else if (step == 2) d[20] = 1u << 30; /* First pixel only. */
    /* Disabled rings. In the 8-bit fixtures, bits 26 and 27 track complete
     * cache lines per channel. An aligned total can hide short planes. */
    const uint32_t disabled = (1u << 26) - 1;
    d[19] = disabled | ((x * y % 64 == 0) << 26) | ((plane % 64 == 0) << 27);
    d[21] = disabled;
    d[22] = (((scale >> 15) & 255) << 18) | (tensor_code(c, c->output_zero) << 8) | c->weight_zero;
    d[26] = (x * y >> 16) | (plane & 0xffff0000);
    d[27] = 0x15000;
    if (c->groups > 1) {
        d[22] |= 1u << 17; /* One filter and one input plane per output. */
        d[27] |= 1u << 21;
    }
    d[29] = 0x7f800000; /* Unbounded clamp */
    d[30] = 0xff800000;
    d[35] = disabled | (1u << 26);
    return 1;
}

int npu_conv_layout(const struct npu_conv *c, uint32_t d[48], uint32_t bytes, uint32_t *sram)
{
    return valid_parameters(c) && layout(c, d, bytes, sram, NULL);
}

uint32_t npu_conv_lower(const struct npu_conv *c, uint32_t d[48], uint8_t *coeff,
                        uint32_t capacity, uint32_t *sram, uint32_t *resident)
{
    if (!d || !coeff || !sram || !valid_parameters(c) || (resident && !c->accumulator)) return 0;
    unsigned bytes = coefficients(c, coeff, capacity);
    return bytes && layout(c, d, bytes, sram, resident) ? bytes : 0;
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
    unsigned step = stride(c), k = kernel(c);
    unsigned cols = npu_conv_width(c), rows = npu_conv_height(c);
    unsigned raw_w = span(c, width + c->pads.left + c->pads.right);
    unsigned raw_h = span(c, height + c->pads.top + c->pads.bottom);
    for (unsigned o = 0; o < c->outputs; o++) {
        int32_t bias;
        uint32_t scale;
        if (!parameters(c, o, &bias, &scale)) return 0;
        for (unsigned y = 0; y < raw_h; y += step) {
            for (unsigned x = 0; x < raw_w; x += step) {
                int64_t acc = bias;
                const uint8_t *w = c->weights + o * taps(c);
                for (unsigned i = 0; i < planes(c); i++) {
                    const uint8_t *p = input + (c->groups > 1 ? o : i) * height * width;
                    for (unsigned r = 0; r < k; r++)
                        for (unsigned s = 0; s < k; s++) {
                            unsigned u = x + s - c->pads.left, v = y + r - c->pads.top;
                            uint8_t a = u < width && v < height ? p[v * width + u] : c->input_zero;
                            acc += (tensor_code(c, a) - 128) * weight(c, *w++);
                        }
                }
                if (c->accumulator) {
                    int16_t code = acc < INT16_MIN ? INT16_MIN : acc > INT16_MAX ? INT16_MAX : acc;
                    memcpy(output, &code, sizeof code);
                    output += sizeof code;
                    continue;
                }
                int64_t value = npu_rescale(acc, scale) + tensor_code(c, c->output_zero);
                uint8_t code = tensor_code(c, value < 0 ? 0 : value > 255 ? 255 : (uint8_t)value);
                /* Positive scaling and saturation preserve the maximum. */
                if (c->max_pool) {
                    struct npu_windows a = npu_windows(x, raw_w, c->max_pool);
                    struct npu_windows b = npu_windows(y, raw_h, c->max_pool);
                    for (unsigned j = b.first; j <= b.last; ++j)
                        for (unsigned i = a.first; i <= a.last; ++i) {
                            uint8_t *p = output + j * cols + i;
                            if ((i == a.start && j == b.start) || *p < code) *p = code;
                        }
                } else *output++ = code;
            }
        }
        if (c->max_pool) output += rows * cols;
    }
    return 1;
}

static uint32_t read_word(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static unsigned get_bits(const uint8_t *p, unsigned *offset, unsigned bits, unsigned count)
{
    if (*offset + count > bits) {
        *offset = bits + 1;
        return 0;
    }
    if (!count) return 0;
    unsigned shift = *offset % 8;
    p += *offset / 8;
    unsigned value = p[0] >> shift;
    if (shift + count > 8) value |= (unsigned)p[1] << (8 - shift);
    *offset += count;
    return value & ((1u << count) - 1);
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
            unsigned split = split_bit(index);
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
                    struct npu_conv *c, uint8_t *weights, size_t capacity, int32_t *bias, float *channel_scale)
{
    if (!c || !d || !coeff || !weights || !bias || coeff_bytes < BLOCK) return 0;
    struct npu_conv result = *c;
    result.weights = weights;
    result.bias = bias;
    result.channel_scale = channel_scale;
    result.max_pool = npu_conv_max_pool(d);
    if (!valid_tensors(&result) || taps(&result) > capacity / result.outputs) return 0;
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
        struct kernel_stream s = {i, n, c->outputs, tiling(&result).kernels, .dst=(int8_t *)weights,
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
