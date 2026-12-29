#include "transpose.h"
#include <string.h>

enum { SRAM_BASE = 96 * 1024, SRAM_END = 512 * 1024, NO_RING = 0x03ffffff };

/* NT scratch uses an extra 32 bytes on 128-byte pitch boundaries.
 * The tensor strides stay packed. */
static uint32_t pitch(uint32_t features)
{
    return 2 * features + (features % 64 ? 0 : 32);
}

static uint32_t ring(uint32_t rows, uint32_t cols)
{
    if (!rows || !cols || rows > 8191 || cols > 8191) return 0;
    return (2 * rows * cols + 255) & ~255u;
}

unsigned npu_transpose_tiles(uint32_t rows, uint32_t cols, uint32_t scratch)
{
    uint32_t bytes = ring(rows, cols);
    if (!bytes || cols % 16 || 2 * pitch(cols) > scratch || scratch % 256 ||
        scratch < NPU_TRANSPOSE_SCRATCH || scratch > SRAM_END - SRAM_BASE ||
        bytes > SRAM_END - SRAM_BASE - scratch) return 0;

    /* Divide along the frame axis until two of the largest tiles fit.
     * Each load then reads one contiguous external submatrix. */
    unsigned tiles = 1;
    while (2 * ((rows + tiles - 1) / tiles) * pitch(cols) > scratch) tiles *= 2;
    return tiles <= rows ? tiles : 0;
}

unsigned npu_transpose_loads(uint32_t inputs)
{
    return npu_transpose_tiles(8, inputs, NPU_TRANSPOSE_SCRATCH);
}

/* The SDK uses a 1024-row store window. Split wider outputs into
 * equal tiles, retaining the full window for their shared scratch. */
enum { STORE_ROWS = 1024 };

unsigned npu_transpose_stores(uint32_t outputs)
{
    if (!outputs || outputs % 16 || outputs > 2 * STORE_ROWS) return 0;
    return outputs > STORE_ROWS ? 2 : 1;
}

uint32_t npu_transpose_scratch(uint32_t rows, uint32_t cols)
{
    if (rows == 8 && npu_transpose_loads(cols)) return NPU_TRANSPOSE_SCRATCH;
    if (cols != 8 || !npu_transpose_stores(rows)) return 0;
    uint32_t bytes = 2 * cols * pitch(rows < STORE_ROWS ? rows : STORE_ROWS);
    return bytes < NPU_TRANSPOSE_SCRATCH ? NPU_TRANSPOSE_SCRATCH : bytes;
}

static void transpose(uint32_t *d, uint32_t rows, uint32_t cols,
                      uint32_t tile_rows, uint32_t tile_cols, uint32_t cell)
{
    /* Split loads retain the full plane and row strides. NT puts
     * the upper depth-stride bits in words 11 and 12, starting at bit 12. */
    const uint32_t plane = cell * rows * cols;
    memset(d, 0, 48 * sizeof(*d));
    d[0] = 1u << 31;
    d[1] = tile_rows << 19 | tile_cols << 6;
    d[3] = tile_cols << 19 | tile_rows << 6 | 8u;
    d[4] = 1;
    d[5] = cell;
    d[8] = plane << 16;
    d[11] = d[12] = (plane >> 16) << 12;
    d[16] = plane << 16 | cell * cols;
    d[17] = cell * rows;
    d[27] = 0x15000; /* Shared A733 engine mode. */
    d[31] = 2; /* NT mode. */
}

static void read_window(uint32_t *d, uint32_t sram_offset, uint32_t bytes, uint32_t scratch)
{
    d[13] = (sram_offset + bytes) / 16; /* Read windows count 16-byte units, writes bytes. */
    d[14] = d[13] + scratch / 16;
    d[18] = bytes / 64;
    d[21] = NO_RING;
}

enum { HEADS = 4, FRAMES = 128, HEAD_BYTES = 2 * 44,
       TILE_FRAMES = FRAMES * HEADS / NPU_TRANSPOSE_HEAD_TILES };

