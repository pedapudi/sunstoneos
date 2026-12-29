#include "heads.h"
#include "transpose.h"
#include <string.h>

typedef uint32_t u32;
enum {
    ROWS = NPU_LINEAR_DFP_ROWS, C = 176, PLANE = 2 * ROWS * C,
    BASE = 96 * 1024, END = BASE + 8 * PLANE, INPUT = END - PLANE,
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
                    u32 start, u32 capacity, struct npu_head_site site)
{
    if (!descriptors || !operations || !patches || !ranges || !coeff || !coeff_range ||
        !q || !v || !k || start % 64 || start > capacity) return 0;
    const struct {
        const struct npu_linear *linear;
        u32 output, channels, width, tile;
    } pass[] = {{q, QUERY, 2*C, 44, 32}, {v, VALUE, C+4, 45, 64}, {k, KEY, C, 1, 32}};
    u32 index = site.step, patch = site.patch;
    int direct = site.layout == NPU_ENCODER_NATIVE;
    for (u32 i = 0; i < 3; ++i) {
        const struct npu_linear *l = pass[i].linear;
        u32 n = pass[i].channels, rows = pass[i].tile, bytes = 2 * ROWS * n;
        if (l->rows != ROWS || l->inputs != C || l->outputs != n) return 0;

        /* In native order the normalized matrix is transposed once.
         * Keep it above the filter cache until all three passes finish. */
        u32 low = i == 2 ? BASE : BASE + PLANE, high = END - bytes;
        u32 first_step = direct && i ? 1 : 0;
        u32 *load = descriptors + 48 * index, *nn = load + 48 * (1 - first_step), size;
        if ((!first_step && !npu_transpose_sram(load, ROWS, C)) ||
            !npu_linear_dfp_lower(l, nn, (uint8_t *)coeff + start, capacity - start, &size, BASE, site.layout) ||
            (!direct && !npu_transpose_sram(nn + 48, n, ROWS))) return 0;
        if (!direct && i) load[31] = 2; /* Only Q waits for normalization. */
        u32 cache = nn[12] - nn[11];
        if (low + bytes + cache > INPUT) return 0;
        nn[11] = INPUT - cache;
        nn[12] = INPUT;
        u32 kernel = 5 + i;
        coeff_range[2 * kernel] = start;
        coeff_range[2 * kernel + 1] = size;
        start += size;

        /* NN produces [head,feature,frame]. Only Q and V need a
         * transpose on the way out. K already has its final order. */
        int key = direct && pass[i].output == KEY;
        if (key) {
            nn[18] &= ~0x03ffffffu;
            nn[19] = 0x03ffffff | (1u << 27); /* Aligned external output. */
        } else if (direct && !npu_transpose_heads(nn + 48, n / pass[i].width,
                                                  pass[i].width, low, 1)) return 0;
        const u32 src[] = {BASE, INPUT, low}, dst[] = {INPUT, low, high};
        u32 stop = direct ? (key ? 2 : 3) : 3 + ROWS / rows;
        for (u32 step = first_step; step < stop; ++step, ++index) {
            u32 external = direct ? key || step == 2 : step >= 3;
            u32 first = step >= 3 ? (step - 3) * rows : 0;
            u32 owner = site.layer + (direct ? index - site.step : 4 * i + (external ? 3 : step));
            u32 count = 5 + (step == 1) - external;
            const u32 op[] = {step == 1 ? 2 : 8,index,owner,index+1,patch,count,0,owner+8};
            memcpy(operations + 8 * (index + 1), op, sizeof op);
            ranges[2 * (index + 1)] = site.state_bytes + 32 * (index - site.step);
            ranges[2 * (index + 1) + 1] = 32;

            u32 in = step >= 3 ? high + 2 * first * n : src[step];
            u32 limit = step >= 3 ? END : in + (step == 2 ? bytes : PLANE);
            u32 out = external ? 2 * first * pass[i].width : dst[step];
            const u32 last = UINT32_MAX;
            u32 transfer[][7] = {
                {0,20,0,0,0,1}, {1,24,8,last,in}, {1,84,8,last,limit,1},
                {1,28,external ? 2 : 8,external ? pass[i].output : last,out},
                {1,76,8,last,out + (step ? bytes : PLANE),1}, {1,20,5,kernel,0,1}
            };
            if (key) memcpy(transfer[4], transfer[5], sizeof transfer[4]);
            if (step >= 3 && !store(descriptors + 48 * index, n, pass[i].width, rows, !first)) return 0;
            memcpy(patches + 7 * patch, transfer, count * sizeof *transfer);
            patch += count;
        }
    }
    return index - site.step == (direct ? NPU_HEAD_STEPS : NPU_HEAD_REFERENCE_STEPS) &&
           patch - site.patch == (direct ? NPU_HEAD_PATCHES : NPU_HEAD_REFERENCE_PATCHES) ? start : 0;
}

void npu_heads_states(u32 *states, u32 count)
{
    const u32 run[] = {0x08010e4c,0x04b3e040,0x08010e5a,0x00451440,0x08010428,0,0x08010429,0};
    for (u32 i = 0; i < count; ++i)
        memcpy(states + 8 * i, run, sizeof run);
}
