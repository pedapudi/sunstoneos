#include "encoding.h"
#include "coeff.h"
#include "nbg_image.h"
#include <string.h>

typedef uint32_t u32;
enum { LINE = 64, CORES = 8, GROUP = 9 };

static u32 align_line(u32 bytes)
{
    return (bytes + LINE - 1) & ~(LINE - 1u);
}

/* Keep exact powers of two as a unit tap. Otherwise use a signed
 * byte reciprocal with up to twelve fractional bits. The NN applies
 * the scale once after accumulating the whole window. */
static u32 reciprocal(u32 taps, int *fraction)
{
    int f = 0;
    while ((1u << f) < taps) ++f;
    if ((1u << f) != taps)
        while (f < 12 && (2u << f) <= 127 * taps) ++f;
    *fraction = f;
    return ((1u << f) + taps / 2) / taps;
}

static void put(uint8_t *stream, u32 *at, u32 value, u32 bits)
{
    for (u32 i = 0; i < bits; ++i, ++*at)
        stream[*at / 8] |= ((value >> i) & 1) << (*at % 8);
}

/* The count and all nonzero taps have eight payload bits. Each
 * kernel ends on a group of nine. Encode trailing zeros as one run.
 * Pad is a one-tap identity in a 3x3 kernel, with an eight-zero run. */
static u32 coefficients(uint8_t *header, u32 capacity, u32 channels, u32 taps, u32 value)
{
    u32 gap = (GROUP - taps % GROUP) % GROUP;
    u32 bytes = LINE + align_line(6 * channels);
    for (u32 c = 0; c < CORES && c < channels; ++c) {
        u32 count = (channels + CORES - 1 - c) / CORES;
        u32 payloads = 1 + count * taps, n = payloads + count * !!gap;
        u32 bits = 8 * payloads + 3 * (n + (n & 1) + 4) + 16 * (n & 1);
        bytes += align_line((bits + 7) / 8);
    }
    if (bytes > capacity) return 0;
    memset(header, 0, bytes);
    header[0] = 1u << 4 | 1u << 1; /* Version one, 16-bit taps. */
    header[1] = 4;
    header[2] = gap ? gap - 1 : 0;
    header[3] = header[5] = 1;
    const uint8_t lengths[] = {1,0,8,7,4,5,6,3};
    for (unsigned i = 0; i < 8; i++)
        header[20 + i / 2] |= lengths[i] << (4 * (i % 2));

    /* Depthwise kernels are contiguous, including their final run.
     * Prefixes precede payloads by two cycles. A literal zero fills
     * an odd lane before the two drain cycles. */
    enum { SMALL = 0, RUN = 1, LITERAL = 3, DRAIN = 4 };
    uint8_t *stream = header + LINE;
    for (u32 c = 0; c < CORES && c < channels; ++c) {
        u32 count = (channels + CORES - 1 - c) / CORES, at = 0;
        u32 per = taps + !!gap, n = 1 + count * per;
        u32 end = n + (n & 1);
        for (u32 i = 0; i < end + 4; i += 2) {
            for (u32 j = i; j < i + 2; j++) {
                u32 code = SMALL;
                if (j >= end) code = n & 1 ? DRAIN : SMALL;
                else if (j == n) code = LITERAL;
                else if (j && gap && j % per == 0) code = RUN;
                put(stream, &at, code, 3);
            }
            if (i < 4) continue;
            for (u32 j = i - 4; j < i - 2; j++) {
                if (j == n) put(stream, &at, 0, 16);
                else if (!j || !gap || j % per) put(stream, &at, j ? value : count, 8);
            }
        }
        memcpy(header + 28 + 4 * c, &at, 4);
        stream += align_line((at + 7) / 8);
    }
    /* Each signed 48-bit bias compensates the NN's input offset. */
    u32 bias = 128 * taps * value;
    for (u32 c = 0; c < channels; ++c) memcpy(stream + 6 * c, &bias, 4);
    return bytes;
}

static int supported(u32 w, u32 h, u32 channels, struct npu_border b, u32 size, int max)
{
    int64_t x = (int64_t)w + b.left + b.right, y = (int64_t)h + b.top + b.bottom;
    /* Word 4 holds a 14-bit channel count. Only coefficient streams
     * need each core's channel count to fit an eight-bit payload. */
    return channels && channels <= (max ? NPU_CONV_OUTPUTS : CORES * UINT8_MAX) &&
           w && w <= 8191 && h && h <= 8191 && (uint64_t)size * w * h * channels <= UINT32_MAX &&
           x > 0 && x <= 8191 && y > 0 && y <= 8191 && size * x * y * channels <= UINT32_MAX &&
           b.left >= -15 && b.left <= 16 && b.top >= -15 && b.top <= 16;
}

