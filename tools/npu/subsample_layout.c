#include "subsample_layout.h"
#include "transpose.h"
#include <string.h>

typedef uint32_t u32;
enum {
    C = 176, N = 128, BLOCK = C / 4, PLANE = 2 * C * N,
    BASE = 96 * 1024, END = 512 * 1024, LOW = BASE + PLANE, HIGH = END - PLANE,
    W = 41, H = 258, FOLD = 2 * W * H, PAD = 4 * FOLD,
    SECOND = 2 * C * N * 20, WORK = SECOND + 2 * C * (H - 1) * 40,
    TEMP = WORK - ((PAD + 63) & ~63), NO_RING = (1u << 26) - 1
};

/* Each INT16 kernel has one unit tap and eight zeros. The two-lane
 * decoder sees (count, tap), then (run, tap) until the final (run, 0).
 * Prefixes lead the payload by two cycles. The run's selector needs a
 * separate bit only in the one-channel dictionary. */
static void identity(u32 *out, u32 channels)
{
    u32 cores = channels == 1 ? 1 : 8, count = channels / cores;
    const uint8_t single[] = {1,8,7,0,4,5,6,2}, multi[] = {1,0,8,7,4,5,6,3};
    const uint8_t *rank = cores == 1 ? single : multi;
    uint8_t *header = (uint8_t *)out;
    memset(out, 0, cores == 1 ? SUBSAMPLE_PAD_BYTES : SUBSAMPLE_SHIFT_BYTES);
    header[0] = 0x12;
    header[1] = 4;
    header[2] = 8 - 1;
    header[3] = header[5] = 1;
    for (u32 i = 0; i < 8; ++i) header[20 + i/2] |= rank[i] << (4 * (i%2));

    uint8_t *stream = header + 64;
    u32 bit = 0;
    for (u32 i = 0; i <= count + 2; ++i) {
        u32 run = cores == 1 ? 3 : 1, literal = cores == 1 ? 7 : 3;
        u32 pair = i ? run : 0;
        if (i == count) pair |= literal << 3;
        if (i > count) pair = 4 | 4 << 3; /* Drain the odd lane. */
        for (u32 j = 0; j < 6; ++j, ++bit)
            stream[bit/8] |= ((pair >> j) & 1) << (bit%8);
        if (i < 2) continue;
        if (i == 2) {
            stream[bit/8] |= count << (bit%8);
            bit += 8;
        } else if (cores == 1) ++bit;
        if (i == count + 2) bit += 16;
        else {
            stream[bit/8] |= 1 << (bit%8);
            bit += 8;
        }
    }
    for (u32 i = 0; i < cores; ++i) {
        out[7+i] = bit;
        if (i) memcpy(stream + i*64, stream, 64);
    }
    /* Signed 48-bit biases cancel the input offset for the unit tap. */
    for (u32 i = 0; i < channels; ++i) stream[cores*64 + i*6] = 128;
}

/* Input dimensions and tile shape precede the stride-two reduction.
 * The projection uses a 20-wide kernel across all feature channels. */
static void nn(u32 *d, u32 inputs, u32 width, u32 height, u32 kernel, u32 block,
               u32 x, u32 y, u32 outputs, u32 tile, u32 shift, u32 downsample)
{
    d[0] = 7u << 29 | block << 20 | inputs << 6 | (kernel & 15) << 2 | 2;
    d[1] = height << 19 | width << 6;
    d[2] = (127u - shift) << 27;
    d[3] = y << 19 | x << 6 | 8;
    d[4] = tile << 25 | x << 18 | 1u << 14 | outputs;
    u32 stride = 2 * (x / downsample);
    d[8] = stride * (y / downsample) << 16;
    d[15] = 3u << 28 | 7u << 19;
    d[16] = (2 * width * height) << 16 | 2 * width;
    d[17] = stride;
    d[18] = 1u << 28;
    d[19] = d[21] = NO_RING;
    d[27] = 0x15000;
    d[29] = 0x7f800000;
    d[30] = 0xff800000;
    d[35] = 1u << 26 | NO_RING;
    d[31] = 0x7000;
}

