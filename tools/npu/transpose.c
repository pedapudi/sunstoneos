#include "transpose.h"
#include <string.h>

enum { SRAM_BASE = 96 * 1024, SRAM_END = 512 * 1024, NO_RING = 0x03ffffff };

/* Keep the scratch pitch clear of the first bank of each 128-byte line.
 * The tensor strides stay packed. */
static uint32_t pitch(uint32_t features)
{
    return features >= 64 && features % 64 < 16 ? 2 * (features / 64 * 64 + 16) : 2 * features;
}

uint32_t npu_transpose_ring(uint32_t rows, uint32_t cols)
{
    if (!rows || !cols || rows > 8191 || cols > 8191) return 0;
    return (2 * rows * cols + 255) & ~255u;
}

unsigned npu_transpose_tiles(uint32_t rows, uint32_t cols, uint32_t scratch)
{
    uint32_t bytes = npu_transpose_ring(rows, cols);
    if (!bytes || scratch % 256 ||
        scratch < NPU_TRANSPOSE_SCRATCH || scratch > SRAM_END - SRAM_BASE ||
        bytes > SRAM_END - SRAM_BASE - scratch) return 0;

    /* Double-buffer whole pitched rows. A half-window can hold
     * three rows, for example, so eight rows take 3 + 3 + 2. */
    uint32_t per_tile = scratch / (2 * pitch(cols));
    if (per_tile) return (rows + per_tile - 1) / per_tile;
    /* A wider row needs consecutive column tiles. The half-window
     * ends on a 128-byte boundary, so reserve the last bank. */
    uint32_t width = scratch / 4 - 16;
    return rows * ((cols + width - 1) / width);
}

/* Limit a store tile to 1024 rows and 8192 INT16 values before
 * pitch padding. This keeps the same window as the eight-column
 * transpose as the width increases. */
unsigned npu_transpose_stores(uint32_t rows, uint32_t cols)
{
    if (!npu_transpose_ring(rows, cols)) return 0;
    uint32_t limit = 8192 / cols;
    if (limit > 1024) limit = 1024;
    return (rows + limit - 1) / limit;
}

uint32_t npu_transpose_scratch(uint32_t rows, uint32_t cols)
{
    unsigned tiles = npu_transpose_stores(rows, cols);
    if (!tiles) return 0;
    uint32_t width = pitch((rows + tiles - 1) / tiles);
    uint32_t bytes = (2 * cols * width + 255) & ~255u;
    return bytes < NPU_TRANSPOSE_SCRATCH ? NPU_TRANSPOSE_SCRATCH : bytes;
}

/* Loads finish before the NN and final stores. Reuse the stores' scratch
 * space for input tiles, up to the packed input ring size. This reduces
 * launches without increasing peak SRAM or depending on weight compression. */
uint32_t npu_projection_window(uint32_t rows, uint32_t inputs, uint32_t outputs)
{
    uint32_t ring = npu_transpose_ring(rows, inputs);
    uint32_t scratch = npu_transpose_scratch(outputs, rows);
    if (!ring || !scratch) return 0;
    if (ring < NPU_TRANSPOSE_SCRATCH) return NPU_TRANSPOSE_SCRATCH;
    return ring < scratch ? ring : scratch;
}

