#include "pad.h"
#include <string.h>

typedef uint32_t u32;
enum { KERNEL = 3, LINE = 64, CORES = 8 };

static u32 stream_bytes(u32 count)
{
    /* Count and taps each have eight payload bits. One prefix pair
     * per tap, a final run/literal pair, then two drain pairs. */
    u32 bits = 8 * (count + 1) + 6 * (count + 3) + 16;
    return (bits + 8 * LINE - 1) / (8 * LINE) * LINE;
}

u32 npu_pad_coeff_bytes(u32 channels)
{
    /* The count is an eight-bit payload. Each core starts on a new line. */
    if (!channels || channels > CORES * UINT8_MAX) return 0;
    u32 bytes = LINE;
    for (u32 c = 0; c < CORES && c < channels; ++c)
        bytes += stream_bytes((channels + CORES - 1 - c) / CORES);
    return bytes + ((6 * channels + LINE - 1) & ~(LINE - 1u));
}

static int supported(u32 w, u32 h, u32 channels, struct npu_border b)
{
    int64_t x = (int64_t)w + b.left + b.right, y = (int64_t)h + b.top + b.bottom;
    return npu_pad_coeff_bytes(channels) &&
           w && w <= 8191 && h && h <= 8191 && (uint64_t)2 * w * h * channels <= UINT32_MAX &&
           x > 0 && x <= 8191 && y > 0 && y <= 8191 && 2 * x * y * channels <= UINT32_MAX &&
           b.left >= -15 && b.left <= 16 && b.top >= -15 && b.top <= 16;
}

static void put(uint8_t *stream, u32 *at, u32 value, u32 bits)
{
    for (u32 i = 0; i < bits; ++i, ++*at)
        stream[*at / 8] |= ((value >> i) & 1) << (*at % 8);
}

static void identity(uint8_t *header, u32 channels)
{
    memset(header, 0, npu_pad_coeff_bytes(channels));
    header[0] = 1u << 4 | 1u << 1; /* Version one, 16-bit taps. */
    header[1] = 4; /* Two run entries, each (length minus one, code bits). */
    header[2] = KERNEL * KERNEL - 2; /* All taps after the first are zero. */
    header[3] = header[5] = 1;

    /* Rank unit values, runs, the reserved length and raw literals first.
     * Unused lengths complete the eight-entry codebook. */
    const uint8_t lengths[] = {1,0,8,7,4,5,6,3};
    for (unsigned i = 0; i < 8; i++)
        header[20 + i / 2] |= lengths[i] << (4 * (i % 2));

    /* Each core starts with (count, tap), then (run, tap) for
     * successive kernels. A literal zero fills the last odd lane.
     * Prefixes precede the corresponding payloads by two cycles. */
    enum { SMALL = 0, RUN = 1, LITERAL = 3, DRAIN = 4 };
    uint8_t *stream = header + LINE;
    for (u32 c = 0; c < CORES && c < channels; ++c) {
        u32 count = (channels + CORES - 1 - c) / CORES, at = 0;
        for (u32 i = 0; i <= count + 2; ++i) {
            put(stream, &at, i > count ? DRAIN : i ? RUN : SMALL, 3);
            put(stream, &at, i > count ? DRAIN : i == count ? LITERAL : SMALL, 3);
            if (i == 2) put(stream, &at, count, 8);
            if (i >= 2) put(stream, &at, i == count + 2 ? 0 : 1, i == count + 2 ? 16 : 8);
        }
        memcpy(header + 28 + 4 * c, &at, 4);
        stream += stream_bytes(count);
    }
    /* Each signed 48-bit bias compensates the NN's input offset. */
    for (u32 c = 0; c < channels; ++c)
        stream[6 * c] = 128;
}

int npu_pad_lower(u32 w, u32 h, u32 channels, struct npu_border b, u32 d[48], u32 *coeff, u32 *sram)
{
    if (!d || !coeff || !sram || !supported(w, h, channels, b)) return 0;
    const u32 x = w + b.left + b.right, y = h + b.top + b.bottom;
    const u32 in = 2 * w * h, out = 2 * x * y;
    /* A 3x3 tile needs two extra columns of input. Keep its rows
     * within 320 INT16 slots and its outputs within 512 accumulators
     * for the first two kernels per core when available. */
    const u32 per_core = (channels + CORES - 1) / CORES;
    const u32 tx = x < 126 ? x : 126; /* Leave two input columns in a 128-wide row. */
    u32 ty = 320 / (tx + 2);
    const u32 rows = 512 / ((per_core > 1 ? 2 : 1) * tx);
    if (ty > rows) ty = rows;
    if (ty > y) ty = y;
    /* Pack whole 16-value accumulator rows, balancing the kernels over
     * the fewest blocks as in linear.c. */
    u32 limit = 32 / ((tx * ty + 15) / 16);
    if (limit > 32 * 6 / 9) limit = 32 * 6 / 9;
    u32 blocks = (per_core + limit - 1) / limit;
    u32 block = (per_core + blocks - 1) / blocks;
    u32 image = 2 * (tx + 2) * ty * channels;
    if (image > in * channels) image = in * channels;
    /* The unit tap reads (u-left, v-top). Words 2, 4 and 18 split each
     * signed five-bit offset after bits two and three. The output extents determine
     * the trailing edges. Out-of-bounds reads use the code in word 15. */
    u32 dx = -b.left & 31, dy = -b.top & 31;
    memset(d, 0, 48 * sizeof *d);
    d[0] = 7u << 29 | block << 20 | 1u << 6 | KERNEL << 2 | 2;
    d[1] = h << 19 | w << 6;
    d[2] = (127u & 31) << 27 | (dy & 7) << 3 | (dx & 7);
    d[3] = y << 19 | x << 6 | 1u << 3;
    d[4] = ty << 25 | tx << 18 | (dy >> 3 & 1) << 17 | (dx >> 3 & 1) << 16 | 1u << 14 | channels;
    /* The kernel cache takes priority. As in depthwise.c, allow a
     * four-line burst at its end. Stream input if the image won't fit. */
    u32 cache = (npu_pad_coeff_bytes(channels) + 3 * LINE + 255) & ~255u;
    if (cache < 2560) cache = 2560;
    image = (image + 255) & ~255u;
    d[8] = out << 16 | 4;
    d[11] = 96 * 1024;
    if (d[11] + image + cache <= 512 * 1024) {
        d[8] |= 1;
        d[13] = d[11];
        d[11] += image;
        d[14] = d[11];
    }
    *sram = d[12] = d[11] + cache;
    d[15] = 3u << 28 | 7u << 19 | (u32)(uint16_t)b.code << 2; /* Unit multiplier, three INT16 formats. */
    d[16] = in << 16 | (2 * w);
    d[17] = 2 * x;
    d[18] = 1u << 28 | (dx >> 4) << 29 | (dy >> 4) << 30;
    d[21] = (1u << 26) - 1;
    d[19] = d[21] | ((in % LINE == 0) << 26) |
                    ((out % LINE == 0) << 27);
    d[22] = 1u << 17; /* Depthwise. */
    d[26] = (in >> 16) | (out & 0xffff0000u);
    d[27] = 1u << 21 | 0x15000;
    d[29] = 0x7f800000;
    d[30] = 0xff800000;
    d[31] = 1;
    d[35] = 1u << 26 | d[21];
    identity((uint8_t *)coeff, channels);
    return 1;
}

int npu_pad_evaluate(u32 w, u32 h, u32 channels, struct npu_border b, const void *input, void *output)
{
    if (!input || !output || !supported(w, h, channels, b)) return 0;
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