static void kernels(u32 *d, u32 fold_bytes)
{
    /* Pad to an even number of pairs on both axes, then fold each
     * 2x2 neighbourhood into channels in the two following NT passes. */
    nn(d, 1,80,515,3,1, 82,516,1,3,0,1);
    d[2] |= 7;
    d[4] |= 1u << 16;
    d[8] |= 5;
    d[13] = BASE;
    d[11] = d[14] = BASE + 512;
    d[12] = d[11] + 2560;
    d[18] |= 1u << 29;
    d[22] = 1u << 17;
    d[26] = 1u << 16 | 1;
    d[27] |= 1u << 21;
    d[31] = 1;

    /* The fifth input plane is the second graph input. A 2x2 kernel
     * over the folded planes implements the first strided convolution. */
    d += 4*48;
    nn(d, 5,W,H,2,2, 40,H-1,C,6,14,1);
    d[2] |= 1u << 24; /* ReLU */
    d[8] |= 2u << 12 | 5;
    d[13] = BASE;
    d[11] = d[14] = BASE + 3072;
    d[12] = d[11] + ((fold_bytes + 192 + 255) & ~255u);
    d[31] |= 1u << 11;

    d += 48;
    nn(d, C,40,H-1,3,6, 40,2*N,C,4,13,2);
    d[2] |= 1u << 24 | 7;
    d[4] |= 1u << 16;
    d[8] |= 3u << 12 | 0x2c9; /* Streaming 3x3 cache mode. */
    d[13] = BASE;
    d[11] = d[14] = BASE + 0x15b00;
    d[12] = END;
    d[18] |= 1u << 29;
    d[19] |= 1u << 27;
    d[20] = 1u << 30;

    /* The projection writes Q0 into the low ring. Its input cache
     * holds one 16-frame tile above the streaming kernel cache. */
    d += 48;
    nn(d, C,20,N,20,6, 1,N,C,16,14,1);
    d[8] |= 1u << 12 | 0xbc9; /* Streaming 20x1 cache mode. */
    d[11] = LOW;
    d[13] = END - 16*20*C*2;
    d[12] = d[13] - 2560;
    d[14] = END;
    d[18] |= PLANE / 64;
    d[19] = 1u << 26;
    d[31] |= 1;

    /* Halve once more for Q-1 before storing in frame-major order. */
    d += 48;
    nn(d, 1,1,N,3,6, 1,N,C,64,1,1);
    d[8] |= 4;
    d[11] = LOW;
    d[12] = LOW + 2560;
    d[18] |= PLANE / 64;
    d[19] = d[21] = 0;
    d[20] = PLANE / 64;
    d[22] = 1u << 17;
    d[27] |= 1u << 21;
    d[31] |= 1;
}

static void nt(u32 *d, u32 planes, u32 rows, u32 cols, u32 cell)
{
    u32 bytes = rows * cols * cell;
    d[0] = 1u << 31 | (rows >> 13) << 6;
    d[1] = rows << 19 | cols << 6;
    d[3] = cols << 19 | (rows & 8191) << 6 | 8;
    d[4] = planes | (rows >> 13) << 18;
    d[5] = cell;
    d[8] = bytes << 16;
    d[9] = (cols * cell + 15) & ~15u;
    d[10] = (rows * cell + 15) & ~15u;
    d[11] = d[12] = (bytes >> 16) << 12;
    /* The external transposes split the SRAM workspace equally.
     * Read limits count 16-byte units and write limits count bytes. */
    d[13] = BASE / 16;
    d[14] = (BASE + END) / 32;
    d[16] = bytes << 16 | cols * cell;
    d[17] = rows * cell;
    d[19] = d[21] = NO_RING;
    d[24] = (BASE + END) / 2;
    d[25] = END;
    d[27] = 0x15000;
    d[31] = 2 | 3u << 11;
}

static int transfers(u32 *d)
{
    /* Swap row pairs with frequency pairs, then gather the four lanes
     * into planes. Append the external fifth plane as a row-sized copy. */
    nt(d + 48, H, 2, W, 4);
    d[48+10] = 8;
    nt(d + 96, 1, W*H, 4, 2);
    d[96+9] = 8;
    nt(d + 144, 1, H, 1, 2*W);
    d[144+9] = 2*W;
    d[144+10] = FOLD;
    d[144+31] = 2;

    /* Store 44 channels at a time. The tile only narrows the active
     * rectangle, preserving the full ring and destination row pitch. */
    for (u32 i = 0; i < C/BLOCK; ++i) {
        u32 *t = d + 48*(8+i);
        if (!npu_transpose_sram(t, C, N)) return 0;
        t[1] = BLOCK << 19 | N << 6;
        t[3] = N << 19 | BLOCK << 6 | 8;
        t[10] = BLOCK * 2;
        t[18] = 0;
        t[19] = NO_RING;
        t[24] = HIGH - 40*1024;
        t[25] = HIGH;
        if (i) t[31] = 2;
    }
    return 1;
}

