/* SPDX-License-Identifier: MIT */
#include "pco/usclib/libcl.h"

enum {
    TILE = 16, DEPTH_TILE = 8, HALF_TILE = DEPTH_TILE / 2,
    /* Align the largest full-range int32 sum to the cooperative tile. */
    CHUNK_DEPTH = (0x7fffffff / (32768 * 128)) / DEPTH_TILE * DEPTH_TILE,
    SUMS_OFFSET = 131072,
};

struct operand_tile {
    uint weight[2 * TILE];
    uint2 activation[2 * TILE];
};

static inline int word_half(uint word, uint index)
{
    return (int)(word << (index ? 0 : 16)) >> 16;
}

static inline int4 weight_byte(uint4 word, uint index)
{
    return as_int4(word << (24 - 8 * index)) >> 24;
}

static inline int4 dot_four(int4 sum, uint2 activation, uint4 weight)
{
    sum += word_half(activation.x, 0) * weight_byte(weight, 0);
    sum += word_half(activation.x, 1) * weight_byte(weight, 1);
    sum += word_half(activation.y, 0) * weight_byte(weight, 2);
    return sum + word_half(activation.y, 1) * weight_byte(weight, 3);
}

static inline void write_row(uint2 output, uint base, uint channel, uint channels,
                             uint wide, uint tag, uint4 low, int4 upper)
{
    const uint4 carry = as_uint4((as_uint4(upper) << 8) > low) & 1u;
    const uint4 high = as_uint4(upper >> 24) + carry;
    #pragma unroll
    for (uint c = 0; c < 4; ++c) {
        uint at = SUMS_OFFSET + ((base + channel + c) << (2 + wide));
        uint2 dest = nir_uadd64_32(output.x, output.y, channel + c < channels ? at : tag);
        if (wide && channel + c < channels)
            nir_dma_st_pco(1, dest, low[c], high[c]);
        else
            nir_dma_st_pco(1, dest, low[c]);
    }
}

KERNEL2D(4, 8)
cs_linear_tiled_common(void)
{
    uint2 args = (uint2)(nir_load_vtxin_pco(1, 0), nir_load_vtxin_pco(1, 1));
    uint2 output = (uint2)(nir_load_vtxin_pco(1, 2), nir_load_vtxin_pco(1, 3));
    uint4 model = nir_dma_ld_pco(4, args);
    uint4 input = nir_dma_ld_pco(4, nir_uadd64_32(args.x, args.y, 16));
    uint4 shape = nir_dma_ld_pco(4, nir_uadd64_32(args.x, args.y, 32));
    uint k = shape.x & 0xffffu, channels = shape.x >> 16, rows = shape.y;
    uint stride = shape.z & 0xffffu, input_stride = shape.z >> 16;
    uint gx = get_group_id(0), gy = get_group_id(1), gz = get_group_id(2);
    uint lx = get_local_id(0), ly = get_local_id(1), lane = ly * 4 + lx;
    uint first_channel = lx * 4, first_row = ly * 2;
    uint offset = nir_dma_ld_pco(1, nir_uadd64_32(args.x, args.y, 48 + 4 * gz));
    uint2 weights = offset >> 31 ? model.zw : model.xy;
    uint element = lane & (TILE - 1);
    uint lane_half = lane / TILE;
    uint common_index = 2 * element + lane_half;
    uint channel = min(gx * TILE + element, channels - 1);
    uint row = min(gy * TILE + element, rows - 1);
    uint2 wp = nir_uadd64_32(weights.x, weights.y, (offset & 0x7fffffff) + channel * stride + lane_half * HALF_TILE);
    uint2 xp = nir_uadd64_32(input.x, input.y, row * input_stride + 2 * lane_half * HALF_TILE);

    __local struct operand_tile tile;
    uint4 lo0 = (uint4)0, lo1 = (uint4)0;
    int4 up0 = (int4)0, up1 = (int4)0;
    for (uint chunk = 0; chunk < k; chunk += CHUNK_DEPTH) {
        int4 sum0 = (int4)0, sum1 = (int4)0;
        uint end = min(k, chunk + CHUNK_DEPTH);
        for (uint depth = chunk; depth < end; depth += DEPTH_TILE) {
            uint weight = nir_dma_ld_pco(1, nir_uadd64_32(wp.x, wp.y, depth));
            uint2 activation = nir_dma_ld_pco(2, nir_uadd64_32(xp.x, xp.y, 2 * depth));
            tile.weight[common_index] = weight;
            tile.activation[common_index] = activation;
            barrier(CLK_LOCAL_MEM_FENCE);

            #pragma unroll
            for (uint half_tile = 0; half_tile < 2; ++half_tile) {
                uint at = 2 * first_channel + half_tile;
                uint4 w = (uint4)(tile.weight[at], tile.weight[at + 2],
                                  tile.weight[at + 4], tile.weight[at + 6]);
                sum0 = dot_four(sum0, tile.activation[2 * first_row + half_tile], w);
                sum1 = dot_four(sum1, tile.activation[2 * (first_row + 1) + half_tile], w);
            }
            barrier(CLK_LOCAL_MEM_FENCE);
        }

        lo0 += as_uint4(sum0);
        lo1 += as_uint4(sum1);
        up0 += sum0 >> 8;
        up1 += sum1 >> 8;
    }

    uint groups_x = (channels + TILE - 1) / TILE, groups_y = (rows + TILE - 1) / TILE;
    uint tags = input.z * groups_x * groups_y * 32;
    uint tag = SUMS_OFFSET - 4 * tags + 4 * (((gz * groups_y + gy) * groups_x + gx) * 32 + lane);
    /* At K = 512 a full-range dot product can reach +2^31. */
    uint wide = k >= 512;
    uint row_base = gy * TILE + first_row, col = gx * TILE + first_channel;
    uint base = (gz * rows + row_base) * channels;
    if (row_base < rows)
        write_row(output, base, col, channels, wide, tag, lo0, up0);
    if (row_base + 1 < rows)
        write_row(output, base + channels, col, channels, wide, tag, lo1, up1);
    nir_dma_st_pco(0, nir_uadd64_32(output.x, output.y, tag), shape.w);
}
