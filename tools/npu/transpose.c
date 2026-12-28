#include "transpose.h"
#include <string.h>

static int supported(uint32_t rows, uint32_t cols)
{
    uint32_t features = rows == 8 ? cols : rows;
    return (rows == 8 || cols == 8) && features && features <= 176 && features % 16 == 0;
}

int npu_transpose_lower(uint32_t d[48], uint32_t rows, uint32_t cols, uint32_t sram_offset)
{
    if (!d || !supported(rows, cols)) return 0;
    const int load = rows == 8;
    const uint32_t plane = 2 * rows * cols;
    const uint32_t scratch = NPU_TRANSPOSE_SCRATCH;
    if (sram_offset % 256 || sram_offset < 96 * 1024 + (load ? 0 : scratch) ||
        sram_offset > 512 * 1024 - plane - (load ? scratch : 0)) return 0;

    memset(d, 0, 48 * sizeof(*d));
    d[0] = 1u << 31;
    d[1] = rows << 19 | cols << 6;
    d[3] = cols << 19 | rows << 6 | 8u; /* Exchange X and Y. */
    d[4] = 1;
    d[5] = 2; /* Bytes per element. */
    d[8] = plane << 16;
    d[16] = plane << 16 | 2 * cols;
    d[17] = 2 * rows;
    d[27] = 0x15000; /* Shared A733 engine mode. */
    d[31] = 2; /* NT mode. */

    /* External memory uses a linear row stride. Only the SRAM side
     * has a ring, in 64-byte units. The loader patches its end. */
    const uint32_t no_ring = 0x03ffffff;
    if (load) {
        d[9] = 2 * cols;
        d[18] = plane / 64;
        d[21] = no_ring;
        /* The linear-i16-per-row bounds imply a read scratch window
         * in 16-byte units and a write window in bytes. */
        d[13] = (sram_offset + plane) / 16;
        d[14] = d[13] + scratch / 16;
    } else {
        d[10] = 2 * rows;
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
    uint32_t rows = d[1] >> 19, cols = (d[1] >> 6) & 8191u;
    uint32_t src_stride = d[16] & 0xffffu, dst_stride = d[17];
    if (!supported(rows, cols) || d[5] != 2 || src_stride != 2 * cols ||
        dst_stride != 2 * rows || d[3] != (cols << 19 | rows << 6 | 8u)) return 0;
    const unsigned char *src = input;
    unsigned char *dst = output;
    for (uint32_t r = 0; r < rows; ++r)
        for (uint32_t c = 0; c < cols; ++c)
            memcpy(dst + c * dst_stride + 2 * r, src + r * src_stride + 2 * c, 2);
    return 1;
}
