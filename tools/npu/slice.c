#include "slice.h"
#include "relative.h"
#include "transpose.h"
#include <string.h>

typedef uint32_t u32;
enum { SRAM_BASE = 96 * 1024, SRAM_END = 512 * 1024 };

/* Transpose a single column of blocks into a packed row. NT splits the
 * row and plane pitches between words 16-17, 8 and 11-12. */
static void tile(u32 *d, u32 planes, u32 rows, u32 bytes, u32 pitch, u32 src, u32 dst)
{
    /* A transposed column writes one row per plane. Plane strides
     * have 32 bits, row strides only 28. For a wide gap use the
     * actual row length so high row bits cannot corrupt the plane. */
    u32 row = dst < (1u << 28) ? dst : rows * bytes;
    memset(d, 0, 48 * sizeof *d);
    d[0] = 1u << 31;
    d[1] = rows << 19 | 1u << 6;
    d[3] = 1u << 19 | rows << 6 | 8u;
    d[4] = planes;
    d[5] = bytes;
    d[8] = dst << 16;
    d[11] = (src >> 16) << 12;
    d[12] = (dst >> 16) << 12 | (row >> 16);
    d[16] = src << 16 | pitch;
    d[17] = row & 0xffff;
    d[27] = 0x15000;
    d[31] = 2;
}

static void blocks(u32 *d, u32 planes, u32 rows, u32 bytes, u32 pitch)
{
    tile(d, planes, rows, bytes, pitch, rows * pitch, rows * bytes);
    d[18] = planes * rows * bytes / 64;
}

static void window(u32 *d, u32 start, u32 scratch)
{
    d[9] = d[5];
    d[13] = start / 16;
    d[14] = (start + scratch) / 16;
    d[21] = 0x03ffffff;
}

/* Read two packed tiles in alternation, with the same minimum
 * window for a head and a cropped half of a GLU input. */
static u32 read_window(u32 plane)
{
    return 2 * plane < NPU_TRANSPOSE_SCRATCH ? NPU_TRANSPOSE_SCRATCH : 2 * plane;
}

u32 npu_slice_half(u32 d[48], u32 rows, u32 bytes, u32 start)
{
    blocks(d, 1, rows, bytes, 2 * bytes);
    u32 scratch = read_window(rows * bytes);
    window(d, start, scratch);
    return start + scratch;
}

int npu_slice_load(u32 d[48], u32 heads, u32 rows, u32 cols, u32 offset)
{
    if (!d || !heads || heads > 8191 || !rows || rows > 8191 || !cols || cols > 8191 ||
        offset < SRAM_BASE || offset % 256 || offset >= SRAM_END) return 0;
    u32 plane = 2 * rows * cols;
    if (plane > UINT16_MAX || plane % 256) return 0;
    u32 end = offset + heads * plane;
    u32 scratch = read_window(plane);
    if (end + scratch > SRAM_END) return 0;
    blocks(d, heads, rows, 2 * cols, 2 * cols);
    window(d, end, scratch);
    return 1;
}

int npu_slice_shift(u32 d[48], u32 heads, u32 rows, u32 positions)
{
    if (!d || !heads || heads > 8191 || !rows || rows >= positions || positions > 8191 ||
        2 * rows * positions > UINT16_MAX) return 0;
    /* The first element for query r is at column rows-1-r. After the
     * initial offset, adjacent starts are positions-1 elements apart.
     * Copy one contiguous block per head, skipping the last element. */
    u32 pitch = 2 * rows * positions, bytes = pitch - 2 * rows;
    if ((heads * pitch) % 256 || (heads * bytes) % 256 ||
        heads * (pitch + bytes) > SRAM_END - SRAM_BASE) return 0;
    blocks(d, 1, heads, bytes, pitch);
    d[20] = heads * pitch / 64;
    d[31] |= 3u << 11;
    return 1;
}

void npu_slice_external(u32 d[48], u32 planes, u32 rows, u32 bytes, u32 pitch, u32 src, u32 dst)
{
    const u32 scratch = (SRAM_END - SRAM_BASE) / 2;
    tile(d, planes, rows, bytes, pitch, src, dst);
    window(d, SRAM_BASE, scratch);
    d[10] = rows * bytes;
    d[19] = d[21]; /* Both endpoints are external. */
    d[24] = SRAM_BASE + scratch;
    d[25] = SRAM_END;
}

void relative_slices(u32 heads, u32 frames, u32 d[3 * 48])
{
    /* Cropping the first row from [H,2T,T] leaves 2T-1 blocks per head.
     * Bisect that axis to double-buffer the longest tile in each SRAM
     * half. The last crop reads T columns from each row of [H,T,2T-1]. */
    const u32 bytes = 4 * frames, padded = 2 * frames * bytes;
    const u32 cropped = padded - bytes;
    for (u32 i = 0; i < 3; ++i, d += 48) {
        u32 rows = i == 1 ? frames - 1 : frames;
        u32 pitch = i == 2 ? 4 * (2 * frames - 1) : bytes;
        npu_slice_external(d, heads, rows, bytes, pitch, i == 2 ? cropped : padded,
                           i == 2 ? frames * bytes : cropped);
        if (i != 1) d[31] |= 3u << 11; /* Start a new slice. */
    }
}

int npu_slice_run(const u32 d[48], const void *input, void *output)
{
    if (!d || !input || !output) return 0;
    u32 rows = d[1] >> 19, pitch = d[16] & 0xffff, bytes = d[5], planes = d[4];
    if (!rows || !planes || planes > 8191 || !bytes || bytes > pitch ||
        rows * pitch > (SRAM_END - SRAM_BASE) / planes ||
        d[1] != (rows << 19 | 1u << 6) || d[3] != (1u << 19 | rows << 6 | 8u)) return 0;
    const unsigned char *src = input;
    unsigned char *dst = output;
    for (u32 i = 0; i < planes * rows; ++i)
        memcpy(dst + i * bytes, src + i * pitch, bytes);
    return 1;
}