static void transpose(uint32_t *d, uint32_t rows, uint32_t cols,
                      uint32_t tile_rows, uint32_t tile_cols, uint32_t cell)
{
    /* Tiles retain the full tensor strides. Words 11 and 12 store
     * row pitch bits 16..27 followed by the high plane pitch bits. */
    const uint32_t plane = cell * rows * cols;
    const uint32_t src = cell * cols, dst = cell * rows;
    memset(d, 0, 48 * sizeof(*d));
    d[0] = 1u << 31;
    d[1] = tile_rows << 19 | tile_cols << 6;
    d[3] = tile_cols << 19 | tile_rows << 6 | 8u;
    d[4] = 1;
    d[5] = cell;
    d[8] = plane << 16;
    d[11] = (plane >> 16) << 12 | (src >> 16);
    d[12] = (plane >> 16) << 12 | (dst >> 16);
    d[16] = plane << 16 | (src & 65535);
    d[17] = dst & 65535;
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

int npu_transpose_heads(uint32_t d[48], uint32_t heads, uint32_t features,
                        uint32_t base, int store)
{
    /* Neither the plane pitch nor the external tensor includes the
     * padding of the two 16-byte-aligned scratch tiles. */
    if (!d || !heads || heads > 8191 || !features || features > 8192 / FRAMES) return 0;
    const uint32_t stride = (2 * features + 15) & ~15u;
    const uint32_t scratch = 2 * FRAMES * stride, plane = 2 * features * FRAMES;
    if (base % 256 || base < SRAM_BASE + scratch || base > SRAM_END ||
        heads > (SRAM_END - base) / plane) return 0;
    uint32_t rows = store ? features : FRAMES, cols = store ? FRAMES : features;
    transpose(d, rows, cols, rows, cols, 2);
    d[4] = heads;
    if (store) {
        d[10] = stride;
        d[19] = NO_RING;
        d[20] = heads * plane / 64;
        d[24] = base - scratch;
        d[25] = base;
        d[31] |= 3u << 11;
    } else {
        d[9] = stride;
        d[13] = (base - scratch) / 16;
        d[14] = base / 16;
        d[18] = heads * plane / 64;
        d[21] = NO_RING;
    }
    return 1;
}

/* Share the remainder among the leading tiles. */
static uint32_t split(uint32_t n, uint32_t tiles, uint32_t tile, uint32_t *first)
{
    uint32_t base = n / tiles, extra = n % tiles;
    *first = tile * base + (tile < extra ? tile : extra);
    return base + (tile < extra);
}

/* Each half of free SRAM holds two packed tiles, one plane at a
 * time. Both scratch pitches must fit in 16 bits. On this 32-bit
 * target NT sign-extends 28-bit row pitches and uses 28 unsigned
 * bits to step between planes. Tile dimensions use 13 bits. */
enum { WINDOW = (SRAM_END - SRAM_BASE) / 2, TILE_LIMIT = 8191 };

static uint32_t byte_grid(struct npu_byte_matrix m, uint32_t *across, uint32_t *down)
{
    if (!m.planes || !m.rows || !m.cols || !m.cell || m.cell > UINT16_MAX ||
        m.rows > ((1u << 27)-1) / m.cell || m.cols > ((1u << 27)-1) / m.cell ||
        (m.planes > 1 && m.rows > ((1u << 28)-1) / m.cols / m.cell) ||
        m.planes > UINT32_MAX / m.rows / m.cols / m.cell) return 0;
    uint32_t side = UINT16_MAX / m.cell;
    if (side > TILE_LIMIT) side = TILE_LIMIT;
    *across = (m.cols-1) / side + 1;
    uint32_t width = (m.cols-1) / *across + 1;
    uint32_t height = WINDOW / (2 * width * m.cell);
    if (height > side) height = side;
    *down = (m.rows-1) / height + 1;
    return *across * *down * ((m.planes-1) / TILE_LIMIT + 1);
}

uint32_t npu_transpose_byte_tiles(struct npu_byte_matrix m)
{
    uint32_t across, down;
    return byte_grid(m, &across, &down);
}

int npu_transpose_byte_tile(uint32_t d[48], struct npu_byte_matrix m,
                            uint32_t tile, uint32_t *src_offset, uint32_t *dst_offset)
{
    uint32_t across, down;
    if (!d || !src_offset || !dst_offset || tile >= byte_grid(m, &across, &down)) return 0;
    uint32_t first = tile / (across * down) * TILE_LIMIT;
    uint32_t row, col;
    uint32_t height = split(m.rows, down, tile / across % down, &row);
    uint32_t width = split(m.cols, across, tile % across, &col);
    *src_offset = ((first * m.rows + row) * m.cols + col) * m.cell;
    *dst_offset = ((first * m.cols + col) * m.rows + row) * m.cell;
    transpose(d, m.rows, m.cols, height, width, m.cell);
    d[4] = m.planes - first > TILE_LIMIT ? TILE_LIMIT : m.planes - first;
    d[9] = width * m.cell;
    d[10] = height * m.cell;
    read_window(d, SRAM_BASE, 0, WINDOW);
    d[19] = NO_RING;
    d[24] = SRAM_BASE + WINDOW;
    d[25] = SRAM_END;
    return 1;
}

int npu_transpose_load_tile(uint32_t d[48], uint32_t rows, uint32_t cols, uint32_t sram_offset,
                            uint32_t scratch, uint32_t tile, uint32_t *src_offset, uint32_t *dst_offset)
{
    uint32_t tiles = npu_transpose_tiles(rows, cols, scratch), bytes = npu_transpose_ring(rows, cols);
    if (!d || !src_offset || !dst_offset || tile >= tiles || sram_offset % 256 || sram_offset < SRAM_BASE ||
        sram_offset > SRAM_END - bytes - scratch) return 0;

    uint32_t across = 2 * pitch(cols) > scratch ? tiles / rows : 1;
    uint32_t row, col;
    uint32_t height = split(rows, tiles / across, tile / across, &row);
    uint32_t width = split(cols, across, tile % across, &col);
    *src_offset = 2 * (row * cols + col);
    *dst_offset = 2 * (col * rows + row);
    transpose(d, rows, cols, height, width, 2);
    d[9] = pitch(width);
    read_window(d, sram_offset, bytes, scratch);
    return 1;
}

int npu_transpose_sram(uint32_t d[48], uint32_t rows, uint32_t cols)
{
    uint32_t bytes = npu_transpose_ring(rows, cols);
    if (!d || !bytes || 2 * bytes > SRAM_END - SRAM_BASE) return 0;
    transpose(d, rows, cols, rows, cols, 2);
    d[18] = d[20] = bytes / 64;
    d[31] |= 3u << 11; /* Depend on the preceding SRAM producer. */
    return 1;
}

int npu_transpose_store_tile(uint32_t d[48], uint32_t rows, uint32_t cols, uint32_t sram_offset,
                             uint32_t tile, uint32_t *first_row)
{
    uint32_t scratch = npu_transpose_scratch(rows, cols), bytes = npu_transpose_ring(rows, cols);
    uint32_t tiles = npu_transpose_stores(rows, cols);
    if (!d || !first_row || tile >= tiles || sram_offset % 256 || sram_offset < SRAM_BASE + scratch ||
        bytes > SRAM_END || sram_offset > SRAM_END - bytes) return 0;

    uint32_t count = split(rows, tiles, tile, first_row);
    transpose(d, rows, cols, count, cols, 2);
    d[10] = pitch(count);
    d[19] = NO_RING;
    d[20] = bytes / 64;
    d[24] = sram_offset - scratch;
    d[25] = sram_offset;
    if (!tile) d[31] |= 3u << 11; /* Only the first store waits for the NN. */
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
        cols = src_stride / 2;
        if (!tile_cols || tile_cols > cols) return 0;
        uint32_t bytes = npu_transpose_ring(rows, cols);
        if (!bytes || bytes > SRAM_END - SRAM_BASE || !tile_rows || tile_rows > rows) return 0;
    }
    uint32_t plane = cell * rows * cols;
    if (src_stride != cell * cols || dst_stride != cell * rows || d[8] != plane << 16 ||
        d[16] >> 16 != (plane & 0xffff) || d[11] != (plane >> 16) << 12 ||
        d[12] != d[11] || d[3] != (tile_cols << 19 | tile_rows << 6 | 8u)) return 0;
    const unsigned char *src = input;
    unsigned char *dst = output;
    if (!d[4] || d[4] > (SRAM_END - SRAM_BASE) / plane) return 0;
    for (uint32_t p = 0; p < d[4]; ++p)
        for (uint32_t r = 0; r < rows; ++r)
            for (uint32_t c = 0; c < cols; ++c)
                memcpy(dst + p * plane + c * dst_stride + cell * r,
                       src + p * plane + r * src_stride + cell * c, cell);
    return 1;
}