int npu_transpose_head_tile(uint32_t d[48], uint32_t sram_offset, uint32_t tile,
                            uint32_t *src_offset, uint32_t *dst_offset)
{
    const uint32_t bytes = HEADS * FRAMES * HEAD_BYTES;
    if (!d || !src_offset || !dst_offset || tile >= NPU_TRANSPOSE_HEAD_TILES ||
        sram_offset % 256 || sram_offset < SRAM_BASE ||
        sram_offset > SRAM_END - bytes - NPU_TRANSPOSE_SCRATCH) return 0;

    /* A cell holds one head vector. Bisect each head until two tiles
     * fit in the 8 KiB read window (32 frames per tile). */
    uint32_t first = tile * TILE_FRAMES;
    *src_offset = first * HEAD_BYTES;
    *dst_offset = (first % FRAMES * HEADS + first / FRAMES) * HEAD_BYTES;
    transpose(d, HEADS, FRAMES, 1, TILE_FRAMES, HEAD_BYTES);
    d[9] = TILE_FRAMES * HEAD_BYTES;
    read_window(d, sram_offset, bytes, NPU_TRANSPOSE_SCRATCH);
    return 1;
}

int npu_transpose_load_tile(uint32_t d[48], uint32_t rows, uint32_t cols, uint32_t sram_offset,
                            uint32_t scratch, uint32_t tile, uint32_t *first_row)
{
    uint32_t tiles = npu_transpose_tiles(rows, cols, scratch), bytes = ring(rows, cols);
    if (!d || !first_row || tile >= tiles || sram_offset % 256 || sram_offset < SRAM_BASE ||
        sram_offset > SRAM_END - bytes - scratch) return 0;

    /* Share the remainder among the leading tiles. */
    uint32_t base = rows / tiles, extra = rows % tiles;
    *first_row = tile * base + (tile < extra ? tile : extra);
    transpose(d, rows, cols, base + (tile < extra), cols, 2);
    d[9] = pitch(cols);
    read_window(d, sram_offset, bytes, scratch);
    return 1;
}

int npu_transpose_sram(uint32_t d[48], uint32_t rows, uint32_t cols)
{
    uint32_t bytes = ring(rows, cols);
    if (!d || !bytes || 2 * bytes > SRAM_END - SRAM_BASE) return 0;
    transpose(d, rows, cols, rows, cols, 2);
    d[18] = d[20] = bytes / 64;
    d[31] |= 3u << 11; /* Depend on the preceding SRAM producer. */
    return 1;
}

int npu_transpose_lower(uint32_t d[48], uint32_t rows, uint32_t cols, uint32_t sram_offset)
{
    if (rows == 8) {
        uint32_t first;
        return npu_transpose_load_tile(d, rows, cols, sram_offset, NPU_TRANSPOSE_SCRATCH, 0, &first);
    }
    uint32_t scratch = npu_transpose_scratch(rows, cols), bytes = ring(rows, cols);
    if (!d || !scratch || sram_offset % 256 || sram_offset < SRAM_BASE + scratch ||
        sram_offset > SRAM_END - bytes) return 0;

    uint32_t tile = rows / npu_transpose_stores(rows);
    transpose(d, rows, cols, tile, cols, 2);
    d[10] = pitch(tile);
    d[19] = NO_RING;
    d[20] = bytes / 64;
    d[24] = sram_offset - scratch;
    d[25] = sram_offset;
    d[31] |= 3u << 11;
    return 1;
}

int npu_transpose_run(const uint32_t d[48], const void *input, void *output)
{
    if (!d || !input || !output) return 0;
    uint32_t tile_rows = d[1] >> 19, tile_cols = (d[1] >> 6) & 8191u;
    /* The strides describe the full matrix even when both axes split. */
    uint32_t src_stride = d[16] & 0xffffu, dst_stride = d[17], cell = d[5];
    uint32_t rows, cols;
    if (cell == HEAD_BYTES && tile_rows == 1 && tile_cols == TILE_FRAMES) {
        rows = HEADS;
        cols = FRAMES;
    } else {
        if (cell != 2) return 0;
        rows = dst_stride / 2;
        cols = tile_cols;
        uint32_t bytes = ring(rows, cols);
        if (!bytes || bytes > SRAM_END - SRAM_BASE || !tile_rows || tile_rows > rows) return 0;
    }
    uint32_t plane = cell * rows * cols;
    if (src_stride != cell * cols || dst_stride != cell * rows || d[8] != plane << 16 ||
        d[16] >> 16 != (plane & 0xffff) || d[11] != (plane >> 16) << 12 ||
        d[12] != d[11] || d[3] != (tile_cols << 19 | tile_rows << 6 | 8u)) return 0;
    const unsigned char *src = input;
    unsigned char *dst = output;
    for (uint32_t r = 0; r < rows; ++r)
        for (uint32_t c = 0; c < cols; ++c)
            memcpy(dst + c * dst_stride + cell * r, src + r * src_stride + cell * c, cell);
    return 1;
}
