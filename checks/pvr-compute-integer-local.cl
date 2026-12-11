/* SPDX-License-Identifier: MIT */
#include "pco/usclib/libcl.h"

enum {
    DEPTH = 1024,
    CHANNELS = 128,
    ROWS = 128,
    TILE_CHANNELS = 16,
    TILE_ROWS = 32,
    DEPTH_TILE = 4,
    ROWS_PER_LANE = 4,
    CHANNELS_PER_LANE = 4,
    /* Keep full-range int16 × int8 inner sums in int32, in whole tiles. */
    CHUNK_DEPTH = (0x7fffffff / (32768 * 128)) / DEPTH_TILE * DEPTH_TILE,
    SUMS_OFFSET = 65536,
    TAGS_OFFSET = SUMS_OFFSET - ROWS * CHANNELS / (ROWS_PER_LANE * CHANNELS_PER_LANE) * 4,
};

struct operand_tile {
    uint2 activation[TILE_ROWS];
    uint weight[TILE_CHANNELS];
};

static inline void accumulate_chunk(__local struct operand_tile *tile,
                                    uint2 weights, uint2 activations,
                                    uint tile_channel, uint tile_row,
                                    uint local_x, uint local_y,
                                    uint first, __private int4 *sums)
{
    uint lane = local_y * (TILE_CHANNELS / CHANNELS_PER_LANE) + local_x;
    uint activation_base = (tile_row + lane) * (DEPTH * 2);
    uint weight_base = (tile_channel + lane) * DEPTH;
    uint first_channel = local_x * CHANNELS_PER_LANE;
    uint first_row = local_y * ROWS_PER_LANE;

    #pragma unroll
    for (uint row = 0; row < ROWS_PER_LANE; ++row)
        sums[row] = (int4)(0);

    #pragma unroll 1
    for (uint depth = first; depth < min((uint)DEPTH, first + CHUNK_DEPTH); depth += DEPTH_TILE) {
        tile->activation[lane] = nir_dma_ld_pco(2,
            nir_uadd64_32(activations.x, activations.y, activation_base + depth * 2));
        if (lane < TILE_CHANNELS)
            tile->weight[lane] = nir_dma_ld_pco(1,
                nir_uadd64_32(weights.x, weights.y, weight_base + depth));
        barrier(CLK_LOCAL_MEM_FENCE);

        uint4 w = (uint4)(tile->weight[first_channel],
                          tile->weight[first_channel + 1],
                          tile->weight[first_channel + 2],
                          tile->weight[first_channel + 3]);
        int4 w0 = as_int4(w << 24) >> 24;
        int4 w1 = as_int4(w << 16) >> 24;
        int4 w2 = as_int4(w << 8) >> 24;
        int4 w3 = as_int4(w) >> 24;
        #pragma unroll
        for (uint row = 0; row < ROWS_PER_LANE; ++row) {
            uint2 a = tile->activation[first_row + row];
            int4 sum = sums[row];
            sum += (as_int(a.x << 16) >> 16) * w0;
            sum += (as_int(a.x) >> 16) * w1;
            sum += (as_int(a.y << 16) >> 16) * w2;
            sum += (as_int(a.y) >> 16) * w3;
            sums[row] = sum;
        }

        barrier(CLK_LOCAL_MEM_FENCE);
    }
}

KERNEL2D(4, 8)
cs_integer_local_common(void)
{
    /* apps/gpu-throughput supplies the fixed 128 x 128 x 1024 shape and
     * densely packed inputs. The workgroup grid is exactly 8 x 4. */
    uint2 args = (uint2)(nir_load_vtxin_pco(1, 0), nir_load_vtxin_pco(1, 1));
    uint2 output = (uint2)(nir_load_vtxin_pco(1, 2), nir_load_vtxin_pco(1, 3));
    uint4 pointers = nir_dma_ld_pco(4, args);
    uint2 weights = pointers.xy;
    uint2 activations = pointers.zw;
    uint gx = get_group_id(0);
    uint gy = get_group_id(1);
    uint local_x = get_local_id(0);
    uint local_y = get_local_id(1);
    uint tile_channel = gx * TILE_CHANNELS;
    uint tile_row = gy * TILE_ROWS;

    __local struct operand_tile tile;
    uint4 low[ROWS_PER_LANE];
    int4 upper[ROWS_PER_LANE];
    #pragma unroll
    for (uint r = 0; r < ROWS_PER_LANE; ++r) {
        low[r] = (uint4)0;
        upper[r] = (int4)0;
    }
    #pragma unroll 1
    for (uint chunk = 0; chunk < DEPTH; chunk += CHUNK_DEPTH) {
        int4 partial[ROWS_PER_LANE];
        accumulate_chunk(&tile, weights, activations, tile_channel, tile_row,
                         local_x, local_y, chunk, partial);
        #pragma unroll
        for (uint r = 0; r < ROWS_PER_LANE; ++r) {
            low[r] += as_uint4(partial[r]);
            upper[r] += partial[r] >> 8;
        }
    }

    uint row_base = tile_row + local_y * ROWS_PER_LANE;
    uint channel_base = tile_channel + local_x * CHANNELS_PER_LANE;
    #pragma unroll
    for (uint row = 0; row < ROWS_PER_LANE; ++row) {
        const uint4 carry = as_uint4((as_uint4(upper[row]) << 8) > low[row]) & 1u;
        const uint4 high = as_uint4(upper[row] >> 24) + carry;
        #pragma unroll
        for (uint channel = 0; channel < CHANNELS_PER_LANE; ++channel) {
            uint index = (row_base + row) * CHANNELS + channel_base + channel;
            uint2 dest = nir_uadd64_32(output.x, output.y, SUMS_OFFSET + 8 * index);
            nir_dma_st_pco(1, dest, low[row][channel], high[channel]);
        }
    }

    uint tag = nir_dma_ld_pco(1, nir_uadd64_32(args.x, args.y, 28));
    uint lane = local_y * (TILE_CHANNELS / CHANNELS_PER_LANE) + local_x;
    uint index = (gy * (CHANNELS / TILE_CHANNELS) + gx) * TILE_ROWS + lane;
    nir_dma_st_pco(1, nir_uadd64_32(output.x, output.y, TAGS_OFFSET + 4 * index), tag);
}