int subsample_layout(u32 d[12*48], u32 operations[13*8], u32 patches[49*7],
                     u32 ranges[13*2], u32 states[100], u32 *coeff,
                     u32 coeff_range[5*2], u32 *sram, u32 *scratch)
{
    if (!d || !operations || !patches || !ranges || !states || !coeff ||
        !coeff_range || !sram || !scratch) return 0;
    u32 end = SUBSAMPLE_PAD_BYTES;
    for (u32 i = 1; i <= 3; ++i) {
        u32 size = coeff_range[2*i+1];
        if (coeff_range[2*i] != end || !size || size % 64 ||
            size > UINT32_MAX - end - SUBSAMPLE_SHIFT_BYTES) return 0;
        end += size;
    }
    if (coeff_range[3] > END - BASE - 3072 - 192) return 0;
    coeff_range[0] = 0;
    coeff_range[1] = SUBSAMPLE_PAD_BYTES;
    coeff_range[8] = end;
    coeff_range[9] = SUBSAMPLE_SHIFT_BYTES;
    identity(coeff, 1);
    identity(coeff + end/4, C);
    memset(d, 0, SUBSAMPLE_STEPS * 48 * sizeof *d);
    kernels(d, coeff_range[3]);
    if (!transfers(d)) return 0;
    *sram = END;
    *scratch = WORK + 1024; /* External workspace includes the SDK's 1 KiB tail. */

    const u32 last = UINT32_MAX;
    const u32 init[] = {0xffff,0xffff,last,0,0,1,0,last};
    const u32 setup[] = {0x0801028a,0x11,0x08010e13,2,0x08010e4e,0,0x08010e4f,0,0x08010e50,0};
    memcpy(operations, init, sizeof init);
    memcpy(states, setup, sizeof setup);
    memcpy(patches, (u32[7]){1,20,8,last}, 7 * sizeof *patches);
    ranges[0] = 0;
    ranges[1] = sizeof setup;
    u32 patch = 1, offset = sizeof setup;

    /* Live external buffers alternate from opposite ends of WORK.
     * The convolution output and the smaller NT temporary never overlap
     * in time. Kinds 1,2,3,8 address input, output, scratch and SRAM. */
    const u32 src[] = {0,0,TEMP,0,0,SECOND,0,BASE};
    const u32 dst[] = {0,TEMP,0,PAD,SECOND,0,BASE,HIGH};
    for (u32 i = 0; i < SUBSAMPLE_STEPS; ++i) {
        u32 nn_op = !i || (i >= 4 && i <= 7), store = i >= 8;
        u32 input = i == 0 || i == 3, from_ring = i >= 7, to_ring = i == 6 || i == 7;
        u32 in = store ? HIGH + (i-8)*BLOCK*N*2 : src[i];
        u32 out = store ? (i-8)*BLOCK*2 : dst[i];
        u32 first = patch;
        const u32 fields[][7] = {
            {0,20,0,0,0,1},
            {1,24,input ? 1 : from_ring ? 8 : 3,input ? i/3 : last,in},
            {1,84,8,last,store ? END : LOW,1},
            {1,28,store ? 2 : to_ring ? 8 : 3,store ? 0 : last,out},
            {1,76,8,last,out + PLANE,1},
            {1,20,5,i >= 4 ? i-3 : 0,0,1}
        };
        for (u32 j = 0; j < 6; ++j) {
            if ((j == 2 && !from_ring) || (j == 4 && !to_ring) || (j == 5 && !nn_op)) continue;
            memcpy(patches + 7*patch++, fields[j], sizeof fields[j]);
        }
        u32 layer = i <= 1 ? i : i < 7 ? i-1 : 6;
        const u32 op[] = {nn_op ? 2 : 8,i,layer,i+1,first,patch-first,0,store ? 8 : i};
        memcpy(operations + 8*(i+1), op, sizeof op);

        /* Batch the three learned stages and drain with the shift. */
        u32 more = i >= 4 && i <= 6;
        const u32 run[] = {0x08010e4c,0x0493e040,0x08010e5a,0x00451440,0x08010428,more,0x08010429,0};
        u32 bytes = more ? 24 : 32;
        ranges[2*i+2] = offset;
        ranges[2*i+3] = bytes;
        memcpy(states + offset/4, run, bytes);
        offset += bytes;
    }
    return offset == SUBSAMPLE_STATE_BYTES && patch == SUBSAMPLE_PATCHES;
}
