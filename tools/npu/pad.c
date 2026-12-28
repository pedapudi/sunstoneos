#include "pad.h"
#include <string.h>

typedef uint32_t u32;
enum { KERNEL = 3, LINE = 64 };

static int supported(u32 w, u32 h, u32 channels)
{
    return w && w <= 14 && h && h <= 14 && channels && channels <= 8;
}

/* The two-lane coefficient decoder consumes the prefixes of one pair
 * and the payloads from two cycles earlier. See the byte codec in conv.c.
 * Here each small positive INT16 has an eight-bit low payload. */
static uint64_t pair(unsigned a, unsigned b)
{
    return a | (b << 3);
}

static void identity(uint8_t *header, u32 channels)
{
    memset(header, 0, (channels + 2) * LINE);
    header[0] = 1u << 4 | 1u << 1; /* Version one, 16-bit taps. */
    header[1] = 4; /* Two run entries, each (length minus one, code bits). */
    header[2] = KERNEL * KERNEL - 2; /* All taps after the first are zero. */
    header[3] = header[5] = 1;

    /* Rank unit values, runs, the reserved length and raw literals first.
     * Unused lengths complete the eight-entry codebook. */
    const uint8_t lengths[] = {1,0,8,7,4,5,6,3};
    for (unsigned i = 0; i < 8; i++)
        header[20 + i / 2] |= lengths[i] << (4 * (i % 2));

    /* One kernel, one unit tap, one run, then a literal zero to fill
     * the odd lane. Two drain pairs carry the odd-count flag. */
    enum { SMALL = 0, RUN = 1, LITERAL = 3, DRAIN = 4, COUNT = 1, TAP = 1 };
    const uint64_t stream = pair(SMALL, SMALL) | pair(RUN, LITERAL) << 6 |
                            pair(DRAIN, DRAIN) << 12 | COUNT << 18 | TAP << 26 |
                            pair(DRAIN, DRAIN) << 34;
    const u32 bits = 4 * 6 + 2 * 8 + 16;
    for (u32 c = 0; c < channels; c++) {
        memcpy(header + 28 + 4 * c, &bits, 4);
        memcpy(header + LINE * (1 + c), &stream, sizeof stream);
        /* Each signed 48-bit bias compensates the NN's input offset. */
        header[LINE * (1 + channels) + 6 * c] = 128 * TAP;
    }
}

int npu_pad_lower(u32 w, u32 h, u32 channels, u32 d[48], u32 *coeff, u32 *sram)
{
    if (!d || !coeff || !sram || !supported(w, h, channels)) return 0;
    const u32 x = w + 2, y = h + 2;
    const u32 in = 2 * w * h, out = 2 * x * y;
    /* Depthwise 3x3 with only the top left tap set. The two signed
     * four-bit input offsets are -1. Words 2 and 4 split each offset
     * after bit two. Out-of-bounds reads return the constant zero. */
    memset(d, 0, 48 * sizeof *d);
    d[0] = 7u << 29 | 1u << 20 | 1u << 6 | KERNEL << 2 | 2;
    d[1] = h << 19 | w << 6;
    d[2] = (127u & 31) << 27 | 7u << 3 | 7u;
    d[3] = y << 19 | x << 6 | 1u << 3;
    d[4] = y << 25 | x << 18 | 3u << 16 | 1u << 14 | channels;
    d[8] = out << 16 | 5; /* Full image and kernel caches. */
    d[13] = 96 * 1024;
    d[11] = d[14] = d[13] + ((in * channels + 255) & ~255u);
    *sram = d[12] = d[11] + 2560;
    d[15] = 3u << 28 | 7u << 19; /* Unit multiplier, three INT16 formats. */
    d[16] = in << 16 | (2 * w);
    d[17] = 2 * x;
    d[18] = 7u << 28;
    d[21] = (1u << 26) - 1;
    d[19] = d[21] | ((in * channels % LINE == 0) << 26) |
                    ((out * channels % LINE == 0) << 27);
    d[22] = 1u << 17; /* Depthwise. */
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
