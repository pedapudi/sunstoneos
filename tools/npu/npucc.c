/* Directory format and command fields are described in docs/nbg-directory.md
 * and docs/hardware/npu-command-formats.md. No templates read from binaries. */
#include "npucc.h"
#include "sp.h"
#include "nbg_model.h"
#include <string.h>

#if !defined(__BYTE_ORDER__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error The A733 wire writer requires little-endian words
#endif

typedef uint32_t u32;
enum { HEADER = 15, ENTRY = 11, ACT_BYTES = (1024 + 3) * 4, SRAM_BASE = 96 * 1024 };
struct writer { u32 *base, *entry, *next; };

/* Each record is word sized. The only stricter alignment is the coefficient
 * block, already aligned for the one-input, 13-section directory. */
static u32 *section(struct writer *w, enum nbg_section_id id, u32 bytes, u32 stride)
{
    u32 *p = w->next;
    w->entry[0] = id + 1;
    w->entry[1] = (u32)(p - w->base) * 4;
    w->entry[3] = bytes;
    w->entry[7] = id == NBG_COEFF ? 64 : 0;
    w->entry[8] = stride;
    w->entry += ENTRY;
    w->next += bytes / 4;
    return p;
}

static u32 crc32(const void *data, size_t bytes)
{
    const unsigned char *s = data;
    u32 crc = UINT32_MAX;
    while (bytes--) {
        crc ^= *s++;
        for (int i = 0; i < 8; ++i)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

/* One sign bit, five exponent bits and fifteen fraction bits. The grid
 * samples the four most significant fraction bits. Clamp the reserved top
 * exponent to the largest finite value and flush denormals. Negative inputs
 * map to signed zero. The final three parameters and alignment follow the
 * observed equal-scale activation profile. */
static void relu_table(u32 *table)
{
    for (u32 i = 0; i < 512; ++i) {
        u32 exponent = (i >> 4) ^ 16u;
        u32 fraction = (i & 15u) << 11;
        table[i] = exponent == 0 ? 0 : exponent == 31 ? (31u << 15) - 1
                                                         : (exponent << 15) | fraction;
        table[i + 512] = 1u << 20;
    }
    table[1024] = 0x35000000; /* 2^-21 in binary32 */
}

static void tensor(u32 *p, u32 cols, u32 rows, u32 channels, u32 scale, u32 zero,
                   const char *name)
{
    const u32 dims[] = {channels ? 4 : 2,cols,rows,channels ? channels : 1,1,1,1};
    memcpy(p, dims, sizeof dims);
    p[7] = channels ? 2 : scale ? 5 : 1;  /* UINT8, INT16 or FLOAT16 */
    p[9] = channels ? 2 : scale ? 1 : 0;
    p[10] = scale ? scale : 0x3f800000;
    p[11] = zero;
    strcpy((char *)(p + 12), name);
}

/* A whole intermediate lives from the producer store to the consumer
 * read. Ring ends use 64-byte units, the second input size uses 32.
 * Place the image cache beyond the ring. Both passes can reuse it. */
static u32 intermediate(u32 *src, u32 *dst, u32 bytes, int rhs, int mul)
{
    if (bytes > 512 * 1024 - src[14]) return 0;
    src[13] += bytes;
    src[14] += bytes;
    src[18] |= bytes / 64;
    src[19] &= 1u << 26; /* Keep the external input alignment bit. */
    dst[31] |= 15u << 11; /* Dependency mode seen on the second pass. */
    if (rhs) {
        dst[13] += bytes;
        dst[14] += bytes;
        dst[33] = bytes / 32;
        dst[35] = 17u << 26;
        if (mul) {
            /* Q13 x Q12 -> Q11. The multiplier and pre-scale clamps
             * are half those of Q12 output. */
            dst[2] -= 1u << 27;
            dst[29] -= 1u << 23;
            dst[30] -= 1u << 23;
        } else {
            dst[23] = 127u << 25; /* Q12 second input already in output units. */
            dst[27] &= ~(1u << 31);
        }
    } else {
        /* First operand comes directly from SRAM as signed Q12. The
         * second plane is binary16, scaled by 2^12 as in ordinary Add. */
        dst[1] &= ~5u;
        dst[2] = 127u << 27;
        dst[3] &= ~4u;
        dst[8] &= ~1u;
        dst[13] = dst[14] = 0;
        dst[15] = 0x30380000;
        dst[19] &= ~(1u << 26);
        dst[20] = bytes / 64;
        dst[21] = 0;
        dst[27] &= ~(1u << 30);
        dst[29] = 0x46fffe00; /* 32767 */
        dst[30] = 0xc7000000; /* -32768 */
    }
    return src[14];
}

static size_t emit(struct npu_binary *out, enum npu_op op, u32 rows, u32 cols,
                   u32 fraction, const struct npu_conv *c, u32 in_scale, u32 out_scale)
{
    static const char *const layers[] = {"ActivationLayer","TensorAdd_SP","TensorSub_SP",
                                         "TensorMul","ConvolutionReluPoolingLayer2"};
    const u32 chain = op >= NPU_MUL_ADD, steps = 1 + chain;
    const int rhs = op != NPU_MUL_ADD;
    const enum npu_op second = op == NPU_ADD_MUL_RHS ? NPU_MUL : NPU_ADD;
    if (chain) op = second == NPU_MUL ? NPU_ADD : NPU_MUL;
    const u32 binary = op != NPU_RELU && !c, stream = op == NPU_ADD || op == NPU_SUB;
    const u32 inputs = 1 + binary + chain, count = binary ? 11 : 13;
    const u32 extra = stream ? 104 : 0, next_extra = chain && !stream ? 104 : 0;
    /* Reserve whole 256-byte SRAM bursts. External strides stay unpadded. */
    const u32 ring = (rows * cols * 2 + 255) & ~255u;
    const u32 state_bytes = 40 + 32 * steps + extra + next_extra;
    u32 *b = out->words;
    const u32 header[] = {0x4e4d5056,NBG_MODEL_DIRECTORY_VERSION,0x1000003b,0,0,0,
                          48,12,1,0,0,0,60,ENTRY * 4,count};
    memset(out, 0, sizeof *out);
    memcpy(b, header, sizeof header);
    u32 *start = b + HEADER + count * ENTRY;
    struct writer w = {b,b + HEADER,start};
    u32 *net = section(&w, NBG_NETWORK_INFO, 220, 220);
    strcpy((char *)net, c ? "conv3x3_NCHW" : "f_NCHW");
    const u32 props[] = {inputs,1,steps,steps,4 + steps,1,32,10};
    memcpy(net + 16, props, sizeof props);
    u32 *sram = section(&w, NBG_VIP_SRAM, 4, 4);
    u32 *checks = section(&w, NBG_SECTION_CHECKSUM, (3 - binary) * 8, 8);
    u32 *in = section(&w, NBG_INPUT, 112 * inputs, 112);
    u32 *output = section(&w, NBG_OUTPUT, 112, 112);
    tensor(in, cols, rows, c ? c->inputs : 0, c ? in_scale : stream ? 0 :
           op == NPU_MUL ? 13 : fraction, c ? c->input_zero : 0, "input/output[0]");
    if (binary) tensor(in + 28, cols, rows, 0, stream ? 0 : 12, 0, "input/output[1]");
    if (chain) tensor(in + 56, cols, rows, 0, stream ? 13 : 0, 0, "input/output[2]");
    tensor(output, c ? cols - 2 : cols, c ? rows - 2 : rows, c ? c->outputs : 0,
           c ? out_scale : fraction, c ? c->output_zero : 0, "uid_1_out_0");
    u32 *layer = section(&w, NBG_LAYER, 76 * steps, 76);
    strcpy((char *)layer, layers[op]);
    layer[16] = c ? 2 : steps;
    layer[17] = 1;
    layer[18] = steps;
    if (chain) {
        strcpy((char *)(layer + 19), layers[second]);
        layer[35] = 3;
        layer[36] = layer[37] = 1;
    }
    const u32 last = UINT32_MAX;
    const u32 ops[] = {0xffff,0xffff,last,0,0,1,0,last,
                       op == NPU_RELU ? 7 : stream ? 6 : 2,0,0,1,1,4 + chain,0,0,
                       second == NPU_MUL ? 2 : 6,1,1,2,6,5,0,1};
    memcpy(section(&w, NBG_OPERATION, 32 * (steps + 1), 32), ops, 32 * (steps + 1));
    u32 *d = section(&w, NBG_NN, 192 * steps, 192);
    /* Patch the SRAM base and descriptor, optional second input, first
     * input, output and (for unary operations only) coefficient address. */
    const u32 patches[][7] = {{1,20,8,last},{0,20 + extra,0,0,0,1},
                              {1,136,1,1},{1,24,1},{1,28,2},{1,20,5,0,0,1}};
    u32 *patch = section(&w, NBG_PATCH, chain ? 308 : 140, 28);
    memcpy(patch, patches, 56);
    if (chain) {
        const u32 base = SRAM_BASE, end = base + ring;
        const u32 store[][7] = {{1,28,8,last,base},{1,76,8,last,end,1},
                                {0,20 + next_extra,0,0,0,1}};
        const u32 read[][7] = {{1,136,8,last,base},{1,140,8,last,end,1},{1,24,1,2},
                               {1,136,1,2},{1,24,8,last,base},{1,84,8,last,end,1}};
        memcpy(patch + 14, patches + 2, 56);
        memcpy(patch + 28, store, sizeof store);
        memcpy(patch + 49, read + (rhs ? 0 : 3), 84);
        memcpy(patch + 70, patches + 4, 28);
    } else memcpy(patch + 14, patches + (binary ? 2 : 3), 84);
    u32 *range = binary ? NULL : section(&w, NBG_COEFF_TABLE, 8, 8);
    const u32 ranges[] = {0,40,40,32 + extra,72 + extra,32 + next_extra};
    memcpy(section(&w, NBG_LOAD_STATES_TABLE, 8 * (steps + 1), 8), ranges, 8 * (steps + 1));
    u32 *coeff = NULL, coeff_bytes = 0, prefix[26];
    if (c) {
        struct npu_conv_code code;
        if (!npu_conv_lower(c, &code)) return 0;
        memcpy(d, code.descriptor, sizeof code.descriptor);
        *sram = code.sram_bytes;
        range[1] = coeff_bytes = code.coeff_bytes;
        coeff = section(&w, NBG_COEFF, coeff_bytes, 1);
        memcpy(coeff, code.coeff, coeff_bytes);
    } else if (binary) {
        enum sp_op sp = op == NPU_MUL ? SP_MUL : op == NPU_ADD ? SP_ADD : SP_SUB;
        if (!sp_descriptor(sp, rows, cols, d, prefix)) return 0;
        if (chain) {
            if (!sp_descriptor(second == NPU_MUL ? SP_MUL : SP_ADD, rows, cols, d + 48, prefix)) return 0;
            *sram = intermediate(d, d + 48, ring, rhs, second == NPU_MUL);
            if (!*sram) return 0;
        } else *sram = d[14] + (stream ? 0xa00 : 0);
    } else {
        *sram = SRAM_BASE;
        range[1] = ACT_BYTES;
        coeff_bytes = (ACT_BYTES + 63) & ~63u;
        coeff = section(&w, NBG_COEFF, coeff_bytes, 1);
        relu_table(coeff);
        const u32 pitch = cols * 2, plane = rows * pitch;
        const u32 tx = cols < 127 ? cols : 127;
        const u32 ty = rows < 320 / tx ? rows : 320 / tx;
        const u32 shape = (rows << 19) | (cols << 6);
        const u32 act[48] = {
            [0]=0x80100046, [1]=shape, [2]=0xf8000000, [3]=shape,
            [4]=(ty<<25)|(tx<<18)|0x4001, [8]=(plane<<16)|0x1000,
            [15]=0x30380000, [16]=(plane<<16)|pitch, [17]=pitch,
            [18]=0x10000000, [19]=plane%64 ? 0x03ffffff : 0x0fffffff,
            [20]=0x18000000, [21]=0x03ffffff, [22]=0x20000, [23]=2,
            [26]=(plane & 0xffff0000u)|(plane>>16), [27]=0x15000, [28]=0x4000000,
            [29]=0x7f800000, [30]=0xff800000, [31]=0x8000, [35]=0x07ffffff
        };
        if (ty > 127) return 0;
        memcpy(d, act, sizeof act);
    }
    u32 *state = section(&w, NBG_LOAD_STATES, state_bytes, 1);
    const u32 init[] = {0x0801028a,0x11,0x08010e13,2,0x08010e4e,0,0x08010e4f,0,0x08010e50,0};
    const u32 execute[] = {0x08010e4c,binary ? 0x04b3f040 : 0x0493e040,
                            0x08010e5a,0x00451440,0x08010428,0,0x08010429,0};
    memcpy(state, init, sizeof init);
    if (extra) memcpy(state + 10, prefix, extra);
    memcpy(state + 10 + extra / 4, execute, sizeof execute);
    if (chain) {
        if (next_extra) memcpy(state + 18 + extra / 4, prefix, next_extra);
        memcpy(state + state_bytes / 4 - 8, execute, sizeof execute);
    }
    checks[0] = NBG_NN + 1;
    if (coeff) checks[2] = NBG_COEFF + 1;
    checks[coeff ? 4 : 2] = NBG_LOAD_STATES + 1;
    b[4] = (u32)(w.next - b) * 4;
    b[3] = crc32(start, (size_t)(w.next - start) * 4);
    checks[1] = crc32(d, 192 * steps);
    if (coeff) checks[3] = crc32(coeff, coeff_bytes);
    checks[coeff ? 5 : 3] = crc32(state, state_bytes);
    return b[4];
}

size_t npu_matrix(struct npu_binary *out, enum npu_op op, u32 rows, u32 cols, unsigned fraction)
{
    if (!out || (unsigned)op > NPU_ADD_MUL_RHS || op == NPU_CONV ||
        !rows || !cols || rows >= 8192 || cols >= 8192) return 0;
    if (fraction != (op == NPU_ADD_MUL_RHS ? 11u : 12u) && !(fraction == 13 && op == NPU_RELU)) return 0;
    return emit(out, op, rows, cols, fraction, NULL, 0, 0);
}

size_t npu_convolution(struct npu_binary *out, const struct npu_conv *c)
{
    if (!out || !c) return 0;
    u32 input, output;
    memcpy(&input, &c->input_scale, 4);
    memcpy(&output, &c->output_scale, 4);
    return emit(out, NPU_CONV, c->height, c->width, 0, c, input, output);
}

/* Reconstruct the stored scales after decoding the fused multiplier. */
size_t npu_reencode_conv(struct npu_binary *out, const struct npu_conv *c,
                         u32 in_scale, u32 out_scale)
{
    return emit(out, NPU_CONV, c->height, c->width, 0, c, in_scale, out_scale);
}
