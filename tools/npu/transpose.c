#include "transpose.h"
#include <string.h>

/* Word 9 or 10 gives the scratch pitch. The 704-feature references
 * reserve an extra 32 bytes there. The tensor strides stay packed. */
static uint32_t pitch(uint32_t features)
{
    return 2 * features + (features == 704 ? 32 : 0);
}

unsigned npu_transpose_loads(uint32_t inputs)
{
    if (!inputs || inputs % 16 || (inputs > 176 && inputs != 704)) return 0;
    /* Keep two tiles in the 8 KiB read window. Split only along the
     * frame axis so each load reads a contiguous external submatrix. */
    unsigned loads = 1;
    while (2 * (8 / loads) * pitch(inputs) > NPU_TRANSPOSE_SCRATCH) loads *= 2;
    return loads;
}

uint32_t npu_transpose_scratch(uint32_t rows, uint32_t cols)
{
    if (rows == 8 && npu_transpose_loads(cols)) return NPU_TRANSPOSE_SCRATCH;
    if (cols != 8 || !rows || rows % 16 || (rows > 176 && rows != 352 && rows != 704)) return 0;
    /* The store uses one tile. Reserve both scratch planes. */
    uint32_t bytes = 2 * cols * pitch(rows);
    return bytes < NPU_TRANSPOSE_SCRATCH ? NPU_TRANSPOSE_SCRATCH : bytes;
}

int npu_transpose_lower(uint32_t d[48], uint32_t rows, uint32_t cols, uint32_t sram_offset)
{
    const uint32_t scratch = npu_transpose_scratch(rows, cols);
    if (!d || !scratch) return 0;
    const int load = rows == 8;
    const uint32_t plane = 2 * rows * cols;
    if (sram_offset % 256 || sram_offset < 96 * 1024 + (load ? 0 : scratch) ||
        sram_offset > 512 * 1024 - plane - (load ? scratch : 0)) return 0;

    /* Only the tile dimensions shrink for a split load. Both depth
     * strides and the SRAM ring still cover the full matrix. */
    const uint32_t tile = load ? rows / npu_transpose_loads(cols) : rows;
    memset(d, 0, 48 * sizeof(*d));
    d[0] = 1u << 31;
    d[1] = tile << 19 | cols << 6;
    d[3] = cols << 19 | tile << 6 | 8u;
    d[4] = 1;
    d[5] = 2;
    d[8] = plane << 16;
    d[16] = plane << 16 | 2 * cols;
    d[17] = 2 * rows;
    d[27] = 0x15000; /* Shared A733 engine mode. */
    d[31] = 2; /* NT mode. */

    /* Only the SRAM side has a ring, in 64-byte units. The loader
     * patches its end. Read windows count 16-byte units, writes bytes. */
    const uint32_t no_ring = 0x03ffffff;
    if (load) {
        d[9] = pitch(cols);
        d[18] = plane / 64;
        d[21] = no_ring;
        d[13] = (sram_offset + plane) / 16;
        d[14] = d[13] + scratch / 16;
    } else {
        d[10] = pitch(rows);
        d[19] = no_ring;
        d[20] = plane / 64;
        d[24] = sram_offset - scratch;
        d[25] = sram_offset;
        d[31] |= 3u << 11; /* Dependency mode following the NN pass. */
    }
    return 1;
}

int npu_transpose_run(const uint32_t d[48], const void *input, void *output)
{
    if (!d || !input || !output) return 0;
    uint32_t tile = d[1] >> 19, cols = (d[1] >> 6) & 8191u;
    uint32_t rows = tile * (cols == 8 ? 1 : npu_transpose_loads(cols));
    uint32_t src_stride = d[16] & 0xffffu, dst_stride = d[17];
    if (!npu_transpose_scratch(rows, cols) || d[5] != 2 || src_stride != 2 * cols ||
        dst_stride != 2 * rows || d[3] != (cols << 19 | tile << 6 | 8u)) return 0;
    const unsigned char *src = input;
    unsigned char *dst = output;
    for (uint32_t r = 0; r < rows; ++r)
        for (uint32_t c = 0; c < cols; ++c)
            memcpy(dst + c * dst_stride + 2 * r, src + r * src_stride + 2 * c, 2);
    return 1;
}