/* SAME_UPPER starts the last window at the final stride boundary.
 * Split the missing samples across both edges, trailing edge first. */
struct npu_border npu_pool_same(struct npu_pool2d p)
{
    if (!p.stride || p.stride > p.kernel_width || p.stride > p.kernel_height)
        return (struct npu_border){0};
    u32 x = p.kernel_width - 1 - (p.width - 1) % p.stride;
    u32 y = p.kernel_height - 1 - (p.height - 1) % p.stride;
    return (struct npu_border){y / 2, x / 2, y - y / 2, x - x / 2, 0};
}

int npu_window_lower(struct npu_pool2d p, const struct npu_border *border,
                     u32 d[48], u32 *coeff, u32 *sram, u32 *bytes, u32 *width, u32 *height)
{
    u32 w = p.width, h = p.height, channels = p.channels;
    u32 kw = p.kernel_width, kh = p.kernel_height, step = p.stride;
    int half = p.kind == NPU_MAX_POOL;
    int i8 = p.kind == NPU_MAX_POOL_I8;
    int byte = p.kind == NPU_MAX_POOL_U8 || i8;
    int max = half || byte;
    if ((step != 1 && step != 2) || !kw || !kh || kw > 15 || kh > 15) return 0;
    if (max) {
        if (border || kw != kh || kw < 2 || kw > 3 || p.input_fl || p.output_fl) return 0;
    } else if (p.kind != NPU_AVERAGE_POOL) return 0;
    u32 size = byte ? 1 : 2;
    struct npu_border b = border ? *border : (struct npu_border){0};
    if (!supported(w, h, channels, b, size, max)) return 0;
    if (byte) b = p.edges;
    if (max && ((unsigned)b.left > 1 || (unsigned)b.right > 1 || (unsigned)b.top > 1 ||
                (unsigned)b.bottom > 1 || b.code)) return 0;
    u32 px = w + b.left + b.right, py = h + b.top + b.bottom;
    if (!border && (kw > px || kh > py)) return 0;
    u32 x = *width = border ? px : 1 + (px - kw) / step;
    u32 y = *height = border ? py : 1 + (py - kh) / step;
    u32 in = size * w * h, out = size * x * y;
    /* Tile complete windows on the identity stream, including any
     * pooling padding. Average uses a depthwise sum followed by
     * first-pixel selection for stride two. */
    u32 u = max ? (x - 1) * step + kw : x * step;
    u32 v = max ? (y - 1) * step + kh : y * step;
    if (!max && (u > 8191 || v > 8191)) return 0;
    if (max) kw = kh = 1;
    u32 taps = border ? 1 : kw * kh;
    int f;
    u32 value = reciprocal(taps, &f);
    int64_t shift = (int64_t)p.input_fl + f - p.output_fl;
    if (shift < 0 || shift > 126) return 0;
    u32 scale = (127u - (u32)shift) << 23;

    /* Keep the input row within 128 columns and 640 bytes,
     * and the first two kernels per core within 512 accumulators.
     * Stride-two tiles must end on a complete pair. */
    u32 per_core = (channels + CORES - 1) / CORES;
    u32 tx = u < 128 ? u : 127;
    if (tx + kw > 129) tx = 129 - kw;
    /* In bypass mode the reduction shares its 64 convolution lanes
     * with the overlapping pixels needed by the next tile. */
    u32 overlap = byte ? p.kernel_width - step : 0;
    if (byte && tx + overlap > 64) tx = 64 - overlap;
    tx -= tx % step;
    u32 ty = 640 / (size * (tx + kw - 1));
    u32 rows = 512 / ((!max && per_core > 1 ? 2 : 1) * tx);
    if (ty > rows) ty = rows;
    if (ty > v) ty = v;
    if (ty > 127) ty = 127;
    ty -= ty % step;
    u32 limit = 32 / ((tx * ty + 15) / 16);
    u32 kernels = 32 * 6 / (((kw * kh + GROUP - 1) / GROUP) * GROUP);
    if (limit > kernels) limit = kernels;
    if (!limit) return 0;
    u32 blocks = (per_core + limit - 1) / limit;
    u32 block = max ? 1 : (per_core + blocks - 1) / blocks;
    *bytes = max ? 0 : coefficients((uint8_t *)coeff, *bytes, channels, taps, value);
    if (!max && !*bytes) return 0;
    u32 extra = byte ? overlap : max && step == 2 && p.kernel_width == 3;
    u32 image = size * (tx + kw - 1 + extra) * (ty + (border ? 0 : kh - 1) + extra) * channels;
    /* For binary16 a horizontal seam can revisit earlier input rows.
     * Byte pooling uses the overlapping identity window budget above. */
    if ((half && tx + extra < u) || image > in * channels) image = in * channels;
    /* Pad translates its unit tap by (-left, -top). Words 2, 4 and
     * 18 split each signed five-bit offset after bits two and three.
     * Out-of-bounds reads use the code in word 15. */
    u32 dx = border ? -b.left & 31 : 0, dy = border ? -b.top & 31 : 0;
    /* Word 3 counts actual pixels before pooling. Word 31 adds the
     * missing edges after the identity operation. */
    if (max) {
        u -= b.left + b.right;
        v -= b.top + b.bottom;
    }
    memset(d, 0, 48 * sizeof *d);
    u32 mode = max ? (p.kernel_width + 2) << 29 | 1u << 27 : 7u << 29;
    d[0] = mode | block << 20 | 1u << 6 | kw << 2 | 2;
    d[1] = h << 19 | w << 6 | (half ? 0x15 : i8 ? 0x2a : 0);
    d[2] = (scale >> 23) << 27 | (dy & 7) << 3 | (dx & 7);
    /* A complete identity reduction must drain at the end. Bit 3
     * (no_flush) is for nonfinal strips of a continued max pool. */
    d[3] = v << 19 | u << 6 | (half ? 4 : byte ? 0 : 8);
    d[4] = ty << 25 | tx << 18 | ((dy >> 3) & 1) << 17 | ((dx >> 3) & 1) << 16 | 1u << 14 | channels;
    /* The kernel cache takes priority. Allow a four-line burst at
     * its end. Stream input if the image won't fit. */
    u32 cache = (*bytes + 3 * LINE + 255) & ~255u;
    if (cache < 2560) cache = 2560;
    if (max) cache = 0;
    if (cache > 416 * 1024) return 0;
    d[8] = out << 16 | (border ? 0 : kh << 12) | (max ? 0 : 4);
    *sram = 96 * 1024;
    if (image <= 512 * 1024 - *sram - cache) {
        d[8] |= 1;
        d[13] = *sram;
        *sram += (image + 255) & ~255u;
        d[14] = *sram;
    }
    if (!max) {
        d[11] = *sram;
        *sram += cache;
        d[12] = *sram;
    }
    d[15] = (scale & (3u << 28)) | (max ? 0 : 7u << 19) | (u32)(uint16_t)b.code << 2;
    d[16] = in << 16 | (size * w);
    d[17] = size * x;
    d[18] = 1u << 28 | (dx >> 4) << 29 | (dy >> 4) << 30;
    d[21] = (1u << 26) - 1;
    d[19] = d[21] | ((in % LINE == 0) << 26) | ((out % LINE == 0) << 27);
    if (!max && step == 2) d[20] = 1u << 30;
    /* The signed store uses offset binary. Encode zero as 128 for identity. */
    d[22] = 1u << 17 | (i8 ? 128u << 8 : 0); /* Depthwise. */
    d[26] = (in >> 16) | (out & 0xffff0000u);
    d[27] = (max ? 0 : 1u << 21) | 0x15000;
    if (max) d[28] = 1u << 26;
    d[29] = 0x7f800000;
    d[30] = 0xff800000;
    d[31] = max ? 1u << 15 | (step - 1) << 2 : !!border;
    if (max) d[31] |= b.left << 3 | b.top << 5 | b.right << 7 | b.bottom << 9;
    d[35] = 1u << 26 | d[21];
    return 1;
}

