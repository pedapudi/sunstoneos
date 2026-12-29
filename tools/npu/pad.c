#include "pad.h"
#include <string.h>

typedef uint32_t u32;
enum { KERNEL = 3, LINE = 64, CORES = 8 };

static u32 stream_bits(u32 count)
{
    /* Count and taps each have eight payload bits. One prefix pair
     * per tap, a final run/literal pair, then two drain pairs. */
    return 8 * (count + 1) + 6 * (count + 3) + 16;
}

u32 npu_pad_coeff_bytes(u32 channels)
{
    if (!channels || channels > 0x3fff || stream_bits((channels + CORES - 1) / CORES) > LINE * 8)
        return 0;
    u32 cores = channels < CORES ? channels : CORES;
    return LINE * (1 + cores) + ((6 * channels + LINE - 1) & ~(LINE - 1u));
}

static int supported(u32 w, u32 h, u32 channels)
{
    return w && w <= 8191 - 2 && h && h <= 8191 - 2 && npu_pad_coeff_bytes(channels) &&
           (uint64_t)2 * (w + 2) * (h + 2) * channels <= UINT32_MAX;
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
    u32 cores = channels < CORES ? channels : CORES;
    for (u32 c = 0; c < cores; ++c) {
        u32 count = (channels + CORES - 1 - c) / CORES, at = 0;
        uint8_t *stream = header + LINE * (1 + c);
        for (u32 i = 0; i <= count + 2; ++i) {
            put(stream, &at, i > count ? DRAIN : i ? RUN : SMALL, 3);
            put(stream, &at, i > count ? DRAIN : i == count ? LITERAL : SMALL, 3);
            if (i == 2) put(stream, &at, count, 8);
            if (i >= 2) put(stream, &at, i == count + 2 ? 0 : 1, i == count + 2 ? 16 : 8);
        }
        memcpy(header + 28 + 4 * c, &at, 4);
    }
    /* Each signed 48-bit bias compensates the NN's input offset. */
    for (u32 c = 0; c < channels; ++c)
        header[LINE * (1 + cores) + 6 * c] = 128;
}

int npu_pad_lower(u32 w, u32 h, u32 channels, u32 d[48], u32 *coeff, u32 *sram)
{
    if (!d || !coeff || !sram || !supported(w, h, channels)) return 0;
    const u32 x = w + 2, y = h + 2;
    const u32 in = 2 * w * h, out = 2 * x * y;
    /* A 3x3 tile needs two extra columns of input. Keep its rows
     * within 320 INT16 slots and its outputs within 512 accumulators
     * across one or two simultaneous kernels per core. */
    const u32 block = channels > CORES ? 2 : 1;
    const u32 tx = x < 126 ? x : 126; /* Leave two input columns in a 128-wide row. */
    u32 ty = 320 / (tx + 2);
    const u32 rows = 512 / (block * tx);
    if (ty > rows) ty = rows;
    if (ty > y) ty = y;
    u32 image = 2 * (tx + 2) * ty * channels;
    if (image > in * channels) image = in * channels;
    /* Depthwise 3x3 with only the top left tap set. The two signed
     * four-bit input offsets are -1. Words 2 and 4 split each offset
     * after bit two. Out-of-bounds reads return the constant zero. */
    memset(d, 0, 48 * sizeof *d);
    d[0] = 7u << 29 | block << 20 | 1u << 6 | KERNEL << 2 | 2;
    d[1] = h << 19 | w << 6;
    d[2] = (127u & 31) << 27 | 7u << 3 | 7u;
    d[3] = y << 19 | x << 6 | 1u << 3;
    d[4] = ty << 25 | tx << 18 | 3u << 16 | 1u << 14 | channels;
    d[8] = out << 16 | 5; /* Image and kernel caches. */
    d[13] = 96 * 1024;
    d[11] = d[14] = d[13] + ((image + 255) & ~255u);
    *sram = d[12] = d[11] + 2560;
    d[15] = 3u << 28 | 7u << 19; /* Unit multiplier, three INT16 formats. */
    d[16] = in << 16 | (2 * w);
    d[17] = 2 * x;
    d[18] = 7u << 28;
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

int npu_pad_evaluate(u32 w, u32 h, u32 channels, const void *input, void *output)
{
    if (!input || !output || !supported(w, h, channels)) return 0;
    const uint8_t *src = input;
    uint8_t *dst = output;
    const u32 pitch = 2 * (w + 2);
    memset(dst, 0, channels * (h + 2) * pitch);
    for (u32 c = 0; c < channels; c++)
        for (u32 row = 0; row < h; row++)
            memcpy(dst + (c * (h + 2) + row + 1) * pitch + 2,
                   src + (c * h + row) * 2 * w, 2 * w);
    return 1;
}
