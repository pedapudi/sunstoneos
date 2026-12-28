#include "heads.h"
#include "transpose.h"
#include <string.h>

typedef uint32_t u32;
enum {
    ROWS = NPU_LINEAR_DFP_ROWS, C = 176, PLANE = 2 * ROWS * C,
    BASE = 96 * 1024, END = BASE + 8 * PLANE, INPUT = END - PLANE,
    FIRST = 29, FIRST_PATCH = 125, FIRST_STATE = 2928,
    QUERY = 1, KEY = 2, VALUE = 3
};

/* Q and V move one head per NT element. K transposes individual codes
 * to make frames contiguous. Tile only the frame axis, retaining full
 * plane strides and the original input ring for every transfer. */
static int store(u32 *d, u32 channels, u32 width, u32 rows, u32 first)
{
    if (!npu_transpose_sram(d, ROWS, channels)) return 0;
    u32 cols = channels / width;
    d[1] = rows << 19 | cols << 6;
    d[3] = cols << 19 | rows << 6 | 8u;
    d[5] = 2 * width;
    d[10] = rows * d[5];
    d[17] = ROWS * d[5];
    d[18] = 0;
    d[19] = 0x03ffffff; /* External destination has no SRAM ring. */
    /* Two write tiles for block stores. The scalar K schedule reserves
     * a 40 KiB write window immediately below its input ring. */
    d[25] = END - 2 * ROWS * channels;
    d[24] = d[25] - (width == 1 ? 40 * 1024 : 4 * rows * channels);
    if (!first) d[31] = 2;
    return 1;
}

u32 npu_heads_lower(u32 *descriptors, u32 *operations, u32 *patches, u32 *ranges,
                    const struct npu_linear *q, const struct npu_linear *v,
                    const struct npu_linear *k, u32 *coeff, u32 *coeff_range,
                    u32 start, u32 capacity)
{
    if (!descriptors || !operations || !patches || !ranges || !coeff || !coeff_range ||
        !q || !v || !k || start % 64 || start > capacity) return 0;
    const struct {
        const struct npu_linear *linear;
        u32 output, channels, width, tile;
    } pass[] = {{q, QUERY, 2*C, 44, 32}, {v, VALUE, C+4, 45, 64}, {k, KEY, C, 1, 32}};
    u32 index = FIRST, patch = FIRST_PATCH;
    for (u32 i = 0; i < 3; ++i) {
        const struct npu_linear *l = pass[i].linear;
        u32 n = pass[i].channels, rows = pass[i].tile, bytes = 2 * ROWS * n;
        if (l->rows != ROWS || l->inputs != C || l->outputs != n) return 0;

        /* Keep the normalized matrix live until K consumes it. Place
         * compressed kernels just below the transposed input ring. */
        u32 low = i == 2 ? BASE : BASE + PLANE, high = END - bytes;
        u32 *load = descriptors + 48 * index, *nn = load + 48, size;
        if (!npu_transpose_sram(load, ROWS, C) ||
            !npu_linear_dfp_lower(l, nn, (uint8_t *)coeff + start, capacity - start, &size, BASE) ||
            !npu_transpose_sram(nn + 48, n, ROWS)) return 0;
        if (i) load[31] = 2; /* Only Q waits for normalization. */
        u32 cache = nn[12] - nn[11];
        if (low + bytes + cache > INPUT) return 0;
        nn[11] = INPUT - cache;
        nn[12] = INPUT;
        u32 kernel = 5 + i;
        coeff_range[2 * kernel] = start;
        coeff_range[2 * kernel + 1] = size;
        start += size;

        const u32 src[] = {BASE, INPUT, low}, dst[] = {INPUT, low, high};
        for (u32 step = 0; step < 3 + ROWS / rows; ++step, ++index) {
            u32 external = step >= 3, first = external ? (step - 3) * rows : 0;
            /* Four layers per projection. Tile operations share the store
             * layer and its logical operation ID. */
            u32 owner = 11 + 4 * i + (external ? 3 : step);
            u32 count = external ? 4 : 5 + (step == 1);
            const u32 op[] = {step == 1 ? 2 : 8,index,owner,index+1,patch,count,0,owner+8};
            memcpy(operations + 8 * (index + 1), op, sizeof op);
            ranges[2 * (index + 1)] = FIRST_STATE + 32 * (index - FIRST);
            ranges[2 * (index + 1) + 1] = 32;

            u32 in = external ? high + 2 * first * n : src[step];
            u32 limit = external ? END : in + (step == 2 ? bytes : PLANE);
            u32 out = external ? 2 * first * pass[i].width : dst[step];
            const u32 last = UINT32_MAX;
            const u32 transfer[][7] = {
                {0,20,0,0,0,1}, {1,24,8,last,in}, {1,84,8,last,limit,1},
                {1,28,external ? 2 : 8,external ? pass[i].output : last,out},
                {1,76,8,last,out + (step ? bytes : PLANE),1}, {1,20,5,kernel,0,1}
            };
            if (external && !store(descriptors + 48 * index, n, pass[i].width, rows, !first)) return 0;
            memcpy(patches + 7 * patch, transfer, count * sizeof *transfer);
            patch += count;
        }
    }
    return start;
}

void npu_heads_states(u32 *states)
{
    const u32 run[] = {0x08010e4c,0x04b3e040,0x08010e5a,0x00451440,0x08010428,0,0x08010429,0};
    for (u32 i = FIRST; i < 48; ++i)
        memcpy(states + FIRST_STATE / 4 + 8 * (i - FIRST), run, sizeof run);
}