/* Standalone MaxPool bypasses the filter bank. Its stride and
 * edge padding belong to the reduction, not the identity filter. */
int npu_decode_maxpool_bytes(const uint32_t d[48], struct npu_pool2d *p)
{
    if (!nbg_image_maximum(d[0], d[28], d[31])) return 0;
    unsigned k = 2 + (d[0] >> 29 & 1);
    unsigned type = d[1] & 63;
    if (type != 0 && type != 0x2a) return 0;
    *p = (struct npu_pool2d){type ? NPU_MAX_POOL_I8 : NPU_MAX_POOL_U8, d[1] >> 6 & 8191, d[1] >> 19,
                             d[4] & 16383, k, k, 1 + (d[31] >> 2 & 1), 0, 0,
                             {d[31] >> 5 & 3, d[31] >> 3 & 3, d[31] >> 9 & 3, d[31] >> 7 & 3, 0}};
    return 1;
}

/* Called only after a canonical rebuild has validated the geometry. */
int npu_pool_evaluate(struct npu_pool2d p, const void *input, void *output)
{
    u32 kw = p.kernel_width, kh = p.kernel_height, w = p.width, h = p.height;
    const uint8_t *src = input;
    uint8_t *dst = output;
    if (p.kind == NPU_MAX_POOL_U8 || p.kind == NPU_MAX_POOL_I8) {
        /* Flipping the sign bit orders INT8 codes as unsigned bytes. */
        uint8_t mask = p.kind == NPU_MAX_POOL_I8 ? 128 : 0;
        struct npu_border b = p.edges;
        for (u32 c = 0; c < p.channels; ++c, src += w * h)
            for (u32 y = 0; y + kh <= h + b.top + b.bottom; y += p.stride)
                for (u32 x = 0; x + kw <= w + b.left + b.right; x += p.stride) {
                    uint8_t best = 0;
                    for (u32 j = y; j < y + kh; ++j)
                        for (u32 i = x; i < x + kw; ++i) {
                            if (j - b.top >= h || i - b.left >= w) continue;
                            uint8_t sample = src[(j - b.top) * w + i - b.left] ^ mask;
                            if (sample > best) best = sample;
                        }
                    *dst++ = best ^ mask;
                }
        return 1;
    }
    int f;
    u32 value = reciprocal(kw * kh, &f);
    u32 scale = (127u - ((u32)p.input_fl + f - p.output_fl)) << 23;
    for (u32 c = 0; c < p.channels; ++c, src += 2 * w * h)
        for (u32 y = 0; y + kh <= h; y += p.stride)
            for (u32 x = 0; x + kw <= w; x += p.stride) {
                int sum = 0;
                uint16_t best = 0xfbff; /* Least finite binary16. */
                for (u32 j = y; j < y + kh; ++j)
                    for (u32 i = x; i < x + kw; ++i) {
                        uint16_t code;
                        memcpy(&code, src + 2 * (j * w + i), 2);
                        if (p.kind == NPU_AVERAGE_POOL) sum += (int16_t)code;
                        else {
                            if ((code & 0x7c00) == 0x7c00) return 0;
                            if (code & 0x8000 ? code < best : (best & 0x8000) || code > best) best = code;
                        }
                    }
                if (p.kind == NPU_AVERAGE_POOL) {
                    int64_t result = npu_rescale((int64_t)sum * value, scale);
                    best = result > INT16_MAX ? INT16_MAX : result < INT16_MIN ? INT16_MIN : result;
                }
                memcpy(dst, &best, 2);
                dst += 2;
            }
    return 1;
}

int npu_pad_evaluate(u32 w, u32 h, u32 channels, struct npu_border b, const void *input, void *output)
{
    if (!input || !output || !supported(w, h, channels, b, 2, 0)) return 0;
    const uint8_t *src = input;
    uint8_t *dst = output;
    u32 x = w + b.left + b.right, y = h + b.top + b.bottom;
    u32 bytes = 2 * x * y * channels;
    if (!b.code) memset(dst, 0, bytes);
    else for (u32 i = 0; i < bytes; i += 2) memcpy(dst + i, &b.code, 2);

    /* Copy the intersection of the translated input and the output. */
    int left = b.left > 0 ? b.left : 0, end = b.left + (int)w;
    if (end > (int)x) end = x;
    if (end <= left) return 1;
    for (u32 c = 0; c < channels; c++)
        for (u32 row = 0; row < y; row++)
            if (row - b.top < h)
                memcpy(dst + 2 * ((c * y + row) * x + left),
                       src + 2 * ((c * h + row - b.top) * w + left - b.left), 2 * (end - left));
    return 1;
}
