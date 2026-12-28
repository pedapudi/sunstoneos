/* Directory format and command fields are described in docs/nbg-directory.md
 * and docs/hardware/npu-command-formats.md. No templates read from binaries. */
#include "npucc.h"
#include "encoding.h"
#include "sp.h"
#include "transpose.h"
#include "activation.h"
#include "nbg_model.h"
#include <string.h>

#if !defined(__BYTE_ORDER__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error The A733 wire writer requires little-endian words
#endif

typedef uint32_t u32;
enum { HEADER = 15, ENTRY = 11, ACT_BYTES = ACT_WORDS * 4, SRAM_BASE = 96 * 1024 };
/* The encoder lays out every fixed section before lowering directly into
 * the caller's buffer. Only the compressed coefficient length can change.
 * All offsets and lengths on the wire are byte counts. */
struct graph {
    u32 *base, *input, *output, *layer, *operation, *descriptor, *patch;
    u32 *sram, *checks, *ranges, *coeff_range, *coeff, *tail;
    u32 capacity, steps, state_bytes;
};

static u32 crc_update(u32 crc, const void *data, size_t bytes)
{
    const unsigned char *s = data;
    while (bytes--) {
        crc ^= *s++;
        for (int i = 0; i < 8; ++i)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return crc;
}

static u32 *section(u32 *b, u32 *entry, enum nbg_section_id id, u32 offset, u32 length, u32 stride)
{
    entry[0] = id + 1;
    entry[1] = offset;
    entry[3] = length;
    entry[7] = id == NBG_COEFF ? 64 : 0;
    entry[8] = stride;
    return b + offset / 4;
}

static int begin(struct graph *g, struct npu_buffer dst, const char *name, u32 inputs,
                 u32 steps, u32 patches, int coefficients, u32 program_bytes)
{
    /* Counts are internal to the lowering functions, never from graph data. */
    const u32 count = coefficients ? 13 : 11;
    const u32 header[] = {0x4e4d5056,NBG_MODEL_DIRECTORY_VERSION,0x1000003b,0,0,0,
                          48,12,1,0,0,0,60,ENTRY * 4,count};
    u32 *b = dst.words;
    u32 pos = (HEADER + count * ENTRY) * 4;
    if (!b || dst.bytes < pos || dst.bytes > UINT32_MAX) return 0;
    memset(b, 0, pos);
    memcpy(b, header, sizeof header);
    u32 *net;
    struct field { enum nbg_section_id id; u32 rows, stride; u32 **address; };
    const struct field fields[] = {
        {NBG_NETWORK_INFO,1,220,&net}, {NBG_VIP_SRAM,1,4,&g->sram},
        {NBG_SECTION_CHECKSUM,2 + coefficients,8,&g->checks},
        {NBG_INPUT,inputs,112,&g->input}, {NBG_OUTPUT,1,112,&g->output},
        {NBG_LAYER,steps,76,&g->layer}, {NBG_OPERATION,steps + 1,32,&g->operation},
        {NBG_NN,steps,192,&g->descriptor}, {NBG_PATCH,patches,28,&g->patch},
        {NBG_COEFF_TABLE,coefficients,8,&g->coeff_range},
        {NBG_LOAD_STATES_TABLE,steps + 1,8,&g->ranges}
    };
    u32 *entry = b + HEADER;
    for (unsigned i = 0; i < sizeof fields / sizeof fields[0]; ++i) {
        const struct field *f = fields + i;
        if (!f->rows) continue;
        u32 bytes = f->stride * f->rows;
        if (bytes > dst.bytes - pos) return 0;
        *f->address = section(b, entry, f->id, pos, bytes, f->stride);
        memset(*f->address, 0, bytes);
        entry += ENTRY;
        pos += bytes;
    }
    g->steps = steps;
    g->state_bytes = 40 + steps * 32 + program_bytes;
    u32 aligned = coefficients ? (pos + 63) & ~63u : pos;
    if (aligned + g->state_bytes > dst.bytes) return 0;
    memset(b + pos / 4, 0, aligned - pos);
    g->base = b;
    g->tail = entry;
    g->coeff = b + aligned / 4;
    g->capacity = dst.bytes - aligned - g->state_bytes;
    strcpy((char *)net, name);
    const u32 props[] = {inputs,1,steps,steps,4 + steps,1,32,10};
    memcpy(net + 16, props, sizeof props);
    const u32 init[] = {0xffff,0xffff,UINT32_MAX,0,0,1,0,UINT32_MAX};
    memcpy(g->operation, init, sizeof init);
    return 1;
}

static void pass(struct graph *g, u32 i, const char *name, u32 id, u32 source,
                 u32 kind, u32 first_patch, u32 patches)
{
    u32 *layer = g->layer + 19 * i;
    strcpy((char *)layer, name);
    layer[16] = id;
    layer[17] = 1;
    layer[18] = source;
    const u32 record[] = {kind,i,i,i + 1,first_patch,patches,0,i};
    memcpy(g->operation + 8 * (i + 1), record, sizeof record);
}

static size_t finish(struct graph *g, u32 bytes, const u32 *prefix, u32 program_step)
{
    if (bytes > g->capacity || bytes % 4 || !!bytes != !!g->coeff_range) return 0;
    u32 *b = g->base;
    u32 pos = (u32)(g->coeff - b) * 4;
    if (bytes) {
        section(b, g->tail, NBG_COEFF, pos, bytes, 1);
        g->tail += ENTRY;
        pos += bytes;
    }
    u32 *state = section(b, g->tail, NBG_LOAD_STATES, pos, g->state_bytes, 1);
    const u32 init[] = {0x0801028a,0x11,0x08010e13,2,0x08010e4e,0,0x08010e4f,0,0x08010e50,0};
    const u32 execute[] = {0x08010e4c,bytes ? 0x0493e040 : 0x04b3f040,
                           0x08010e5a,0x00451440,0x08010428,0,0x08010429,0};
    memcpy(state, init, sizeof init);
    g->ranges[1] = sizeof init;
    u32 off = sizeof init;
    for (u32 i = 0; i < g->steps; ++i) {
        g->ranges[2 * i + 2] = off;
        if (prefix && i == program_step) {
            memcpy(state + off / 4, prefix, 104);
            off += 104;
        }
        memcpy(state + off / 4, execute, sizeof execute);
        off += sizeof execute;
        g->ranges[2 * i + 3] = off - g->ranges[2 * i + 2];
    }
    b[4] = pos + off;
    u32 *checks = g->checks;
    checks[0] = NBG_NN + 1;
    if (bytes) checks[2] = NBG_COEFF + 1;
    checks[bytes ? 4 : 2] = NBG_LOAD_STATES + 1;
    /* Exclude alignment gaps. CRC entries are still zero for this pass. */
    u32 crc = UINT32_MAX;
    for (u32 *entry = b + HEADER; entry <= g->tail; entry += ENTRY)
        crc = crc_update(crc, b + entry[1] / 4, entry[3]);
    b[3] = ~crc;
    checks[1] = ~crc_update(UINT32_MAX, g->descriptor, 192 * g->steps);
    if (bytes) checks[3] = ~crc_update(UINT32_MAX, g->coeff, bytes);
    checks[bytes ? 5 : 3] = ~crc_update(UINT32_MAX, state, off);
    return b[4];
}

static void tensor(u32 *p, u32 cols, u32 rows, u32 channels, u32 format,
                   u32 quant, u32 scale, u32 zero, const char *name)
{
    const u32 dims[] = {channels ? 4 : 2,cols,rows,channels ? channels : 1,1,1,1};
    memcpy(p, dims, sizeof dims);
    p[7] = format;
    p[9] = quant;
    p[10] = scale;
    p[11] = zero;
    strcpy((char *)(p + 12), name);
}

static void matrix(u32 *p, u32 cols, u32 rows, int fraction, const char *name)
{
    if (fraction < 0) tensor(p, cols, rows, 0, 1, 0, 0x3f800000, 0, name);
    else tensor(p, cols, rows, 0, 5, 1, fraction, 0, name);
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

static size_t emit(struct npu_buffer out, enum npu_op op, u32 rows, u32 cols,
                   u32 fraction, const struct npu_conv *c, u32 in_scale, u32 out_scale)
{
    static const char *const layers[] = {"ActivationLayer","TensorAdd_SP","TensorSub_SP",
                                         "TensorMul","ConvolutionReluPoolingLayer2"};
    const u32 chain = op >= NPU_MUL_ADD && op <= NPU_ADD_MUL_RHS, steps = 1 + chain;
    const int rhs = op != NPU_MUL_ADD;
    const enum npu_op second = op == NPU_ADD_MUL_RHS ? NPU_MUL : NPU_ADD;
    if (chain) op = second == NPU_MUL ? NPU_ADD : NPU_MUL;
    const int activation = op == NPU_RELU || op >= NPU_SIGMOID;
    const int half_input = op == NPU_SIGMOID || op == NPU_TANH;
    const u32 binary = !activation && !c, stream = op == NPU_ADD || op == NPU_SUB;
    const u32 inputs = 1 + binary + chain;
    const u32 extra = stream ? 104 : 0, next_extra = chain && !stream ? 104 : 0;
    /* Reserve whole 256-byte SRAM bursts. External strides stay unpadded. */
    const u32 ring = (rows * cols * 2 + 255) & ~255u;
    struct graph g = {0};
    if (!begin(&g, out, c ? "conv3x3_NCHW" : "f_NCHW", inputs, steps, chain ? 11 : 5,
               !binary, extra + next_extra)) return 0;
    if (c) {
        tensor(g.input, cols, rows, c->inputs, 2, 2, in_scale, c->input_zero, "input/output[0]");
        tensor(g.output, cols - 2, rows - 2, c->outputs, 2, 2, out_scale, c->output_zero, "uid_1_out_0");
    } else {
        int input = stream || half_input ? -1 : op == NPU_MUL ? 13 : (int)fraction;
        matrix(g.input, cols, rows, input, "input/output[0]");
        if (binary) matrix(g.input + 28, cols, rows, stream ? -1 : 12, "input/output[1]");
        if (chain) matrix(g.input + 56, cols, rows, stream ? 13 : -1, "input/output[2]");
        matrix(g.output, cols, rows, op == NPU_TANH ? -1 : (int)fraction, "uid_1_out_0");
    }
    pass(&g, 0, layers[activation ? NPU_RELU : op], c ? 2 : steps, steps,
         activation ? 7 : stream ? 6 : 2, 1, 4 + chain);
    if (chain) pass(&g, 1, layers[second], 3, 1, second == NPU_MUL ? 2 : 6, 6, 5);
    const u32 last = UINT32_MAX;
    u32 *d = g.descriptor;
    /* Patch the SRAM base and descriptor, optional second input, first
     * input, output and (for unary operations only) coefficient address. */
    const u32 patches[][7] = {{1,20,8,last},{0,20 + extra,0,0,0,1},
                              {1,136,1,1},{1,24,1},{1,28,2},{1,20,5,0,0,1}};
    u32 *patch = g.patch;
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
    u32 coeff_bytes = 0, prefix[26];
    if (c) {
        struct npu_conv_code code;
        if (!npu_conv_lower(c, &code)) return 0;
        memcpy(d, code.descriptor, sizeof code.descriptor);
        *g.sram = code.sram_bytes;
        g.coeff_range[1] = coeff_bytes = code.coeff_bytes;
        if (coeff_bytes > g.capacity) return 0;
        memcpy(g.coeff, code.coeff, coeff_bytes);
    } else if (binary) {
        enum sp_op sp = op == NPU_MUL ? SP_MUL : op == NPU_ADD ? SP_ADD : SP_SUB;
        if (!sp_descriptor(sp, rows, cols, d, prefix)) return 0;
        if (chain) {
            if (!sp_descriptor(second == NPU_MUL ? SP_MUL : SP_ADD, rows, cols, d + 48, prefix)) return 0;
            *g.sram = intermediate(d, d + 48, ring, rhs, second == NPU_MUL);
            if (!*g.sram) return 0;
        } else *g.sram = d[14] + (stream ? 0xa00 : 0);
    } else {
        *g.sram = SRAM_BASE;
        g.coeff_range[1] = ACT_BYTES;
        coeff_bytes = (ACT_BYTES + 63) & ~63u;
        if (coeff_bytes > g.capacity) return 0;
        activation_table(op, g.coeff);
        memset(g.coeff + ACT_WORDS, 0, coeff_bytes - ACT_BYTES);
        const u32 pitch = cols * 2, plane = rows * pitch;
        const u32 tx = cols < 127 ? cols : 127;
        const u32 ty = rows < 320 / tx ? rows : 320 / tx;
        const u32 shape = (rows << 19) | (cols << 6);
        const u32 act[48] = {
            [0]=0x80100046, [1]=shape | (half_input ? 5 : 0) | (op == NPU_TANH ? 16 : 0),
            [2]=0xf8000000, [3]=shape | (half_input ? 4 : 0),
            [4]=(ty<<25)|(tx<<18)|0x4001, [8]=(plane<<16)|0x1000,
            [15]=op == NPU_TANH ? 0x30000000 : half_input ? 0x30200000 : 0x30380000,
            [16]=(plane<<16)|pitch, [17]=pitch,
            [18]=0x10000000, [19]=plane%64 ? 0x03ffffff : 0x0fffffff,
            [20]=0x18000000, [21]=0x03ffffff, [22]=0x20000, [23]=2,
            [26]=(plane & 0xffff0000u)|(plane>>16), [27]=0x15000, [28]=0x4000000,
            [29]=0x7f800000, [30]=0xff800000, [31]=0x8000, [35]=0x07ffffff
        };
        if (ty > 127) return 0;
        memcpy(d, act, sizeof act);
    }
    return finish(&g, coeff_bytes, stream || next_extra ? prefix : NULL, next_extra != 0);
}

size_t npu_matrix(struct npu_buffer out, enum npu_op op, u32 rows, u32 cols, unsigned fraction)
{
    if ((unsigned)op > NPU_SWISH || op == NPU_CONV ||
        !rows || !cols || rows >= 8192 || cols >= 8192) return 0;
    unsigned expected = op == NPU_ADD_MUL_RHS ? 11 : op == NPU_SIGMOID ? 15 :
                        op == NPU_TANH ? 0 : op == NPU_SWISH ? 13 : 12;
    if (fraction != expected && !(fraction == 13 && op == NPU_RELU)) return 0;
    return emit(out, op, rows, cols, fraction, NULL, 0, 0);
}

size_t npu_convolution(struct npu_buffer out, const struct npu_conv *c)
{
    if (!c) return 0;
    u32 input, output;
    memcpy(&input, &c->input_scale, 4);
    memcpy(&output, &c->output_scale, 4);
    return emit(out, NPU_CONV, c->height, c->width, 0, c, input, output);
}

/* Reconstruct the stored scales after decoding the fused multiplier. */
size_t npu_reencode_conv(struct npu_buffer out, const struct npu_conv *c,
                         u32 in_scale, u32 out_scale)
{
    if (!c) return 0;
    return emit(out, NPU_CONV, c->height, c->width, 0, c, in_scale, out_scale);
}

/* Two NT passes move the feature dimension around the 1x1 NN pass.
 * Both transposes reuse part of the kernel cache for scratch. */
size_t npu_reencode_linear(struct npu_buffer out, const struct npu_linear *l,
                           u32 in_scale, u32 out_scale)
{
    struct graph g = {0};
    if (!l || !begin(&g, out, "linear_NCHW", 1, 3, 15, 1, 0)) return 0;
    u32 *d = g.descriptor, bytes;
    if (!npu_linear_lower(l, d + 48, (uint8_t *)g.coeff, g.capacity, &bytes, g.sram)) return 0;
    g.coeff_range[1] = bytes;
    const u32 start = SRAM_BASE, next = start + 2 * l->inputs * l->rows;
    const u32 end = *g.sram, result = end - 2 * l->outputs * l->rows;
    if (result < next + NPU_TRANSPOSE_SCRATCH ||
        !npu_transpose_lower(d, l->rows, l->inputs, start) ||
        !npu_transpose_lower(d + 96, l->outputs, l->rows, result)) return 0;
    tensor(g.input, l->inputs, l->rows, 0, 5, 2, in_scale, 0, "input/output[0]");
    tensor(g.output, l->outputs, l->rows, 0, 5, 2, out_scale, 0, "uid_1_out_0");
    const u32 last = UINT32_MAX;
    pass(&g, 0, "TensorTranspose", 2, last, 8, 1, 4);
    pass(&g, 1, "ConvolutionReluPoolingLayer2", 4, last, 2, 5, 6);
    pass(&g, 2, "TensorTranspose", 3, 1, 8, 11, 4);
    const u32 patches[][7] = {
        {1,20,8,last},
        {0,20,0,0,0,1},{1,24,1},{1,28,8,last,start},{1,76,8,last,next,1},
        {0,20,0,0,0,1},{1,24,8,last,start},{1,84,8,last,next,1},
        {1,28,8,last,result},{1,76,8,last,end,1},{1,20,5,0,0,1},
        {0,20,0,0,0,1},{1,24,8,last,result},{1,84,8,last,end,1},{1,28,2}
    };
    memcpy(g.patch, patches, sizeof patches);
    return finish(&g, bytes, NULL, 0);
}

size_t npu_projection(struct npu_buffer out, const struct npu_linear *l)
{
    if (!l) return 0;
    u32 input, output;
    memcpy(&input, &l->input_scale, 4);
    memcpy(&output, &l->output_scale, 4);
    return npu_reencode_linear(out, l, input, output);
}
