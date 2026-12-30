/* Directory format and command fields are described in docs/nbg-directory.md
 * and docs/hardware/npu-command-formats.md. No templates read from binaries. */
#include "npucc.h"
#include "encoding.h"
#include "subsample2.h"
#include "sp.h"
#include "transpose.h"
#include "slice.h"
#include "heads.h"
#include "subsample_layout.h"
#include "attn.h"
#include "activation.h"
#include "nbg_matmul.h"
#include "nbg_pointwise.h"
#include "layernorm.h"
#include "softmax.h"
#include "glu.h"
#include "deep.h"
#include "shader.h"
#include "division.h"
#include "requantize.h"
#include "resize.h"
#include "gather.h"
#include "relative.h"
#include "nbg_model.h"
#include "nbg_crc.h"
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
    u32 *constants, *constant_range, *shader_range, *shader_rows, *pool;
    u32 capacity, steps, state_bytes;
    int shader;
};

static u32 *section(u32 *b, u32 *entry, enum nbg_section_id id, u32 offset, u32 length, u32 stride)
{
    entry[0] = id + 1;
    entry[1] = offset;
    entry[3] = length;
    entry[7] = id == NBG_COEFF ? 64 : id == NBG_PPU_INSTR ? 256 : 0;
    entry[8] = stride;
    return b + offset / 4;
}

/* Tiling can split one layer operation into several descriptor launches.
 * The directory keeps all three counts separately. */
struct layout {
    u32 inputs, outputs, layers, operations, steps, patches;
    u32 state_bytes, coefficients, constant_bytes, shader, constants, pool;
};

static int begin(struct graph *g, struct npu_buffer dst, const char *name, struct layout l)
{
    const u32 steps = l.steps;
    const u32 neural = steps - l.shader;
    const u32 count = 9 + !!l.inputs + !!neural + !!l.shader + 2 * (!!l.coefficients + !!l.shader)
                      + 2 * !!l.constant_bytes + l.pool;
    const u32 header[] = {0x4e4d5056,NBG_MODEL_DIRECTORY_VERSION,0x1000003b,0,0,0,
                          48,12,1,0,0,0,60,ENTRY * 4,count};
    u32 *b = dst.words;
    u32 pos = (HEADER + count * ENTRY) * 4;
    /* Wire offsets and the final graph length are 32-bit byte counts. */
    if (dst.bytes > UINT32_MAX) dst.bytes = UINT32_MAX;
    if (steps == UINT32_MAX) return 0;
    if (!b || dst.bytes < pos) return 0;
    memset(b, 0, pos);
    memcpy(b, header, sizeof header);
    u32 *net;
    struct field { enum nbg_section_id id; u32 rows, stride; u32 **address; };
    const struct field fields[] = {
        {NBG_NETWORK_INFO,1,220,&net}, {NBG_MEMORY_POOL,l.pool,8,&g->pool}, {NBG_VIP_SRAM,1,4,&g->sram},
        {NBG_SECTION_CHECKSUM,1 + !!neural + !!l.coefficients + !!l.shader,8,&g->checks},
        {NBG_INPUT,l.inputs,112,&g->input}, {NBG_OUTPUT,l.outputs,112,&g->output},
        {NBG_LAYER,l.layers,76,&g->layer}, {NBG_OPERATION,steps + 1,32,&g->operation},
        {NBG_NN,neural,192,&g->descriptor}, {NBG_SH,l.shader,8,&g->shader_rows},
        {NBG_PATCH,l.patches,28,&g->patch},
        {NBG_DYNA_IO,l.constant_bytes,1,&g->constants},
        {NBG_COEFF_TABLE,l.coefficients,8,&g->coeff_range},
        {NBG_PPU_INSTR_TABLE,l.shader,8,&g->shader_range},
        {NBG_LOAD_STATES_TABLE,steps + 1,8,&g->ranges},
        {NBG_DYNA_IO_TABLE,l.constants,8,&g->constant_range}
    };
    u32 *entry = b + HEADER;
    for (unsigned i = 0; i < sizeof fields / sizeof fields[0]; ++i) {
        const struct field *f = fields + i;
        if (!f->rows) continue;
        if (f->rows > (dst.bytes - pos) / f->stride) return 0;
        u32 bytes = f->stride * f->rows;
        *f->address = section(b, entry, f->id, pos, bytes, f->stride);
        memset(*f->address, 0, bytes);
        entry += ENTRY;
        pos += bytes;
    }
    g->steps = steps;
    g->state_bytes = l.state_bytes;
    g->shader = l.shader;
    const u32 mask = l.coefficients ? 63 : l.shader ? 255 : 0;
    u32 aligned = (pos + mask) & ~mask;
    if (aligned < pos || aligned > dst.bytes || g->state_bytes > dst.bytes - aligned) return 0;
    memset(b + pos / 4, 0, aligned - pos);
    g->base = b;
    g->tail = entry;
    g->coeff = b + aligned / 4;
    g->capacity = dst.bytes - aligned - g->state_bytes;
    strcpy((char *)net, name);
    const u32 props[] = {l.inputs,l.outputs,l.layers,l.operations,4 + steps,1,32,10};
    memcpy(net + 16, props, sizeof props);
    const u32 init[] = {0xffff,0xffff,UINT32_MAX,0,0,1,0,UINT32_MAX};
    memcpy(g->operation, init, sizeof init);
    return 1;
}

static void layer(struct graph *g, u32 i, const char *name, u32 id, u32 operations, u32 source)
{
    u32 *p = g->layer + 19 * i;
    strcpy((char *)p, name);
    p[16] = id;
    p[17] = operations;
    p[18] = source;
}

static void operation(struct graph *g, u32 i, u32 owner, u32 kind, u32 first, u32 patches, u32 logical)
{
    const u32 record[] = {kind,i,owner,i + 1,first,patches,0,logical};
    memcpy(g->operation + 8 * (i + 1), record, sizeof record);
}

static void pass(struct graph *g, u32 i, const char *name, u32 id, u32 source,
                 u32 kind, u32 first_patch, u32 patches)
{
    layer(g, i, name, id, 1, source);
    operation(g, i, i, kind, first_patch, patches, i);
}

/* Variable-size coefficients precede the commands. Once their extent is
 * known the writer can address the commands directly in the output. */
static u32 *states(struct graph *g, u32 bytes)
{
    if (bytes > g->capacity || bytes % 4 || !!bytes != !!(g->coeff_range || g->shader_range)) return NULL;
    u32 pos = (u32)(g->coeff - g->base) * 4;
    if (bytes) {
        section(g->base, g->tail, g->shader ? NBG_PPU_INSTR : NBG_COEFF, pos, bytes, 1);
        g->tail += ENTRY;
        pos += bytes;
    }
    u32 *p = section(g->base, g->tail, NBG_LOAD_STATES, pos, g->state_bytes, 1);
    const u32 init[] = {0x0801028a,0x11,0x08010e13,2,0x08010e4e,0,0x08010e4f,0,0x08010e50,0};
    memcpy(p, init, sizeof init);
    g->ranges[1] = sizeof init;
    g->base[4] = pos + g->state_bytes;
    return p;
}

static size_t seal(struct graph *g)
{
    u32 *b = g->base;
    /* Exclude alignment gaps. Checksum entries contain section IDs
     * and zero checksums during the primary CRC pass. */
    u32 *checks = g->checks;
    for (u32 *entry = b + HEADER; entry <= g->tail; entry += ENTRY) {
        u32 id = entry[0] - 1;
        if (id == NBG_NN || id == NBG_COEFF || id == NBG_PPU_INSTR || id == NBG_LOAD_STATES) {
            *checks = id + 1;
            checks += 2;
        }
    }
    u32 crc = UINT32_MAX;
    for (u32 *entry = b + HEADER; entry <= g->tail; entry += ENTRY)
        crc = nbg_crc_update(crc, b + entry[1] / 4, entry[3]);
    b[3] = ~crc;
    u32 *check = g->checks;
    for (u32 *entry = b + HEADER; entry <= g->tail && check < checks; entry += ENTRY) {
        if (*check != entry[0]) continue;
        check[1] = ~nbg_crc_update(UINT32_MAX, b + entry[1] / 4, entry[3]);
        check += 2;
    }
    return b[4];
}

enum dispatch { STANDARD, VISION, RESIDENT, BATCH, STREAM_BATCH, DEEP, SOFTMAX, TEMPORAL, EXTERNAL_COPY, UNARY, REDUCTION };

static size_t finish(struct graph *g, u32 bytes, enum dispatch mode, const u32 *prefix, u32 program_step)
{
    u32 *state = states(g, bytes);
    if (!state) return 0;
    u32 off = g->ranges[1];
    u32 group_end = 0;
    for (u32 i = 0; i < g->steps; ++i) {
        g->ranges[2 * i + 2] = off;
        if (mode == UNARY || mode == REDUCTION) {
            memcpy(state + off / 4, prefix + (mode == REDUCTION ? 18*(i%2) : 0), 72);
            state[off / 4 + 1] = (4*i) & 255;
            off += 72;
        } else if (mode == SOFTMAX) off += softmax_program(state + off / 4, i);
        else if (prefix && (mode == STREAM_BATCH || i == program_step)) {
            if (off + 104 > g->state_bytes) return 0;
            memcpy(state + off / 4, prefix, 104);
            if (mode == STREAM_BATCH) state[off / 4 + 1] = (6 * i) & 255;
            off += 104;
        }
        /* A private ring feeds either input. Word 33 holds a secondary
         * ring in 32-byte units, or at most one on an external input. */
        if (mode == RESIDENT) group_end = g->steps - 1;
        if (mode == VISION && i >= group_end) {
            group_end = i;
            while (group_end + 1 < g->steps &&
                   (g->descriptor[48*group_end + 18] & 0x03ffffff) &&
                   ((g->descriptor[48*(group_end+1) + 20] & 0x03ffffff) ||
                    g->descriptor[48*(group_end+1) + 33] > 1)) ++group_end;
        }
        int linked = i < group_end;
        int more = i + 1 < g->steps && (mode == BATCH || mode == DEEP || linked);
        u32 flags = bytes || mode == EXTERNAL_COPY || mode == REDUCTION ? 0x0493e040 : 0x04b3f040;
        /* All producers reserve two-input capacity. Only the Add at the
         * end of each band selects the second input in its own command. */
        if (mode == VISION && g->descriptor[48*group_end] == 0x80100046)
            flags = linked ? 0x04b3e040 : 0x04b3f040;
        if (mode == RESIDENT) flags = g->descriptor[48*i] == 0x80100046 ? 0x04b3f040 : 0x04b3e040;
        if (mode == UNARY) flags = 0x04b3e040;
        if (mode == TEMPORAL) flags = i + 1 < g->steps ? 0x04b3e040 : 0x04b3f040;
        if (mode == DEEP) flags = more ? 0x04b3f040 : 0x04b3e040;
        const u32 execute[] = {0x08010e4c,flags,0x08010e5a,0x00451440,0x08010428,more,0x08010429,0};
        u32 size = more ? 24 : 32;
        if (off + size > g->state_bytes) return 0;
        memcpy(state + off / 4, execute, size);
        off += size;
        g->ranges[2 * i + 3] = off - g->ranges[2 * i + 2];
    }
    return off == g->state_bytes ? seal(g) : 0;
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
static u32 intermediate(u32 *src, u32 *dst, u32 bytes, int rhs)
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
    } else {
        dst[8] &= ~1u;
        dst[13] = dst[14] = 0;
        dst[19] &= ~(1u << 26);
        dst[20] = bytes / 64;
        dst[21] = 0;
    }
    return src[14];
}

/* A packed 16-bit tensor's byte length must fit the directory. */
static u32 elements(unsigned rank, const u32 *sizes)
{
    if (!rank || rank > 6 || !sizes) return 0;
    u32 count = 1;
    for (unsigned i = 0; i < rank; ++i) {
        if (!sizes[i] || sizes[i] > (UINT32_MAX / 2) / count) return 0;
        count *= sizes[i];
    }
    return count;
}

static void extents(u32 *p, unsigned rank, const u32 *sizes)
{
    p[0] = rank;
    memcpy(p + 1, sizes, rank * sizeof *sizes);
}

/* A classifier sees a single pixel with C*H*W channels. Preserve the
 * original image at the input link and expose one vector of logits. */
static int conv_ports(struct graph *g, const struct npu_conv *c, u32 xs, u32 ys, const u32 *shape)
{
    if (c->accumulator && (ys != 0x3f800000u || c->output_zero)) return 0;
    int sign = c->channel_scale != NULL;
    tensor(g->input, c->width, c->height, c->inputs, 2 + sign, 2, xs,
           sign ? (int8_t)c->input_zero : c->input_zero, sign ? "uid_30000_out_0" : "input/output[0]");
    if (shape) {
        if (c->accumulator || c->width != 1 || c->height != 1 || c->kernel != 1 || c->stride != 1 ||
            shape[3] != 1 || elements(4, shape) != c->inputs) return 0;
        extents(g->input, 4, shape);
        tensor(g->output, c->outputs, 1, 0, 2 + sign, 2, ys,
               sign ? (int8_t)c->output_zero : c->output_zero, "uid_1_out_0");
    } else {
        tensor(g->output, npu_conv_width(c), npu_conv_height(c), c->outputs, c->accumulator ? 5 : 2 + sign, 2, ys,
               sign ? (int8_t)c->output_zero : c->output_zero, sign ? "uid_1_out_0ut_0" : "uid_1_out_0");
    }
    return 1;
}

static size_t emit(struct npu_buffer out, enum npu_op op, unsigned na, const u32 *a,
                   unsigned nb, const u32 *b, struct sp_fractions f, int half_output,
                   const struct sp_fractions *next,
                   const struct npu_conv *c, u32 in_scale, u32 out_scale)
{
    static const char *const layers[] = {"ActivationLayer","TensorAdd_SP","TensorSub_SP",
                                         "TensorMul","ConvolutionReluPoolingLayer2"};
    struct nbg_pointwise plan;
    if (!c) {
        if ((unsigned)op > NPU_SWISH || op == NPU_CONV || !nbg_pointwise(&plan, na, a, nb, b)) return 0;
        if (next) {
            /* Both passes visit every packed element in the same order.
             * Fold all outer axes into rows only for the descriptors. */
            plan.rows *= plan.channels * plan.count;
            if (plan.rows > 8191) return 0;
            plan.channels = plan.count = 1;
        }
        if (plan.count > out.bytes / 192 || plan.count > UINT32_MAX / 192) return 0;
    }
    const u32 rows = c ? c->height : plan.rows, cols = c ? c->width : plan.cols;
    const u32 batch = c ? 1 : plan.count;
    const u32 chain = next != NULL, steps = batch + chain;
    const u32 channels = c ? 1 : plan.channels;
    const int rhs = op != NPU_MUL_ADD;
    const enum npu_op second = op == NPU_ADD_MUL_RHS ? NPU_MUL : NPU_ADD;
    if (chain) op = second == NPU_MUL ? NPU_ADD : NPU_MUL;
    const int activation = op == NPU_RELU || op >= NPU_SIGMOID;
    const int half_input = op >= NPU_SIGMOID && f.left < 0;
    const u32 binary = !activation && !c, stream = op == NPU_ADD || op == NPU_SUB;
    const u32 inputs = 1 + binary + chain;
    const u32 extra = stream ? 104 : 0, next_extra = chain && !stream ? 104 : 0;
    /* Reserve whole 256-byte SRAM bursts. External strides stay unpadded. */
    const u32 ring = (rows * cols * 2 + 255) & ~255u;
    struct graph g = {0};
    const u32 commands = stream ? 40 + 136 * steps : 48 + 24 * steps;
    struct layout layout = {inputs,1,1+chain,1+chain,steps,chain ? 11 : 1 + 4*steps,
                            chain ? 40 + 64 + 104 : commands,!binary,0,0,0,0};
    if (!begin(&g, out, c ? "conv3x3_NCHW" : "f_NCHW", layout)) return 0;
    int sign = c && c->channel_scale;
    if (c) {
        if (!conv_ports(&g, c, in_scale, out_scale, a)) return 0;
    } else {
        if (stream || half_input) matrix(g.input, cols, rows, -1, "input/output[0]");
        else tensor(g.input, cols, rows, 0, 5, 1, f.left, 0, "input/output[0]");
        if (stream) matrix(g.input + 28, cols, rows, -1, "input/output[1]");
        else if (binary) tensor(g.input + 28, cols, rows, 0, 5, 1, f.right, 0, "input/output[1]");
        if (chain && stream) tensor(g.input + 56, cols, rows, 0, 5, 1, next->left, 0, "input/output[2]");
        else if (chain) matrix(g.input + 56, cols, rows, -1, "input/output[2]");
        if (half_output) matrix(g.output, cols, rows, -1, "uid_1_out_0");
        else tensor(g.output, cols, rows, 0, 5, 1, chain ? next->output : f.output, 0, "uid_1_out_0");
        extents(g.input, na, a);
        if (binary) extents(g.input + 28, nb, b);
        if (chain) extents(g.input + 56, na, a);
        extents(g.output, plan.rank, plan.sizes);
    }
    pass(&g, 0, layers[activation ? NPU_RELU : op], c ? (sign ? 6 : 2) : 1 + chain, 1 + chain,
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
        coeff_bytes = npu_conv_lower(c, d, (uint8_t *)g.coeff, g.capacity, g.sram, NULL);
        if (!coeff_bytes) return 0;
        g.coeff_range[1] = coeff_bytes;
    } else if (binary) {
        enum sp_op sp = op == NPU_MUL ? SP_MUL : op == NPU_ADD ? SP_ADD : SP_SUB;
        if (!sp_scaled_descriptor(sp, rows, cols, f, d, prefix)) return 0;
        if (half_output) {
            /* Select the same binary16 store as fixed-to-half conversion. */
            d[1] |= 1u << 4;
            d[15] &= ~(1u << 21);
        }
        if (chain) {
            if (second == NPU_MUL) {
                if (!sp_scaled_descriptor(SP_MUL, rows, cols, *next, d + 48, prefix)) return 0;
            } else if (!sp_mixed_add(rows, cols, f.output, next->output, rhs, d + 48, prefix)) return 0;
            *g.sram = intermediate(d, d + 48, ring, rhs);
            if (!*g.sram) return 0;
        } else {
            u32 tile = (d[4] >> 25) * ((d[4] >> 18) & 127);
            d[4] = (d[4] & ~0x3fffu) | channels;
            d[14] = d[13] + ((2 * tile * channels + 255) & ~255u);
            *g.sram = d[14] + (stream ? 0xa00 : 0);
            if (*g.sram > 512 * 1024) return 0;
        }
    } else {
        *g.sram = SRAM_BASE;
        g.coeff_range[1] = ACT_BYTES;
        coeff_bytes = (ACT_BYTES + 63) & ~63u;
        if (coeff_bytes > g.capacity) return 0;
        activation_table(op, f.left, f.output, g.coeff);
        memset(g.coeff + ACT_WORDS, 0, coeff_bytes - ACT_BYTES);
        const u32 pitch = cols * 2, plane = rows * pitch;
        const u32 tx = cols < 127 ? cols : 127;
        u32 ty = rows < 320 / tx ? rows : 320 / tx;
        if (ty > 127) ty = 127;
        const u32 shape = (rows << 19) | (cols << 6);
        /* Words 1 and 15 jointly select the output element type.
         * The table selects the function for each type pair. */
        const u32 act[48] = {
            [0]=0x80100046, [1]=shape | (half_input ? 5 : 0) | (half_output ? 16 : 0),
            [2]=0xf8000000, [3]=shape | (half_input ? 4 : 0),
            [4]=(ty<<25)|(tx<<18)|0x4000|channels, [8]=(plane<<16)|0x1000,
            [15]=half_output ? 0x30000000 : half_input ? 0x30200000 : 0x30380000,
            [16]=(plane<<16)|pitch, [17]=pitch,
            [18]=0x10000000, [19]=plane%64 ? 0x03ffffff : 0x0fffffff,
            [20]=0x18000000, [21]=0x03ffffff, [22]=0x20000, [23]=2,
            [26]=(plane & 0xffff0000u)|(plane>>16), [27]=0x15000, [28]=0x4000000,
            [29]=0x7f800000, [30]=0xff800000, [31]=0x8000, [35]=0x07ffffff
        };
        memcpy(d, act, sizeof act);
    }
    /* One operation owns every sample. Only external tensor relocations
     * advance. The coefficients and scratch space are reused. */
    for (u32 i = 1; i < batch; ++i) {
        operation(&g, i, 0, activation ? 7 : stream ? 6 : 2, 1 + 4*i, 4, 0);
        memcpy(d + 48*i, d, 192);
        if (stream) d[48*i + 27] |= ((6*i) & 255) << 4;
        u32 *copy = patch + 7 * (1 + 4*i);
        memcpy(copy, patch + 7, 4 * 28);
        /* Binary patches name B, A, Y. Unary patches name A, Y, table. */
        u32 offset = i * plan.bytes;
        if (binary) nbg_pointwise_offsets(&plan, i, copy + 14 + 4, copy + 7 + 4);
        else copy[7 + 4] = offset;
        copy[7 * (2 + binary) + 4] = offset;
    }
    enum dispatch mode = batch == 1 ? STANDARD : stream ? STREAM_BATCH : BATCH;
    return finish(&g, coeff_bytes, mode, stream || next_extra ? prefix : NULL, next_extra != 0);
}

static void binary_ports(struct graph *g, enum npu_op op, unsigned na, const u32 *a,
                         unsigned nb, const u32 *b, struct sp_fractions f, const struct nbg_pointwise *p)
{
    if (op == NPU_MUL) {
        tensor(g->input, 1, 1, 0, 5, 1, f.left, 0, "input/output[0]");
        tensor(g->input + 28, 1, 1, 0, 5, 1, f.right, 0, "input/output[1]");
    } else {
        matrix(g->input, 1, 1, -1, "input/output[0]");
        matrix(g->input + 28, 1, 1, -1, "input/output[1]");
    }
    tensor(g->output, 1, 1, 0, 5, 1, f.output, 0, "uid_1_out_0");
    extents(g->input, na, a);
    extents(g->input + 28, nb, b);
    extents(g->output, p->rank, p->sizes);
}

/* Only outer axes need separate launches. All use the same program. */
static size_t broadcast(struct npu_buffer out, enum npu_op op, unsigned na, const u32 *a,
                        unsigned nb, const u32 *b, struct sp_fractions f, int shift,
                        const struct nbg_pointwise *p, u32 count,
                        struct shader_operand x, struct shader_operand z)
{
    const u32 bytes = SHADER_DIVISION_STATE_BYTES, span = p->bytes * p->count / count;
    if (count > (UINT32_MAX - 40) / bytes) return 0;
    struct layout layout = {2,1,1,1,count,1 + 4*count,40 + bytes*count,0,0,count,0,0};
    struct graph g = {0};
    if (!begin(&g, out, "f_NCHW", layout)) return 0;
    u32 *state = states(&g, SHADER_BINARY_PROGRAM_BYTES);
    if (!state) return 0;
    *g.sram = SRAM_BASE;
    binary_ports(&g, op, na, a, nb, b, f, p);
    layer(&g, 0, op == NPU_MUL ? "TensorMul" : op == NPU_SUB ? "TensorSub" : "TensorAdd", 1, 1, 1);
    enum sp_op mode = op == NPU_MUL ? SP_MUL : op == NPU_ADD ? SP_ADD : SP_SUB;
    shader_binary(mode, shift, x, z, g.coeff, state + 10);
    const u32 init[] = {1,20,8,UINT32_MAX};
    memcpy(g.patch, init, sizeof init);
    for (u32 i = 0; i < count; ++i) {
        u32 first = 1 + 4*i, lhs, rhs;
        nbg_pointwise_offsets(p, i, &lhs, &rhs);
        operation(&g, i, 0, 1, first, 4, 0);
        g.shader_rows[2*i] = i;
        g.shader_range[2*i+1] = SHADER_BINARY_CODE_BYTES;
        g.ranges[2*i+2] = 40 + i*bytes;
        g.ranges[2*i+3] = bytes;
        if (i) memcpy(state + 10 + i*bytes/4, state + 10, bytes);
        const u32 patch[][7] = {{0,SHADER_DIVISION_PATCH_PROGRAM,0,UINT32_MAX},
                                {0,28,1,0,lhs},{0,76,1,1,rhs},{0,124,2,0,i*span}};
        memcpy(g.patch + 7*first, patch, sizeof patch);
    }
    return seal(&g);
}

/* A repeated row fits in the SP vector file. The other input follows
 * packed row and channel strides. Keep both port ranks visible to links. */
static size_t row_binary(struct npu_buffer out, enum npu_op op, unsigned na, const u32 *a,
                         unsigned nb, const u32 *b, struct sp_fractions f,
                         const struct nbg_pointwise *p, unsigned vector)
{
    struct graph g = {0};
    u32 desc[96], commands[(80 + 16 * 12) / 4];
    enum sp_op mode = op == NPU_MUL ? SP_MUL : op == NPU_SUB ? SP_SUB : SP_ADD;
    u32 rows = p->sizes[1];
    u32 bytes = sp_row(mode, f, vector, p->cols, rows, p->count / rows, desc, commands);
    if (!bytes || !begin(&g, out, "f_NCHW", (struct layout){2,1,1,2,2,6,40+bytes,0,0,0,0,0})) return 0;
    binary_ports(&g, op, na, a, nb, b, f, p);
    layer(&g, 0, op == NPU_MUL ? "TensorMul_SP" : op == NPU_SUB ? "TensorSub_SP" : "TensorAdd_SP", 1, 2, 1);
    operation(&g, 0, 0, 6, 1, 2, 0);
    operation(&g, 1, 0, 6, 3, 3, 1);
    const u32 patch[][7] = {{1,20,8,UINT32_MAX},{0,92,0,0,0,1},{1,24,1,vector},
                            {0,bytes-104-12,0,0,0,1},{1,24,1,!vector},{1,28,2}};
    memcpy(g.patch, patch, sizeof patch);
    memcpy(g.descriptor, desc, sizeof desc);
    *g.sram = desc[14] + 0xa00;
    u32 *state = states(&g, 0);
    if (!state) return 0;
    memcpy(state + 10, commands, bytes);
    g.ranges[2] = 40;
    g.ranges[3] = 104;
    g.ranges[4] = 144;
    g.ranges[5] = bytes - 104;
    return seal(&g);
}

size_t npu_half_binary(struct npu_buffer out, enum npu_op op, unsigned na, const u32 *a,
                       unsigned nb, const u32 *b)
{
    if (op != NPU_ADD && op != NPU_SUB) return 0;
    return emit(out, op, na, a, nb, b, (struct sp_fractions){0}, 1, NULL, NULL, 0, 0);
}

size_t npu_binary(struct npu_buffer out, enum npu_op op, unsigned na, const u32 *a,
                  unsigned nb, const u32 *b, int left, int right, int output)
{
    if (op != NPU_ADD && op != NPU_SUB && op != NPU_MUL) return 0;
    struct nbg_pointwise p;
    if (!nbg_pointwise(&p, na, a, nb, b)) return 0;
    u32 i = p.first;
    if (i == 1 && p.count > 2 && p.cols <= 127 && p.sizes[1] <= 8191 && p.count / p.sizes[1] <= 16383) {
        u32 x = elements(na, a), z = elements(nb, b);
        if (x == p.cols || z == p.cols)
            return row_binary(out, op, na, a, nb, b, (struct sp_fractions){left, right, output}, &p, z == p.cols);
    }
    /* Bound the scaled result before conversion to signed 32-bit.
     * A half sum is below 2^17. A signed code product reaches 2^30. */
    int64_t shift = op == NPU_MUL ? (int64_t)output - left - right : output;
    struct sp_fractions f = {left,right,output};
    if (shift >= -126 && shift <= (op == NPU_MUL ? 0 : 14)) {
        /* Collapse repeated innermost axes into one vector. The smaller
         * input must then have exactly one code per remaining row. */
        if (p.bytes == 2 && p.count > 1) {
            u32 x = elements(na, a), z = elements(nb, b);
            u32 width = 1, rows = x < z ? x : z;
            for (u32 j = 0; j < p.rank && !(x < z ? p.left[j] : p.right[j]); ++j)
                width *= p.sizes[j];
            if ((x == p.count || z == p.count) && width > 1 && width <= UINT16_MAX &&
                rows <= UINT16_MAX && p.count / width == rows)
                return broadcast(out, op, na, a, nb, b, f, (int)shift, &p, 1,
                                 (struct shader_operand){x < z ? 1 : width,rows,1},
                                 (struct shader_operand){x < z ? width : 1,rows,1});
        }
        /* Adjacent crossed axes select rows and planes. */
        if (i && i + 1 < p.rank && p.bytes / 2 <= UINT16_MAX &&
            p.sizes[i] <= UINT16_MAX && p.sizes[i+1] <= UINT16_MAX &&
            ((p.left[i] && !p.right[i] && !p.left[i+1] && p.right[i+1]) ||
             (!p.left[i] && p.right[i] && p.left[i+1] && !p.right[i+1]))) {
            u32 rows = p.sizes[i], planes = p.sizes[i+1];
            struct shader_operand x = {p.bytes / 2,rows,1}, z = {p.bytes / 2,1,planes};
            p.first += 2;
            return broadcast(out, op, na, a, nb, b, f, (int)shift, &p, p.count / rows / planes,
                             p.left[i] ? x : z, p.left[i] ? z : x);
        }
    }
    return emit(out, op, na, a, nb, b, f, 0, NULL, NULL, 0, 0);
}

size_t npu_chain(struct npu_buffer out, enum npu_op op, unsigned rank, const u32 *sizes,
                 int x, int z, int w, int middle, int output)
{
    if (op < NPU_MUL_ADD || op > NPU_ADD_MUL_RHS) return 0;
    struct sp_fractions first = {x, z, middle}, second = {w, middle, output};
    return emit(out, op, rank, sizes, rank, sizes, first, 0, &second, NULL, 0, 0);
}

static int byte_affine(struct npu_affine q, int sign);
static u32 bits(float x);

static size_t convert(struct npu_buffer out, unsigned rank, const u32 *sizes, int fraction,
                      int from_fixed, int relu, const struct npu_affine *q, int sign)
{
    struct nbg_pointwise p;
    if (!nbg_pointwise(&p, rank, sizes, rank, sizes) || p.count > UINT32_MAX / 192) return 0;
    struct graph g = {0};
    struct layout layout = {1,1,1,1,p.count,1 + 3*p.count,40 + 104*p.count,0,0,0,0,0};
    if (!begin(&g, out, "f_NCHW", layout)) return 0;
    const char *src = "input/output[0]", *dst = "uid_1_out_0";
    tensor(from_fixed ? g.input : g.output, 1, 1, 0, 5, 1, fraction, 0, from_fixed ? src : dst);
    u32 *other = from_fixed ? g.output : g.input;
    if (q) tensor(other, 1, 1, 0, 2+sign, 2, bits(q->scale), q->zero, from_fixed ? dst : src);
    else matrix(other, 1, 1, -1, from_fixed ? dst : src);
    extents(g.input, rank, sizes);
    extents(g.output, rank, sizes);
    layer(&g, 0, "TensorConvert_SP", 1, 1, 1);
    *g.sram = SRAM_BASE;
    memcpy(g.patch, (u32[7]){1,20,8,UINT32_MAX}, 28);
    u32 input = q && !from_fixed ? p.bytes/2 : p.bytes;
    u32 output = q && from_fixed ? p.bytes/2 : p.bytes;
    for (u32 i = 0; i < p.count; ++i) {
        u32 first = 1 + 3*i;
        operation(&g, i, 0, 6, first, 3, 0);
        const u32 patch[][7] = {{0,92,0,0,0,1},{1,24,1,0,i*input},{1,28,2,0,i*output}};
        memcpy(g.patch + 7*first, patch, sizeof patch);
        u32 *d = g.descriptor + i*48;
        if (!sp_convert(p.rows, p.cols, p.channels, fraction, from_fixed, q, sign, d)) return 0;
        /* The converter already clamps the scaled value before rounding. */
        if (relu) d[30] = 0;
        d[27] |= ((4*i) & 255) << 4;
    }
    u32 prefix[18];
    sp_scale_program(prefix, 0);
    return finish(&g, 0, UNARY, prefix, 0);
}

size_t npu_convert_bytes(struct npu_buffer out, unsigned rank, const u32 *sizes,
                         struct npu_affine q, int sign, int fraction, int narrow)
{
    if (!byte_affine(q, sign)) return 0;
    return convert(out, rank, sizes, fraction, narrow, 0, &q, sign);
}

static size_t convert_half(struct npu_buffer out, unsigned rank, const u32 *sizes, int input, int output, int relu)
{
    /* Keep 2^-input normal and 65504 * 2^output finite in binary32. */
    if (input == -1 && (unsigned)output <= 112) return convert(out, rank, sizes, output, 0, relu, NULL, 0);
    if (output == -1 && (unsigned)input <= 126) return convert(out, rank, sizes, input, 1, relu, NULL, 0);
    return 0;
}

size_t npu_convert(struct npu_buffer out, unsigned rank, const u32 *sizes, int input, int output)
{
    return convert_half(out, rank, sizes, input, output, 0);
}

size_t npu_activation(struct npu_buffer out, enum npu_op op, unsigned rank, const u32 *sizes,
                      int input, int output)
{
    if (op == NPU_RELU) return convert_half(out, rank, sizes, input, output, 1);
    if (op < NPU_SIGMOID || op > NPU_SWISH || input < -1 || input > 15 ||
        output < -1 || output > 15 || (op == NPU_SWISH && input < 0) ||
        (input >= 0 && output < 0)) return 0;
    return emit(out, op, rank, sizes, rank, sizes, (struct sp_fractions){input, 0, output},
                output < 0, NULL, NULL, 0, 0);
}

size_t npu_pointwise(struct npu_buffer out, enum npu_op op, unsigned rank, const u32 *sizes, int fraction)
{
    if (op >= NPU_SIGMOID)
        return npu_activation(out, op, rank, sizes, op == NPU_SWISH ? fraction : -1,
                              op == NPU_TANH && !fraction ? -1 : fraction);
    if (op >= NPU_MUL_ADD && op <= NPU_ADD_MUL_RHS)
        return npu_chain(out, op, rank, sizes, 13, 12, 13, 12, fraction);
    struct sp_fractions f = {op == NPU_MUL ? 13 : fraction, 12, fraction};
    return emit(out, op, rank, sizes, rank, sizes, f, 0, NULL, NULL, 0, 0);
}

/* NCHW outputs are consecutive planes. All banks consume the same
 * complete input, and each result is rounded only once. The emulator
 * can regenerate one bank at a time in the existing decode workspace. */
size_t npu_conv_banks(struct npu_buffer out, const struct npu_conv *c, u32 xs, u32 ys, const u32 *shape,
                      int (*decode)(const void *, unsigned, struct npu_conv *), const void *context)
{
    u32 block = npu_conv_block(c);
    if (!block || block >= c->outputs || (!decode && (!c->weights || !c->bias))) return 0;
    u32 steps = 1 + (c->outputs - 1) / block;
    if (steps > UINT32_MAX / 192 || steps > out.bytes / 192) return 0;
    u32 width = npu_conv_width(c), height = npu_conv_height(c);
    struct graph g = {0};
    struct layout layout = {1,1,1,1,steps,1+4*steps,40+32*steps,steps,0,0,0,0};
    if (!begin(&g, out, "conv_NCHW", layout)) return 0;
    if (!conv_ports(&g, c, xs, ys, shape)) return 0;
    layer(&g, 0, "ConvolutionReluPoolingLayer2", c->channel_scale ? 6 : 2, 1, 1);
    memcpy(g.patch, (u32[7]){1,20,8,UINT32_MAX}, 28);
    u32 bytes = 0, k = c->kernel ? c->kernel : 3;
    for (u32 i = 0; i < steps; ++i) {
        u32 first = i * block;
        struct npu_conv part = *c;
        part.outputs = c->outputs - first;
        if (part.outputs > block) part.outputs = block;
        if (decode) {
            if (!decode(context, i, &part)) return 0;
        } else {
            part.weights += (size_t)first * c->inputs * k * k;
            part.bias += first;
            if (part.channel_scale) part.channel_scale += first;
        }
        u32 sram, size = npu_conv_lower(&part, g.descriptor + 48*i,
                                        (uint8_t *)g.coeff + bytes, g.capacity - bytes, &sram, NULL);
        if (!size) return 0;
        if (*g.sram < sram) *g.sram = sram;
        g.coeff_range[2*i] = bytes;
        g.coeff_range[2*i + 1] = size;
        bytes += size;
        operation(&g, i, 0, 2, 1 + 4*i, 4, 0);
        u32 offset = first * width * height * (c->accumulator ? 2 : 1);
        const u32 patch[][7] = {{0,20,0,0,0,1},{1,24,1},{1,28,2,0,offset},{1,20,5,i,0,1}};
        memcpy(g.patch + 7 * (1 + 4*i), patch, sizeof patch);
    }
    return finish(&g, bytes, STANDARD, NULL, 0);
}

size_t npu_convolution(struct npu_buffer out, const struct npu_conv *c)
{
    return npu_encode_conv(out, c, NULL);
}

size_t npu_encode_conv(struct npu_buffer out, const struct npu_conv *c, const u32 *shape)
{
    if (!c) return 0;
    u32 input, output;
    memcpy(&input, &c->input_scale, 4);
    memcpy(&output, &c->output_scale, 4);
    /* Keep the original single launch whenever the actual encoded
     * stream fits, even if the worst-case bound needs several banks. */
    size_t size = npu_reencode_conv(out, c, input, output, shape);
    return size ? size : npu_conv_banks(out, c, input, output, shape, NULL, NULL);
}

/* Reconstruct the stored scales after decoding the fused multiplier. */
size_t npu_reencode_conv(struct npu_buffer out, const struct npu_conv *c,
                         u32 in_scale, u32 out_scale, const u32 *shape)
{
    if (!c) return 0;
    return emit(out, NPU_CONV, 4, shape, 0, NULL, (struct sp_fractions){0}, 0, NULL, c, in_scale, out_scale);
}

static u32 bits(float x)
{
    u32 word;
    memcpy(&word, &x, sizeof word);
    return word;
}

static int image_scales(const struct npu_affine q[3], int sign)
{
    int bias = sign ? 128 : 0;
    for (unsigned i = 0; i < 3; ++i)
        if (q[i].zero < -bias || q[i].zero > 255 - bias ||
            !(q[i].scale > 0 && __builtin_isfinite(q[i].scale))) return 0;
    return 1;
}

static void byte_ports(struct graph *g, unsigned rank, const u32 *shape,
                       const struct npu_affine q[3], int sign, int channel)
{
    tensor(g->input, 1, 1, 1, 2 + sign, 2, bits(q[0].scale), q[0].zero, "input/output[0]");
    tensor(g->input+28, 1, 1, 1, 2 + sign, 2, bits(q[1].scale), q[1].zero, "input/output[1]");
    tensor(g->output, 1, 1, 1, 2 + sign, 2, bits(q[2].scale), q[2].zero, "uid_1_out_0");
    extents(g->input, rank, shape);
    extents(g->input + 28, rank, channel ? (u32[]){1, 1, shape[2], 1} : shape);
    extents(g->output, rank, shape);
}

size_t npu_encode_image(struct npu_buffer out, unsigned rank, const u32 *shape, const struct npu_affine q[3],
                        int sign, int channel, enum image_arithmetic mode)
{
    u32 size[3];
    if (!nbg_byte_grid(size, rank, shape) ||
        (channel && (rank != 4 || shape[3] != 1 || size[2] != shape[2]))) return 0;
    u32 w = size[0], h = size[1], c = size[2], zero[3];
    if (!image_scales(q, sign)) return 0;
    int fixed = mode != MUL_FLOAT, add = mode == ADD_Q31;
    struct binary_q31 scale;
    if (fixed && ((add && channel) || !binary_scales(q, add, sign, &scale))) return 0;
    struct graph g = {0};
    struct shader_operand a = {w,h,c}, b = {channel ? 1 : w, channel ? 1 : h, c};
    const u32 bytes = fixed ? BINARY_Q31_STATE_BYTES : SHADER_DIVISION_STATE_BYTES;
    if (!begin(&g, out, add ? "add_NCHW" : "mul_NCHW",
               (struct layout){2,1,1,1,1,5,40 + bytes,0,0,1,0,0})) return 0;
    u32 *state = states(&g, fixed ? BINARY_Q31_PROGRAM_BYTES : SHADER_BINARY_PROGRAM_BYTES);
    if (!state) return 0;
    *g.sram = SRAM_BASE;
    byte_ports(&g, rank, shape, q, sign, channel);
    pass(&g, 0, add ? "AddQ31" : fixed ? "MulQ31" : "TensorMul", 1, 1, 1, 1, 4);
    g.ranges[2] = 40;
    g.ranges[3] = bytes;
    u32 patch = fixed ? BINARY_Q31_PATCH_PROGRAM : SHADER_DIVISION_PATCH_PROGRAM;
    const u32 patches[][7] = {{1,20,8,UINT32_MAX}, {0,patch,0,UINT32_MAX},
                              {0,28,1},{0,76,1,1},{0,124,2}};
    memcpy(g.patch, patches, sizeof patches);
    if (fixed) g.shader_range[1] = shader_binary_q31(size, q, &scale, sign, channel && w*h > 1, g.coeff, state + 10);
    else {
        for (unsigned i = 0; i < 3; ++i) zero[i] = q[i].zero + (sign ? 128 : 0);
        g.shader_range[1] = SHADER_PRODUCT_CODE_BYTES;
        shader_product(a, b, bits(npu_mul_scale(q)), zero, sign, g.coeff, state + 10);
    }
    return seal(&g);
}

/* Two equally shaped, independently quantized images. The NN combines
 * both products in output units before rounding and adding the output zero. */
size_t npu_encode_add(struct npu_buffer out, unsigned rank, const u32 *shape, const struct npu_affine q[3], int sign)
{
    u32 size[3];
    if (!nbg_byte_grid(size, rank, shape)) return 0;
    const int bias = sign ? 128 : 0;
    if (!image_scales(q, sign)) return 0;
    float left = q[0].scale / q[2].scale, right = q[1].scale / q[2].scale;
    /* With a common scale, the exact result is an integer code difference
     * times that scale. Once one step spans the output range, any nonzero
     * difference saturates. Keep the integer calculation exact in SE6M15. */
    int saturated = q[0].scale == q[1].scale && left >= 256;
    if (saturated) left = right = 256;
    if (!__builtin_isnormal(left) || !__builtin_isnormal(right)) return 0;
    u32 a = bits(left), b = bits(right);
    /* A is centered before scaling. B's correction is a separate
     * signed immediate with a biased 5-bit exponent and 9 fraction
     * bits. Round its magnitude once and keep the low byte in both fields. */
    int bz = q[1].zero;
    float correction = bz * right;
    /* Move the integer part to the output zero to keep more fraction
     * bits. Only even shifts commute with nearest-even rounding. */
    int upper = q[2].zero + bias, lower = upper - 255;
    int shift = correction > upper ? upper : correction < lower ? lower : (int)correction;
    shift = saturated ? 0 : shift / 2 * 2;
    correction = __builtin_fabsf(correction - shift);
    u32 offset = 0;
    if (correction) {
        if (correction < 0x1p-14f || correction >= 0x1p16f) return 0;
        u32 mag = bits(correction) - (112u << 23);
        offset = (mag + 0x1fffu + ((mag >> 14) & 1)) >> 14;
    }
    /* The correction and intermediate sums have different precision.
     * Both zero codes must still add to the exact output zero. */
    if (offset >= 31u << 9) return 0;
    float rounded = sp_half(offset << 1);
    if (npu_residual_code(0, (double)bz * right, bz < 0 ? -rounded : rounded) != shift) return 0;
    float hi = 255 - bias - q[0].zero, lo = -(float)(q[0].zero + bias);
    float high = saturated ? hi * left : hi * q[0].scale / q[2].scale;
    float low = saturated ? lo * left : lo * q[0].scale / q[2].scale;
    if (high > NPU_SE6M15_MAX || low < -NPU_SE6M15_MAX ||
        (double)(sign ? 128 : 255) * right > NPU_SE6M15_MAX) return 0;

    struct graph g = {0};
    if (!begin(&g, out, "add_NCHW", (struct layout){2,1,1,1,1,5,72,0,0,0,0,0})) return 0;
    byte_ports(&g, rank, shape, q, sign, 0);
    pass(&g, 0, "TensorAdd", 1, 1, 2, 1, 4);
    const u32 patches[][7] = {{1,20,8,UINT32_MAX},{0,20,0,0,0,1},{1,136,1,1},{1,24,1},{1,28,2}};
    memcpy(g.patch, patches, sizeof patches);

    *g.sram = nbg_add_descriptor(g.descriptor, size, (uint8_t)q[0].zero, upper - shift, a, b, offset,
                                 bits(high), bits(low), sign, bz);
    if (!*g.sram) return 0;
    return finish(&g, 0, STANDARD, NULL, 0);
}

static unsigned projection_loads(const struct npu_linear *l, unsigned rows)
{
    unsigned scratch = npu_projection_window(rows, l->inputs, l->outputs);
    return npu_transpose_tiles(rows, l->inputs, scratch);
}

/* Each strip loads the entire reduction and stores all output channels.
 * Encode each bank once. Later strips reuse the same coefficient table. */
static size_t projection(struct npu_buffer out, const struct npu_linear *l, int fixed,
                         int (*decode)(const void *, unsigned, unsigned, struct npu_linear *),
                         const void *context, int tiled)
{
    u32 rows = l->rows;
    u32 block = tiled ? npu_linear_block(l, &rows) : l->outputs;
    u32 banks = (l->outputs + block - 1) / block;
    u32 loads = projection_loads(l, rows);
    u32 stores = npu_transpose_stores(l->outputs, rows);
    if (!loads || !stores) return 0;
    u32 full = l->rows / rows, tail = l->rows % rows;
    uint64_t total = (uint64_t)full * (loads + banks + stores);
    if (tail) total += projection_loads(l, tail) + banks + npu_transpose_stores(l->outputs, tail);
    if (total > UINT32_MAX / 192 || total > out.bytes / 192) return 0;
    u32 steps = total, passes = banks * (full + !!tail);
    struct layout layout = {1,1,3,3,steps,1 + 4*steps + 2*passes,40 + 32*steps,banks,0,0,0,0};
    struct graph g = {0};
    if (!begin(&g, out, "linear_NCHW", layout)) return 0;
    u32 x = bits(l->input_scale), y = bits(l->output_scale);
    if (fixed) {
        /* Q ports use the same NN multiplier. Admit only exact normal powers of two. */
        if (((x | y) & 0x7fffff) || !(x >> 23) || !(y >> 23)) return 0;
        x = 127 - (x >> 23);
        y = 127 - (y >> 23);
    }
    tensor(g.input, l->inputs, l->rows, 0, 5, fixed ? 1 : 2, x, 0, "input/output[0]");
    tensor(g.output, l->outputs, l->rows, 0, 5, fixed ? 1 : 2, y, 0, "uid_1_out_0");
    const u32 last = UINT32_MAX;
    layer(&g, 0, "TensorTranspose", 2, 1, last);
    layer(&g, 1, "ConvolutionReluPoolingLayer2", 4, 1, last);
    layer(&g, 2, "TensorTranspose", 3, 1, 1);
    memcpy(g.patch, (u32[7]){1,20,8,last}, 28);
    u32 bytes = 0, cache_end = 0;
    u32 *first = g.descriptor + 48 * loads;
    for (u32 i = 0; i < banks; ++i) {
        struct npu_linear part = *l;
        u32 at = i * block, size, used;
        part.rows = rows;
        part.outputs = l->outputs - at;
        if (part.outputs > block) part.outputs = block;
        if (decode) {
            if (!decode(context, loads + i, i, &part)) return 0;
        } else {
            part.weights += at * l->inputs;
            part.bias += at;
            part.weight_scale += at;
        }
        u32 *d = first + 48*i;
        if (!npu_linear_lower(&part, d, (uint8_t *)g.coeff + bytes, g.capacity - bytes, &size, &used)) return 0;
        if (cache_end < d[12]) cache_end = d[12];
        g.coeff_range[2*i] = bytes;
        g.coeff_range[2*i + 1] = size;
        bytes += size;
    }
    u32 index = 0, patch = 1;
    for (u32 base = 0; base < l->rows; base += rows) {
        u32 n = l->rows - base < rows ? l->rows - base : rows;
        u32 scratch = npu_projection_window(n, l->inputs, l->outputs);
        u32 next = SRAM_BASE + npu_transpose_ring(n, l->inputs);
        u32 result = next + npu_transpose_scratch(l->outputs, n);
        if (result < cache_end) result = cache_end;
        u32 end = result + npu_transpose_ring(l->outputs, n);
        if (end > 512*1024) return 0;
        if (*g.sram < end) *g.sram = end;
        loads = npu_transpose_tiles(n, l->inputs, scratch);
        stores = npu_transpose_stores(l->outputs, n);
        for (u32 i = 0; i < loads; ++i, ++index, patch += 4) {
            u32 src, dst;
            if (!npu_transpose_load_tile(g.descriptor + 48*index, n, l->inputs, SRAM_BASE,
                                         scratch, i, &src, &dst)) return 0;
            operation(&g, index, 0, 8, patch, 4, 0);
            const u32 load[][7] = {{0,20,0,0,0,1},{1,24,1,0,2*base*l->inputs + src},
                                   {1,28,8,last,SRAM_BASE + dst},{1,76,8,last,next,1}};
            memcpy(g.patch + patch * 7, load, sizeof load);
        }
        for (u32 i = 0; i < banks; ++i, ++index, patch += 6) {
            u32 *d = g.descriptor + 48*index;
            if (base) memcpy(d, first + 48*i, 192);
            if (banks > 1 || n != rows) npu_linear_extent(d, n, l->outputs);
            operation(&g, index, 1, 2, patch, 6, 1);
            const u32 nn[][7] = {
                {0,20,0,0,0,1},{1,24,8,last,SRAM_BASE},{1,84,8,last,next,1},
                {1,28,8,last,result + 2*n*i*block},{1,76,8,last,end,1},{1,20,5,i,0,1}
            };
            memcpy(g.patch + patch * 7, nn, sizeof nn);
        }
        for (u32 i = 0; i < stores; ++i, ++index, patch += 4) {
            u32 row;
            if (!npu_transpose_store_tile(g.descriptor + 48*index, l->outputs, n, result, i, &row)) return 0;
            operation(&g, index, 2, 8, patch, 4, 2);
            const u32 store[][7] = {{0,20,0,0,0,1},{1,24,8,last,result + 2*row*n},
                                    {1,84,8,last,end,1},{1,28,2,0,2*(base*l->outputs + row)}};
            memcpy(g.patch + patch * 7, store, sizeof store);
        }
    }
    return finish(&g, bytes, STANDARD, NULL, 0);
}

size_t npu_reencode_projection(struct npu_buffer out, const struct npu_linear *l, int fixed,
                               int (*decode)(const void *, unsigned, unsigned, struct npu_linear *),
                               const void *context)
{
    if (!l || !l->inputs || l->inputs > NPU_LINEAR_FEATURES || !l->outputs || l->outputs > NPU_LINEAR_FEATURES ||
        !l->rows || l->rows > UINT32_MAX / 2 / l->inputs || l->rows > UINT32_MAX / 2 / l->outputs ||
        (!decode && (!l->weights || !l->bias || !l->weight_scale))) return 0;
    /* Try the original schedule first. Its actual compressed size can
     * fit even when the worst-case stream would need several banks. */
    size_t size = projection(out, l, fixed, decode, context, 0);
    return size ? size : projection(out, l, fixed, decode, context, 1);
}

size_t npu_encode_projection(struct npu_buffer out, const struct npu_linear *l, int fixed)
{
    return npu_reencode_projection(out, l, fixed, NULL, NULL);
}

size_t npu_projection(struct npu_buffer out, const struct npu_linear *l)
{
    return npu_encode_projection(out, l, 0);
}

size_t npu_matmul(struct npu_buffer out, unsigned na, const u32 *a, unsigned nb, const u32 *b,
                  int left, int right, int result, int relu)
{
    struct nbg_matmul_batch plan;
    if (!nbg_matmul_batch(&plan, na, a, nb, b) ||
        plan.count > UINT32_MAX / 192 || plan.count > out.bytes / 192) return 0;
    u32 batch = plan.count, rows = plan.rows, inner = a[0], cols = b[0];
    struct graph g = {0};
    struct layout layout = {2,1,1,1,batch,1 + 4 * batch,48 + 24 * batch,0,0,0,0,0};
    if (!begin(&g, out, "f_NCHW", layout)) return 0;
    *g.sram = nbg_matmul_descriptor(g.descriptor, rows, inner, cols, nbg_matmul_shift(left, right, result), relu);
    if (!*g.sram) return 0;
    tensor(g.input, inner, a[1], 0, 5, 1, left, 0, "input/output[0]");
    tensor(g.input + 28, cols, inner, 0, 5, 1, right, 0, "input/output[1]");
    tensor(g.output, cols, a[1], 0, 5, 1, result, 0, "uid_1_out_0");
    extents(g.input, na, a);
    extents(g.input + 28, nb, b);
    extents(g.output, plan.rank, plan.sizes);
    if (relu) layer(&g, 0, "BatchGemmReluPooling", NBG_MATMUL_RELU_ID, 1, 1);
    else layer(&g, 0, "BatchGemm", 1, 1, 1);
    memcpy(g.patch, (u32[7]){1,20,8,UINT32_MAX}, 28);
    for (u32 i = 0; i < batch; ++i) {
        if (i) memcpy(g.descriptor + i * 48, g.descriptor, 192);
        operation(&g, i, 0, 2, 1 + 4 * i, 4, 0);
        u32 x, z;
        nbg_matmul_offsets(&plan, i, inner, &x, &z);
        const u32 patches[][7] = {{0,20,0,0,0,1},{1,136,1,0,x},
                                  {1,24,1,1,z},{1,28,2,0,2*i*rows*cols}};
        memcpy(g.patch + 7 * (1 + 4 * i), patches, sizeof patches);
    }
    return finish(&g, 0, BATCH, NULL, 0);
}

size_t npu_reencode_subsample2(struct npu_buffer out, const struct npu_conv c[2],
                               u32 input, u32 output)
{
    struct graph g = {0};
    struct layout layout = {1,1,2,2,2,11,96,2,0,0,0,0};
    if (!begin(&g, out, "conv3x3_NCHW", layout)) return 0;
    u32 ring = npu_subsample2_lower(c, g.descriptor, (uint8_t *)g.coeff, g.capacity, g.coeff_range, g.sram);
    if (!ring) return 0;
    tensor(g.input, c[0].width, c[0].height, c[0].inputs, 2, 2, input, c[0].input_zero, "input/output[0]");
    tensor(g.output, (c[1].width+1)/2, (c[1].height+1)/2, c[1].outputs, 2, 2, output, 0, "uid_1_out_0");
    pass(&g, 0, "ConvolutionReluPoolingLayer2", 8, 3, 2, 1, 5);
    pass(&g, 1, "ConvolutionReluPoolingLayer2", 9, 1, 2, 6, 5);
    const u32 last = UINT32_MAX, start = SRAM_BASE, end = start + ring;
    const u32 patches[][7] = {
        {1,20,8,last},
        {0,20,0,0,0,1},{1,24,1},{1,28,8,last,start},{1,76,8,last,end,1},{1,20,5,0,0,1},
        {0,20,0,0,0,1},{1,24,8,last,start},{1,84,8,last,end,1},{1,28,2},{1,20,5,1,0,1}
    };
    memcpy(g.patch, patches, sizeof patches);
    return finish(&g, g.coeff_range[2] + g.coeff_range[3], BATCH, NULL, 0);
}

size_t npu_subsample2(struct npu_buffer out, const struct npu_conv c[2])
{
    return c ? npu_reencode_subsample2(out, c, bits(c[0].input_scale), bits(c[1].output_scale)) : 0;
}

size_t npu_reencode_dual(struct npu_buffer out, const struct npu_conv c[2],
                         const u32 input[2], const u32 output[2])
{
    struct graph g = {0};
    struct layout layout = {2,2,2,2,2,9,96,2,0,0,0,0};
    if (!c || !input || !output || c[0].accumulator || c[1].accumulator ||
        !!c[0].channel_scale != !!c[1].channel_scale ||
        !begin(&g, out, "dual_NCHW", layout)) return 0;
    int sign = c[0].channel_scale != NULL;
    u32 bytes = 0;
    memcpy(g.patch, (u32[7]){1,20,8,UINT32_MAX}, 28);
    for (u32 i = 0; i < 2; i++) {
        const struct npu_conv *v = c + i;
        /* A dual launch cannot borrow its peer's decode workspace. */
        u32 k = v->kernel ? v->kernel : 3;
        if (v->groups <= 1 && (uint64_t)v->inputs * v->outputs * k * k > NPU_CONV_WEIGHTS) return 0;
        u32 sram, size = npu_conv_lower(v, g.descriptor + 48*i, (uint8_t *)g.coeff + bytes,
                                        g.capacity - bytes, &sram, NULL);
        if (!size) return 0;
        const char *x[] = {"input/output[0]","input/output[1]","uid_30000_out_0","uid_30001_out_0"};
        const char *y[] = {"uid_3_out_0","uid_2_out_0","uid_3_out_0ut_0","uid_2_out_0ut_0"};
        tensor(g.input + 28*i, v->width, v->height, v->inputs, 2 + sign, 2, input[i],
               sign ? (int8_t)v->input_zero : v->input_zero, x[i + 2*sign]);
        tensor(g.output + 28*i, npu_conv_width(v), npu_conv_height(v), v->outputs, 2 + sign, 2, output[i],
               sign ? (int8_t)v->output_zero : v->output_zero, y[i + 2*sign]);
        pass(&g, i, "ConvolutionReluPoolingLayer2", (sign ? 12 : 4) + i, 3 - i, 2, 1 + 4*i, 4);
        const u32 patches[][7] = {{0,20,0,0,0,1},{1,24,1,i},{1,28,2,i},{1,20,5,i,0,1}};
        memcpy(g.patch + 7 * (1 + 4*i), patches, sizeof patches);
        if (*g.sram < sram) *g.sram = sram;
        g.coeff_range[2*i] = bytes;
        g.coeff_range[2*i + 1] = size;
        bytes += size;
    }
    return finish(&g, bytes, BATCH, NULL, 0);
}

size_t npu_dual(struct npu_buffer out, const struct npu_conv c[2])
{
    if (!c) return 0;
    const u32 input[] = {bits(c[0].input_scale), bits(c[1].input_scale)};
    const u32 output[] = {bits(c[0].output_scale), bits(c[1].output_scale)};
    return npu_reencode_dual(out, c, input, output);
}

size_t npu_deep(struct npu_buffer out, u32 rows, u32 cols)
{
    struct graph g = {0};
    struct layout layout = {3,1,4,4,4,23,144,1,0,0,0,0};
    if (!begin(&g, out, "f_NCHW", layout) || g.capacity < 4160 ||
        !npu_deep_lower(rows, cols, g.descriptor, g.patch, g.coeff, g.sram)) return 0;
    matrix(g.input, cols, rows, 13, "input/output[0]");
    matrix(g.input + 28, cols, rows, 12, "input/output[1]");
    matrix(g.input + 56, cols, rows, 13, "input/output[2]");
    matrix(g.output, cols, rows, 10, "uid_1_out_0");
    pass(&g, 0, "TensorMul", 4, 4, 2, 1, 5);
    pass(&g, 1, "TensorAdd", 5, 3, 2, 6, 6);
    pass(&g, 2, "TensorMul", 6, 2, 2, 12, 6);
    pass(&g, 3, "ActivationLayer", 7, 1, 7, 18, 5);
    g.coeff_range[1] = ACT_BYTES;
    return finish(&g, 4160, DEEP, NULL, 0);
}

size_t npu_glu(struct npu_buffer out, u32 rows, u32 cols, unsigned input_fl, unsigned output_fl)
{
    struct graph g = {0};
    u32 steps = npu_glu_sliced(rows, cols) ? 3 : 1;
    struct layout layout = {1,1,steps,steps,steps,5*steps,40+4*NPU_GLU_PREFIX_WORDS+32*steps,0,0,0,0,0};
    if (!begin(&g, out, "f_NCHW", layout) ||
        !npu_glu_lower(rows, cols, input_fl, output_fl, g.descriptor, g.operation, g.patch, g.ranges,
                       g.coeff, g.sram)) return 0;
    matrix(g.input, cols, rows, input_fl, "input/output[0]");
    matrix(g.output, cols/2, rows, output_fl, "uid_1_out_0");
    for (u32 i = 0; i + 1 < steps; ++i) layer(&g, i, "TensorStrideSlice", 4 + i, 1, 3);
    layer(&g, steps - 1, "MultiStreamProcessor_SP", 8, 1, UINT32_MAX);
    return states(&g, 0) ? seal(&g) : 0;
}

const char npu_reductions[][sizeof "argmax-last"] = {
    "sum", "mean", "max", "min", "prod", "argmax", "argmin", "argmax-last", "argmin-last",
    "SoftmaxF32", "SoftmaxF16", "SoftmaxBF16"
};

/* V11 holds 64 vectors of 16 plane results. A longer reduction pass
 * would wrap the file and mix sums before the store gets to read it. */
enum { REDUCE_PLANES = 64*16 };

static struct layout reduction(u32 planes)
{
    u32 steps = 2 * ((planes + REDUCE_PLANES - 1) / REDUCE_PLANES);
    return (struct layout){1,1,1,2,steps,1+2*steps,40+104*steps,0,0,0,0,0};
}

static size_t reduce_planes(struct graph *g, enum npu_reduction op, u32 w, u32 h, u32 c,
                            float gain, int xz, int yz)
{
    static const char *const layers[] = {"ReduceSumLayer_SP", "ReduceMeanLayer_SP",
                                         "ReduceMaxLayer_SP", "ReduceMinLayer_SP"};
    layer(g, 0, layers[op], 1, 2, 1);
    const u32 setup[7] = {1,20,8,UINT32_MAX};
    memcpy(g->patch, setup, sizeof setup);
    *g->sram = SRAM_BASE;
    /* Tile dimensions have seven bits each and share 640 bytes. */
    int half = g->input[7] == 1, sign = g->input[7] == 3;
    u32 cell = 1 + half, area = w*h, src = cell*area;
    u32 tx = w < 127 ? w : 127, ty = 640/(tx*cell);
    if (ty > h) ty = h;
    if (ty > 127) ty = 127;
    u32 tile = ty << 25 | tx << 18 | 0x4000;
    u32 shape = h << 19 | w << 6, zero = (uint8_t)xz, s = bits(gain);
    u32 bias = sign * 128, below = xz + bias, above = 255 - below;
    /* Min(x) = -Max(-x). Bit 28 negates the first scale on both passes. */
    u32 negate = op == REDUCE_MIN ? 1u << 28 : 0;
    /* The vector port uses four bytes per element. Both passes retain the
     * same tile shape even though the second reads only one result per plane. */
    const u32 reduce[48] = {
        [0]=0x80100046, [1]=shape | (half ? 5 : sign << 3), [2]=0xf8000000, [3]=shape | half << 2,
        [8]=area << 18 | 0x1000, [15]=0x30000000 | zero << 2, [16]=src << 16 | cell*w, [17]=4*w,
        [18]=0x10000000, [19]=0x03ffffff | (src%64==0) << 26 | (area%16==0) << 27,
        [20]=0x3c000000, [21]=0x03ffffff, [22]=0x20000 | zero,
        [26]=(4*area & 0xffff0000u) | src >> 16, [27]=0x1500b | negate, [28]=0x04000000,
        [29]=half ? 0x7f800000 : bits(above), [30]=half ? 0xff800000 : bits(-(float)below),
        [31]=0x8000, [35]=0x07ffffff
    };
    const u32 store[48] = {
        [0]=0x80100046, [1]=0x80043 | (half ? 16 : sign << 5), [2]=(s >> 23) << 27 | (s & 1) << 26,
        [3]=0x80044, [8]=cell << 16 | 0x1000, [15]=0x80000 | (s & 0x30000000) | (s >> 1 & 63) << 22,
        [16]=0x40004, [17]=(s >> 7) << 24 | cell, [18]=0x10000000, [19]=0x87ffffff,
        [20]=0x30000000, [21]=0x03ffffff, [22]=(s >> 15 & 255) << 18 | 0x20000 | (yz+bias) << 8,
        [27]=0x15000 | negate | (s & (1u << 30)), [28]=0x04000000,
        [29]=0x7f800000, [30]=0xff800000, [31]=0xf800, [35]=0x07ffffff
    };
    for (u32 step = 0, row = 0; step < g->steps; step += 2, row += REDUCE_PLANES) {
        u32 n = c - row < REDUCE_PLANES ? c - row : REDUCE_PLANES;
        u32 first = 1 + 2*step;
        const u32 patch[][7] = {
            {0,92,0,0,0,1},{1,24,1,0,src*row},{0,92,0,0,0,1},{1,28,2,0,cell*row}
        };
        memcpy(g->patch + first*7, patch, sizeof patch);
        operation(g, step, 0, 6, first, 2, 0);
        operation(g, step+1, 0, 6, first+2, 2, 1);
        u32 *d = g->descriptor + 48*step;
        memcpy(d, reduce, sizeof reduce);
        memcpy(d+48, store, sizeof store);
        d[4] = d[48+4] = tile | n;
        d[27] |= ((4*step) & 255) << 4;
        d[48+27] |= ((4*(step+1)) & 255) << 4;
    }
    /* Reduce both axes into V11, then scale each channel on writeback. */
    enum { IO, SCALE = 3, V11 = 11, SUM = 15, MUL = 1, CLAMP = 2 };
    u32 program[36], control = 0x15000410 | (op >= REDUCE_MAX ? 1u << 29 : 0);
    for (u32 i = 0; i < 2; ++i) {
        u32 *p = program + 18*i;
        p[0] = 0x08010e5b;
        p[1] = 4*i;
        sp_pair(p + 2, 1u << 16, i ? 2u << 17 : 0);
        sp_pair(p + 6, 0, 0);
        sp_pair(p + 10, i ? 0x400 : control, 0);
        sp_pair(p + 14, (i ? sp_unit(MUL, IO, SCALE, V11) : sp_unit(CLAMP, SUM, SCALE, IO)) << 16, 0);
    }
    return finish(g, 0, REDUCTION, program, 0);
}

size_t npu_reduce(struct npu_buffer out, enum npu_reduction op, unsigned rank, const u32 *sizes,
                  unsigned out_rank, const u32 *result)
{
    u32 count = elements(rank, sizes), rows = elements(out_rank, result);
    if ((unsigned)op > REDUCE_MIN || !count || !rows || count % rows) return 0;
    u32 cols = count / rows;
    if (cols > 8191) return 0;
    struct graph g = {0};
    if (!begin(&g, out, npu_reductions[op], reduction(rows))) return 0;
    matrix(g.input, 1, 1, -1, "input/output[0]");
    matrix(g.output, 1, 1, -1, "uid_1_out_0");
    extents(g.input, rank, sizes);
    extents(g.output, out_rank, result);
    return reduce_planes(&g, op, cols, 1, rows, op == REDUCE_MEAN ? 1.f / cols : 1, 0, 0);
}

static size_t average_shader(struct npu_buffer out, u32 w, u32 h, u32 c, int sign, struct npu_affine x);
size_t npu_mean_bytes(struct npu_buffer out, const u32 size[3], struct npu_affine x,
                      struct npu_affine y, int sign, int away)
{
    u32 w = size[0], h = size[1], c = size[2];
    if (!w || !h || !c || w > UINT32_MAX/h/c ||
        !byte_affine(x, sign) || !byte_affine(y, sign)) return 0;
    int stream = w <= 8191 && h <= 8191 && c <= 16383;
    if (away) {
        if (x.zero != y.zero || x.scale != y.scale) return 0;
        if (!stream || w*h > (sign ? 16384u : 8192u)) return average_shader(out, w, h, c, sign, x);
    } else if (!stream) return 0;
    int bias = sign * 128;
    int xz = away ? 0 : x.zero, yz = away ? 0 : y.zero;
    u32 area = w*h, below = xz + bias, above = 255 - below;
    u32 bound = above > below ? above : below;
    if (area > (1u << 24) / bound) return 0;
    float gain;
    if (away) {
        /* TFLite averages raw codes. For even N, multiply the
         * reciprocal by 1+4u, u=2^-24. Rounding the division and product
         * leaves a strictly outward error below 7u relative, so exact
         * half ties round away. Other values are at least 1/N from a
         * tie. Odd N has no ties and the ordinary product errs by <3u
         * relative. Both suffice for |mean|*N <= 2^21, i.e.
         * N <= 16384 signed or N <= 8192 unsigned. */
        gain = (area & 1 ? 1.f : 1.f + 0x1p-22f) / area;
    } else gain = (double)x.scale / ((double)y.scale * area);
    if (!__builtin_isnormal(gain) || !__builtin_isfinite(gain * (bound*area))) return 0;

    struct graph g = {0};
    if (!begin(&g, out, away ? "avgpool_NCHW" : "mean_NCHW", reduction(c))) return 0;
    tensor(g.input, w, h, c, 2+sign, 2, bits(x.scale), x.zero, "input/output[0]");
    tensor(g.output, 1, 1, c, 2+sign, 2, bits(y.scale), y.zero, "uid_1_out_0");
    return reduce_planes(&g, REDUCE_MEAN, w, h, c, gain, xz, yz);
}

size_t npu_encode_softmax(struct npu_buffer out, unsigned rank, const u32 *sizes,
                          const struct npu_affine *x, int sign, unsigned cols, int row, int codes)
{
    u32 count = elements(rank, sizes);
    float scale = x ? x->scale : 0;
    int zero = x ? x->zero : 0;
    if (!count || (!x && (codes || sign)) || (x && (!byte_affine(*x, sign) ||
        !__builtin_isnormal(scale) || !__builtin_isfinite(scale * 255)))) return 0;
    if (row) cols = count;
    if (!cols) cols = sizes[0];
    if (count % cols) return 0;
    u32 rows = count / cols;
    struct graph g = {0};
    u32 blocks = softmax_blocks(rows, cols, scale != 0), steps = blocks * SOFTMAX_STEPS;
    struct layout layout = {1,1,1,SOFTMAX_STEPS,steps,1 + blocks * SOFTMAX_PATCHES,
                            40 + 32 * steps + blocks * SOFTMAX_PROGRAM_BYTES,2,0,0,0,0};
    if (!blocks || !begin(&g, out, "f_NCHW", layout) || g.capacity < SOFTMAX_COEFF_BYTES ||
        !softmax_lower(rows, cols, scale, zero, sign, codes, g.descriptor, g.patch, g.coeff, g.sram)) return 0;
    if (x) tensor(g.input, cols, rows, 0, 2+sign, 2, bits(scale), zero, "input/output[0]");
    else matrix(g.input, cols, rows, -1, "input/output[0]");
    if (codes) tensor(g.output, cols, rows, 0, 2+sign, 2, bits(0x1p-8f), -128*sign, "uid_1_sub_uid_1_out_0");
    else matrix(g.output, cols, rows, -1, "uid_1_sub_uid_1_out_0");
    extents(g.input, rank, sizes);
    if (!row) extents(g.output, rank, sizes);
    layer(&g, 0, "Softmax2Layer_SP", 1, SOFTMAX_STEPS, 1);
    const u32 counts[] = {2,1,5,2,4};
    for (u32 i = 0, first = 1; i < steps; ++i) {
        u32 step = i % SOFTMAX_STEPS;
        operation(&g, i, 0, 6, first, counts[step], step);
        first += counts[step];
    }
    g.coeff_range[1] = g.coeff_range[3] = ACT_BYTES;
    g.coeff_range[2] = SOFTMAX_TABLE_BYTES;
    return finish(&g, SOFTMAX_COEFF_BYTES, SOFTMAX, NULL, 0);
}

size_t npu_softmax(struct npu_buffer out, unsigned rank, const u32 *sizes)
{
    return npu_encode_softmax(out, rank, sizes, NULL, 0, 0, 0, 0);
}

size_t npu_softmax_bytes(struct npu_buffer out, unsigned rank, const u32 *sizes,
                         struct npu_affine x, int sign, int codes)
{
    return npu_encode_softmax(out, rank, sizes, &x, sign, 0, 0, codes);
}

size_t npu_softmax_u8(struct npu_buffer out, unsigned rank, const u32 *sizes, float scale, unsigned zero)
{
    return npu_softmax_bytes(out, rank, sizes, (struct npu_affine){scale, zero}, 0, 0);
}

size_t npu_softmax_u8_codes(struct npu_buffer out, unsigned rank, const u32 *sizes, float scale, unsigned zero)
{
    return npu_softmax_bytes(out, rank, sizes, (struct npu_affine){scale, zero}, 0, 1);
}

size_t npu_layernorm(struct npu_buffer out, unsigned rank, const u32 *sizes, const float *beta, const float *gamma,
                     unsigned input_fl, unsigned output_fl)
{
    struct graph g = {0};
    u32 count = elements(rank, sizes);
    if (!count) return 0;
    u32 cols = sizes[0], rows = count / cols;
    u32 steps = npu_layernorm_steps(rows, cols);
    if (!steps || !npu_layernorm_parameters(cols, beta, gamma, output_fl)) return 0;
    /* The two dynamic inputs start on separate 64-byte boundaries. */
    u32 stride = (cols * 4 + 63) & ~63u;
    struct layout layout = {1,1,1,5,steps,npu_layernorm_patches(rows, cols),
                            npu_layernorm_states(rows, cols),1,2*stride,0,2,0};
    if (!begin(&g, out, "f_NCHW", layout)) return 0;
    u32 *state = states(&g, NPU_LN_COEFF);
    if (!state || !npu_layernorm_lower(rows, cols, g.descriptor, g.operation, g.patch, g.ranges,
                                       state, g.coeff, g.sram, input_fl, output_fl)) return 0;
    matrix(g.input, cols, rows, input_fl, "input/output[0]");
    matrix(g.output, cols, rows, output_fl, "uid_1_out_0");
    extents(g.input, rank, sizes);
    extents(g.output, rank, sizes);
    layer(&g, 0, "LayerNormalizationLayer_SP", 1, 5, 1);
    g.coeff_range[1] = NPU_LN_TABLE;
    g.constant_range[1] = g.constant_range[3] = cols * 4;
    g.constant_range[2] = stride;
    memcpy(g.constants, beta, cols * 4);
    memcpy(g.constants + stride / 4, gamma, cols * 4);
    return seal(&g);
}

size_t npu_pad(struct npu_buffer out, u32 width, u32 height, u32 channels, int32_t position)
{
    return npu_pad_edges(out, width, height, channels, position, (struct npu_border){1,1,1,1,0});
}

static size_t window(struct npu_buffer out, struct npu_pool2d p, const struct npu_border *border,
                     u32 scale, unsigned zero)
{
    struct graph g = {0};
    const u32 fixed = border || p.kind == NPU_AVERAGE_POOL;
    struct layout layout = {1,1,1,1,1,4+fixed,72,fixed,0,0,0,0};
    if (!begin(&g, out, "f_NCHW", layout)) return 0;
    u32 bytes = g.capacity, width, height;
    if (!npu_window_lower(p, border, g.descriptor, g.coeff, g.sram, &bytes, &width, &height)) return 0;
    if (fixed) g.coeff_range[1] = bytes;
    u32 format = fixed ? 5 : p.kind == NPU_MAX_POOL ? 1 : 2 + (p.kind == NPU_MAX_POOL_I8);
    u32 quant = fixed ? 1 : format == 1 ? 0 : 2;
    tensor(g.input, p.width, p.height, p.channels, format, quant,
           fixed ? (u32)p.input_fl : scale, zero, "input/output[0]");
    tensor(g.output, width, height, p.channels, format, quant,
           fixed ? (u32)p.output_fl : scale, zero, "uid_1_out_0");
    const char *name = border ? "TensorPadOperation2" : fixed ? "ConvolutionReluPoolingLayer2" : "Max Pooling";
    pass(&g, 0, name, fixed && !border ? 3 : 1, 1, 2, 1, 3+fixed);
    const u32 patch[][7] = {{1,20,8,UINT32_MAX},{0,20,0,0,0,1},{1,24,1},{1,28,2},{1,20,5,0,0,1}};
    memcpy(g.patch, patch, layout.patches * sizeof *patch);
    return finish(&g, bytes, EXTERNAL_COPY, NULL, 0);
}

size_t npu_pool2d(struct npu_buffer out, struct npu_pool2d p)
{
    if (p.kind != NPU_MAX_POOL && p.kind != NPU_AVERAGE_POOL) return 0;
    return window(out, p, NULL, bits(1.0f), 0);
}

size_t npu_maxpool_bytes(struct npu_buffer out, struct npu_pool2d p, struct npu_affine q)
{
    int sign = p.kind == NPU_MAX_POOL_I8;
    if ((!sign && p.kind != NPU_MAX_POOL_U8) || !__builtin_isnormal(q.scale) || q.scale < 0 ||
        q.zero < -128*sign || q.zero > 255-128*sign) return 0;
    return window(out, p, NULL, bits(q.scale), q.zero);
}

size_t npu_maxpool_u8(struct npu_buffer out, struct npu_pool2d p, float scale, unsigned zero)
{
    if (p.kind != NPU_MAX_POOL_U8 || zero > UINT8_MAX) return 0;
    return npu_maxpool_bytes(out, p, (struct npu_affine){scale, zero});
}

size_t npu_pad_edges(struct npu_buffer out, u32 width, u32 height, u32 channels,
                     int32_t position, struct npu_border b)
{
    struct npu_pool2d p = {NPU_AVERAGE_POOL,width,height,channels,3,3,1,position,position,{0}};
    return window(out, p, &b, 0, 0);
}

struct packed_image { u32 width, rows, tail, tail_start; };

static struct packed_image packed_image(u32 count, unsigned rank, const u32 *sizes)
{
    /* A packed row and its row count each occupy 16 bits. Prefer the
     * fewest rows, then coalesce complete inner axes when they divide
     * the tensor more naturally. A 2^15-wide strip covers any remaining
     * 31-bit element count with at most one final short row. */
    u32 rows = (count - 1) / UINT16_MAX + 1;
    if (count % rows) {
        rows = 1;
        for (unsigned i = rank; i && count / rows > UINT16_MAX; --i) rows *= sizes[i - 1];
    }
    u32 width = rows <= UINT16_MAX ? count / rows : 1u << 15;
    u32 tail = count % width;
    return (struct packed_image){width, count / width, tail, tail ? count - tail : 0};
}

/* Each coefficient row occupies whole 64-byte fetch blocks. The
 * following program begins at the next 256-byte boundary. */
static int end_coefficients(struct graph *g, u32 bytes)
{
    u32 pos = (u32)(g->coeff - g->base) * 4;
    u32 gap = (-(pos + bytes)) & 255;
    if (gap > g->capacity - bytes) return 0;
    section(g->base, g->tail, NBG_COEFF, pos, bytes, 1);
    g->tail += ENTRY;
    memset(g->coeff + bytes/4, 0, gap);
    u32 padded = bytes + gap;
    g->coeff += padded / 4;
    g->capacity -= padded;
    return 1;
}

static u32 *shader_graph(struct graph *g, struct npu_buffer out, const char *name, u32 id,
                         u32 state_bytes, u32 code_bytes, u32 patch_offset,
                         const struct nbg_span *table, u32 tables, u32 division,
                         u32 input_offset, u32 output_offset, u32 inputs)
{
    u32 steps = 1 + !!input_offset, patches = 2 + inputs + tables + division;
    struct layout layout = {inputs,1,1,1,steps,1 + patches*steps,40 + state_bytes*steps,
                            tables,64 * division,steps,division,0};
    if (!code_bytes || !begin(g, out, "f_NCHW", layout)) return NULL;
    if (tables) {
        u32 bytes = 0;
        for (u32 i = 0; i < tables; ++i) {
            size_t length = table[i].bytes;
            if (!table[i].data || !length || length > g->capacity - bytes) return NULL;
            uint64_t size = (length + UINT64_C(63)) & ~UINT64_C(63);
            if (size > g->capacity - bytes) return NULL;
            uint8_t *dst = (uint8_t *)g->coeff + bytes;
            g->coeff_range[2*i] = bytes;
            g->coeff_range[2*i+1] = length;
            memcpy(dst, table[i].data, length);
            memset(dst + length, 0, size - length);
            bytes += size;
        }
        if (!end_coefficients(g, bytes)) return NULL;
    }
    u32 *state = states(g, (code_bytes + 255) & ~255u);
    if (!state) return NULL;
    layer(g, 0, name, id, 1, 1);
    *g->sram = SRAM_BASE;
    memcpy(g->patch, (u32[7]){1,20,8,UINT32_MAX}, 28);
    for (u32 i = 0; i < steps; ++i) {
        u32 first = 1 + patches*i, offset = i * input_offset;
        operation(g, i, 0, 1, first, patches, 0);
        g->shader_rows[2*i] = i;
        g->shader_range[2*i+1] = code_bytes;
        g->ranges[2*i+2] = 40 + i*state_bytes;
        g->ranges[2*i+3] = state_bytes;
        u32 *q = g->patch + 7*first;
        memcpy(q, (u32[7]){0,patch_offset,0,UINT32_MAX}, 28);
        if (division) {
            /* Division reads the numerator first. */
            const u32 patch[][7] = {{0,28,5},{0,76,1,0,offset},{0,124,2,0,i * output_offset},{0,172,6}};
            memcpy(q+7, patch, sizeof patch);
            continue;
        }
        for (u32 j = 0; j < inputs; ++j)
            memcpy(q += 7, (u32[7]){0,28+48*j,1,j,offset}, 28);
        for (u32 j = 0; j < tables; ++j) {
            /* Only full-sized operands extend into a short final row. */
            u32 at = table[j].bytes > offset ? offset : 0;
            memcpy(q += 7, (u32[7]){0,28+48*(inputs+j),5,j,at}, 28);
        }
        memcpy(q+7, (u32[7]){0,28+48*(inputs+tables),2,0,i * output_offset}, 28);
    }
    return state + 10;
}

static size_t average_shader(struct npu_buffer out, u32 w, u32 h, u32 c, int sign, struct npu_affine x)
{
    /* LiteRT adds half the count to a signed 32-bit magnitude.
     * The most negative signed input can reach INT32_MIN. */
    u32 area = w*h;
    if (c > UINT16_MAX || (sign ? 128ull : 255ull)*area + area/2 > (u32)INT32_MAX + sign) return 0;
    struct graph g = {0};
    u32 *state = shader_graph(&g, out, "AveragePool", 1, AVG_STATE_BYTES, AVG_PROGRAM_BYTES,
                              AVG_STATE_BYTES - (74-5)*4, NULL, 0, 0, 0, 0, 1);
    if (!state) return 0;
    g.shader_range[1] = shader_average(area, c, sign, g.coeff, state);
    tensor(g.input, w, h, c, 2+sign, 2, bits(x.scale), x.zero, "input/output[0]");
    tensor(g.output, 1, 1, c, 2+sign, 2, bits(x.scale), x.zero, "uid_1_out_0");
    return seal(&g);
}

static int spatial_axis(u32 size, u32 count, u32 kernel, u32 stride, u32 dilation, u32 pad, int needs_sample)
{
    if (!size || !count || !kernel || !stride || !dilation || size > UINT16_MAX ||
        count > UINT16_MAX || kernel > UINT16_MAX || stride > UINT16_MAX ||
        dilation > UINT16_MAX || pad > UINT16_MAX ||
        (count-1)*stride > UINT32_MAX - kernel*dilation) return 0;
    /* First tap on or after the input edge. Dilation can jump over
     * the entire image even when the intervals overlap. */
    for (u32 i = 0; needs_sample && i < count; ++i) {
        u32 pos = i*stride;
        u32 tap = pos < pad ? (pad-pos+dilation-1)/dilation : 0;
        if (tap >= kernel || pos+tap*dilation-pad >= size) return 0;
    }
    return 1;
}

size_t npu_spatial(struct npu_buffer out, struct npu_spatial s, const void *weights, size_t bytes)
{
    int conv = s.mode <= SP_FILTER_BIAS, bias = s.mode == SP_FILTER_BIAS;
    int embed = s.mode == SP_FILTER || bias;
    int valid = s.mode == SP_MAX || s.mode == SP_AVG;
    if (s.mode > SP_AVG_PAD || !s.group || !s.m || !s.n || !s.c || s.c > UINT16_MAX ||
        s.n > UINT16_MAX/s.m || s.c%s.group || s.m%s.group ||
        (!conv && (s.m != s.c || s.group != s.c)) ||
        !spatial_axis(s.w,s.ow,s.kw,s.sw,s.dw,s.left,valid) ||
        !spatial_axis(s.h,s.oh,s.kh,s.sh,s.dh,s.top,valid)) return 0;
    u32 x[] = {s.w,s.h,s.c,s.n}, y[] = {s.ow,s.oh,s.m,s.n}, w[] = {s.kw,s.kh,s.c/s.group,s.m};
    u32 xn = elements(4,x), yn = elements(4,y), wn = elements(4,w);
    if (!xn || !yn || xn > UINT32_MAX/4 || yn > UINT32_MAX/4 ||
        (conv && (!wn || wn > UINT32_MAX/4 - bias*s.m)) ||
        bytes != (embed ? 4*(wn+bias*s.m) : 0)) return 0;

    struct graph g = {0};
    struct nbg_span table = {weights,bytes};
    /* Four biased filters need 94 instructions, padded to a 256-byte boundary. */
    u32 code[96*4] = {0}, setup[SP_STATE_WORDS(1)];
    u32 size = shader_spatial(s, code, setup), state_bytes = SP_STATE_WORDS(conv)*4;
    if (!size || ((size+255) & ~255u) > sizeof code) return 0;
    u32 *state = shader_graph(&g, out, "Spatial", 1, state_bytes, size, state_bytes - (74-5)*4,
                              &table, embed, 0, 0, 0, 1 + (s.mode == SP_CONV));
    if (!state) return 0;
    memcpy(g.coeff, code, (size+255) & ~255u);
    memcpy(state, setup, state_bytes);
    tensor(g.input, 1, 1, 0, EX_F32, 0, 0x3f800000, 0, "input/output[0]");
    extents(g.input, 4, x);
    if (s.mode == SP_CONV) {
        tensor(g.input+28, 1, 1, 0, EX_F32, 0, 0x3f800000, 0, "input/output[1]");
        extents(g.input+28, 4, w);
    }
    tensor(g.output, 1, 1, 0, EX_F32, 0, 0x3f800000, 0, "uid_1_out_0");
    extents(g.output, 4, y);
    return seal(&g);
}

/* Dispatch one product per batch plane. The caller expands only batch
 * axes with partial reuse. A fully shared matrix uses a zero stride. */
size_t npu_product(struct npu_buffer out, unsigned na, const u32 *a, unsigned nb, const u32 *b,
                   const void *weights, unsigned format, int bias)
{
    struct nbg_matmul_batch plan;
    if (format != EX_F32 && (bias || (format != EX_I32 && format != EX_U32))) return 0;
    if (!nbg_matmul_batch(&plan, na, a, nb, b)) return 0;
    u32 an = elements(na, a), bn = elements(nb, b), yn = elements(plan.rank, plan.sizes);
    if (!an || !bn || !yn || an > UINT32_MAX/4 || bn > UINT32_MAX/4 || yn > UINT32_MAX/4) return 0;
    u32 rows = a[1], k = a[0], cols = b[0];
    u32 ba = an / rows / k, bb = bn / k / cols, batch = yn / rows / cols;
    if ((ba != 1 && ba != batch) || (bb != 1 && bb != batch)) return 0;
    if (bias && (bias != 1 || !weights || bb != 1 || cols > UINT32_MAX/4 - bn)) return 0;
    struct graph g = {0};
    u32 bytes = SHADER_PRODUCT_STATE_BYTES;
    struct nbg_span w = {weights, 4*(bn + (bias ? cols : 0))};
    int integer = format != EX_F32;
    u32 code = shader_matmul_bytes(integer, bias, cols, rows, batch);
    u32 *state = shader_graph(&g, out, bias ? "ProductBias" : "Product", 1, bytes, code, bytes - (74-5)*4,
                              &w, !!weights, 0, 0, 0, weights ? 1 : 2);
    if (!state || !shader_matmul(rows, k, cols, batch, ba, bb, integer, bias, g.coeff, state)) return 0;
    tensor(g.input, 1, 1, 0, format, 0, 0x3f800000, 0, "input/output[0]");
    extents(g.input, na, a);
    if (!weights) {
        tensor(g.input + 28, 1, 1, 0, format, 0, 0x3f800000, 0, "input/output[1]");
        extents(g.input + 28, nb, b);
    }
    tensor(g.output, 1, 1, 0, format, 0, 0x3f800000, 0, "uid_1_out_0");
    extents(g.output, plan.rank, plan.sizes);
    return seal(&g);
}

static int cast_format(unsigned format)
{
    return format == EX_F16 || format == EX_F32 || format == EX_BF16 ||
           (expression_integer(format) && !expression_wide(format));
}

size_t npu_cast(struct npu_buffer out, unsigned rank, const u32 *sizes, unsigned input, unsigned output,
                const struct npu_affine *q)
{
    int xq = q && (input == EX_U8 || input == EX_I8);
    int yq = q && (output == EX_U8 || output == EX_I8);
    if ((q && !xq && !yq) || (xq && !byte_affine(*q, input == EX_I8)) ||
        (yq && !byte_affine(*q, output == EX_I8))) return 0;
    /* 32-bit integers can double-round through binary32 to bfloat16. */
    if (output == EX_BF16 && (input == EX_I32 || input == EX_U32)) return 0;
    if (input == output || !((cast_format(input) && cast_format(output)) ||
                             (expression_integer(input) && expression_integer(output)))) return 0;
    u32 n = elements(rank, sizes), x = nbg_format_bits(input)/8, y = nbg_format_bits(output)/8;
    if (!n || n > UINT32_MAX/x || n > UINT32_MAX/y) return 0;
    struct packed_image im = packed_image(n, rank, sizes);
    /* A wide output descriptor must span the whole port. Flatten an
     * indivisible narrow-to-wide cast onto the split wide-grid launch. */
    if (expression_wide(output) && (expression_wide(input) || im.tail))
        im = (struct packed_image){n, 1, 0, 0};
    struct graph g = {0};
    u32 code[CAST_WORDS] = {0}, bytes = shader_cast_program(input, output, im.width, code);
    u32 *state = shader_graph(&g, out, "Cast", 1, CAST_STATE_BYTES, bytes,
                              CAST_STATE_BYTES - (74-5)*4, NULL, 0, 0, im.tail_start*x, im.tail_start*y, 1);
    if (!state) return 0;
    memcpy(g.coeff, code, (bytes + 255) & ~255u);
    shader_cast_state(input, output, im.width, im.rows, bytes, state);
    if (im.tail) shader_cast_state(input, output, im.tail, 1, bytes, state + CAST_STATE_BYTES/4);
    tensor(g.input, 1, 1, 0, input, xq ? 2 : 0, xq ? bits(q->scale) : 0x3f800000,
           xq ? q->zero : 0, "input/output[0]");
    tensor(g.output, 1, 1, 0, output, yq ? 2 : 0, yq ? bits(q->scale) : 0x3f800000,
           yq ? q->zero : 0, "uid_1_out_0");
    extents(g.input, rank, sizes);
    extents(g.output, rank, sizes);
    return seal(&g);
}

/* Collapse contiguous axes into a matrix. A broadcast may keep its
 * leading or trailing block, but cannot skip a non-unit axis within it. */
static int expression_view(unsigned rank, const u32 *sizes, const struct nbg_tensor *src,
                           u32 total, u32 *row, u32 *view)
{
    if (!src->dimensions) return 1;
    u32 n = elements(src->dimensions, src->sizes);
    if (!n || src->dimensions > rank) return 0;
    u32 width = 1, last = 0;
    for (unsigned i = 0; i < rank; ++i) {
        u32 d = i < src->dimensions ? src->sizes[i] : 1;
        if (d != 1 && d != sizes[i]) return 0;
        if (sizes[i] == 1) continue;
        u32 mode = d == 1 ? READ_COLUMN : READ_ROW;
        if (mode != last) {
            if (*view) return 0; /* More than one change of stride. */
            *view = last;
            last = mode;
        }
        if (!*view) width *= sizes[i];
    }
    if (n == total) return 1;
    if (n == 1) { *view = READ_SCALAR; return 1; }
    if (*row && *row != width) return 0;
    *row = width;
    return 1;
}

size_t npu_expression(struct npu_buffer out, unsigned format, unsigned rank, const u32 *sizes,
                      unsigned runtime, const struct nbg_tensor *sources, unsigned constants,
                      const struct nbg_span *data, unsigned count, const struct shader_node *nodes)
{
    if (!runtime || runtime > 8 || constants > 8 - runtime || (constants && !data)) return 0;
    unsigned inputs = runtime + constants;
    u32 total = elements(rank, sizes), bytes = shader_expression_bytes(format, inputs, count, nodes);
    u32 cell = expression_cell(format);
    if (!total || !bytes || total > UINT32_MAX / cell) return 0;
    unsigned result = expression_result(format, nodes[count-1].op);
    struct packed_image im = packed_image(total, rank, sizes);
    if (expression_wide(result)) im = (struct packed_image){total, 1, 0, 0};
    struct nbg_span table[8];
    uint16_t lanes[8][8];
    u32 repeat[8] = {0}, row = 0;
    for (unsigned i = 0; sources && i < runtime; ++i) {
        if (!expression_view(rank, sizes, sources+i, total, &row, repeat+i)) return 0;
        if (repeat[i] && (expression_wide(format) || format == EX_F16 || format == EX_I32_SCALE)) return 0;
    }
    for (unsigned i = 0; i < constants; ++i) {
        table[i] = data[i];
        if (!data[i].data || !data[i].bytes || data[i].bytes % cell || data[i].bytes > total*cell) return 0;
        unsigned n = data[i].bytes / cell;
        if (n == total) continue;
        repeat[runtime+i] = n == 1 ? READ_SCALAR : READ_ROW;
        if (n == 1 && format == EX_F16) {
            /* A half image load returns eight pixels at once. */
            for (unsigned j = 0; j < 8; ++j) memcpy(lanes[i]+j, data[i].data, cell);
            table[i] = (struct nbg_span){(uint8_t *)lanes[i], sizeof lanes[i]};
        } else if (n > 1) {
            if ((row && n != row) || total % n) return 0;
            row = n;
        }
    }
    if (row) {
        if (row > UINT16_MAX || total/row > UINT16_MAX) return 0;
        im = (struct packed_image){row, total/row, 0, 0};
    }
    struct graph g = {0};
    u32 state_bytes = shader_expression_state_bytes(format, inputs, count, nodes);
    u32 *state = shader_graph(&g, out, "Expression", 1, state_bytes, bytes,
                              state_bytes - (74-5)*4, table, constants, 0, im.tail_start*cell,
                              im.tail_start*expression_cell(result), runtime);
    if (state && im.tail) {
        /* A scalar is the same allocation on the final partial row. */
        for (u32 i = 0; i < runtime; ++i)
            if (repeat[i] == READ_SCALAR) g.patch[7*(4+inputs+i)+4] = 0;
    }
    if (!state || !shader_expression(format, inputs, count, nodes, repeat, im.width, im.rows, g.coeff, state)) return 0;
    if (im.tail && !shader_expression(format, inputs, count, nodes, repeat, im.tail, 1, g.coeff, state + state_bytes/4))
        return 0;
    for (unsigned i = 0; i < runtime; ++i) {
        char name[] = "input/output[0]";
        name[13] += i;
        unsigned type = format == EX_I32_SCALE ? (i ? EX_F32 : EX_I32) :
                        format == EX_F32_MASK ? EX_F32 : format;
        tensor(g.input + 28*i, 1, 1, 0, type, 0, 0x3f800000, 0, name);
        if (sources && sources[i].dimensions)
            extents(g.input + 28*i, sources[i].dimensions, sources[i].sizes);
        else extents(g.input + 28*i, rank, sizes);
    }
    tensor(g.output, 1, 1, 0, result, 0, 0x3f800000, 0, "uid_1_out_0");
    extents(g.output, rank, sizes);
    return seal(&g);
}

size_t npu_topk(struct npu_buffer out, unsigned format, unsigned rank, const u32 *sizes,
                unsigned axis, u32 k, unsigned largest)
{
    u32 count = elements(rank, sizes);
    if (!count || count > UINT32_MAX/expression_cell(format) || axis >= rank || largest > 1 ||
        !k || k > sizes[axis] || count/sizes[axis]*k > UINT32_MAX/8 ||
        (format != EX_F32 && format != EX_I32 && format != EX_U32 && !expression_wide(format))) return 0;
    struct graph g = {0};
    u32 code[160*4] = {0}, setup[TOPK_STATE_WORDS], result[6];
    u32 size = shader_topk(format, count, sizes, axis, k, largest, code, setup);
    u32 *state = shader_graph(&g, out, "TopK", 1, sizeof setup, size, sizeof setup - (74-5)*4,
                              NULL, 0, 0, 0, 0, 1);
    if (!state) return 0;
    memcpy(g.coeff, code, (size+255) & ~255u);
    memcpy(state, setup, sizeof setup);
    tensor(g.input, 1, 1, 0, format, 0, 0x3f800000, 0, "input/output[0]");
    tensor(g.output, 1, 1, 0, EX_I64, 0, 0x3f800000, 0, "uid_1_out_0");
    extents(g.input, rank, sizes);
    memcpy(result, sizes, rank*sizeof(u32));
    result[axis] = k;
    extents(g.output, rank, result);
    return seal(&g);
}

size_t npu_scatter(struct npu_buffer out, struct npu_scatter s)
{
    s.total = elements(s.rank, s.sizes);
    s.indices = elements(s.ir, s.shape);
    if (!s.total || !s.indices || s.mode > SCATTER_MAX || s.axis > s.rank ||
        (s.format != EX_F32 && s.format != EX_I32 && s.format != EX_U32) ||
        (s.index != EX_I32 && s.index != EX_I64) ||
        s.total > UINT32_MAX/4 || s.indices > UINT32_MAX/expression_cell(s.index)) return 0;
    u32 updates[6], n = s.ir;
    if (s.axis < s.rank) {
        if (s.rank != s.ir) return 0;
        for (u32 i = 0; i < n; ++i)
            if (i != s.axis && s.shape[i] > s.sizes[i]) return 0;
        memcpy(updates, s.shape, n*4);
    } else {
        u32 depth = s.shape[0];
        if (depth > s.rank) return 0;
        u32 tail = s.rank-depth;
        n = tail + s.ir-1;
        if (n > 6) return 0;
        memcpy(updates, s.sizes, tail*4);
        memcpy(updates+tail, s.shape+1, (s.ir-1)*4);
        if (!n) updates[n++] = 1;
    }
    s.updates = elements(n, updates);
    if (!s.updates || s.updates > UINT32_MAX/4) return 0;
    struct graph g = {0};
    /* At most 8 grid instructions, 6 axes of 7 setup and 9 index
     * instructions each, and 24 fixed instructions. */
    u32 code[128*4] = {0}, setup[SCATTER_STATE_WORDS];
    u32 bytes = shader_scatter(s, code, setup);
    u32 *state = shader_graph(&g, out, "Scatter", 1, sizeof setup, bytes, sizeof setup - (74-5)*4,
                              NULL, 0, 0, 0, 0, 3);
    if (!state) return 0;
    memcpy(g.coeff, code, (bytes+255) & ~255u);
    memcpy(state, setup, sizeof setup);
    tensor(g.input, 1, 1, 0, s.format, 0, 0x3f800000, 0, "input/output[0]");
    tensor(g.input+28, 1, 1, 0, s.index, 0, 0x3f800000, 0, "input/output[1]");
    tensor(g.input+56, 1, 1, 0, s.format, 0, 0x3f800000, 0, "input/output[2]");
    tensor(g.output, 1, 1, 0, s.format, 0, 0x3f800000, 0, "uid_1_out_0");
    extents(g.input, s.rank, s.sizes);
    extents(g.input+28, s.ir, s.shape);
    extents(g.input+56, n, updates);
    extents(g.output, s.rank, s.sizes);
    return seal(&g);
}

size_t npu_compact(struct npu_buffer out, u32 length)
{
    if (!length || length > UINT32_MAX / 4) return 0;
    u32 code[32*4] = {0}, setup[SCAN_STATE_WORDS];
    u32 bytes = shader_compact(length, code, setup);
    if (!bytes || bytes > sizeof code) return 0;
    struct graph g = {0};
    u32 *state = shader_graph(&g, out, "Compact", 1, sizeof setup, bytes,
                              sizeof setup - (74-5)*4, NULL, 0, 0, 0, 0, 1);
    if (!state) return 0;
    memcpy(g.coeff, code, (bytes+255) & ~255u);
    memcpy(state, setup, sizeof setup);
    tensor(g.input, 1, 1, 0, EX_I32, 0, 0x3f800000, 0, "input/output[0]");
    tensor(g.output, 1, 1, 0, EX_I32, 0, 0x3f800000, 0, "uid_1_out_0");
    extents(g.input, 1, &length);
    extents(g.output, 1, &length);
    return seal(&g);
}

static size_t scan(struct npu_buffer out, unsigned format, unsigned rank, const u32 *sizes,
                   unsigned axis, unsigned reverse, unsigned exclusive, unsigned product,
                   unsigned out_rank, const u32 *result, u32 inner)
{
    u32 count = elements(rank, sizes), rows = result ? elements(out_rank, result) : 0;
    if (!count || count > UINT32_MAX/expression_cell(format) || product > 1 ||
        (result && (product || !rows || count % rows || !inner || rows % inner)) ||
        axis >= rank || reverse > 1 || exclusive > 1 ||
        (format != EX_F32 && format != EX_I32 && format != EX_U32 && !expression_wide(format))) return 0;
    struct graph g = {0};
    /* At most 8 grid + 6 setup + 2 init + 3 load + 5 accumulate + 3 store + 2 loop = 29 instructions. */
    u32 code[32*4] = {0}, setup[SCAN_STATE_WORDS];
    u32 size = shader_scan(format, count, sizes, axis, reverse, exclusive, product, rows, inner, code, setup);
    if (!size) return 0;
    u32 *state = shader_graph(&g, out, rows ? "ReduceSum" : product ? "CumProd" : "CumSum", 1, sizeof setup, size,
                              sizeof setup - (74-5)*4, NULL, 0, 0, 0, 0, 1);
    if (!state) return 0;
    memcpy(g.coeff, code, (size+255) & ~255u);
    memcpy(state, setup, sizeof setup);
    tensor(g.input, 1, 1, 0, format, 0, 0x3f800000, 0, "input/output[0]");
    tensor(g.output, 1, 1, 0, format, 0, 0x3f800000, 0, "uid_1_out_0");
    extents(g.input, rank, sizes);
    extents(g.output, rows ? out_rank : rank, rows ? result : sizes);
    return seal(&g);
}

size_t npu_scan(struct npu_buffer out, unsigned format, unsigned rank, const u32 *sizes,
                unsigned axis, unsigned reverse, unsigned exclusive, unsigned product)
{
    return scan(out, format, rank, sizes, axis, reverse, exclusive, product, 0, NULL, 1);
}

size_t npu_reduce_sum_inner(struct npu_buffer out, unsigned format, unsigned rank, const u32 *sizes,
                            unsigned out_rank, const u32 *result, u32 inner)
{
    if (!result || format == EX_F32) return 0;
    return scan(out, format, rank, sizes, 0, 0, 0, 0, out_rank, result, inner);
}

size_t npu_reduce_sum(struct npu_buffer out, unsigned format, unsigned rank, const u32 *sizes,
                      unsigned out_rank, const u32 *result)
{
    return npu_reduce_sum_inner(out, format, rank, sizes, out_rank, result, 1);
}

size_t npu_softmax_q31(struct npu_buffer out, unsigned rank, const u32 *sizes,
                       struct npu_affine x, int sign, u32 cols, int row, int wide)
{
    u32 count = elements(rank, sizes);
    if (row) cols = count;
    if (!cols && count) cols = sizes[0];
    /* Each term can add 2^19 to the signed sum. The scaling step
     * requires an input multiplier of at least one in Q5.26. */
    if (!count || !cols || count % cols || cols >= 4096 || count/cols > UINT16_MAX ||
        !byte_affine(x, sign) || x.scale < 0x1p-26f || (wide && !sign)) return 0;
    u32 table[256];
    softmax_exp_table(x.scale, table);
    struct graph g = {0};
    u32 state_bytes = SOFTMAX_Q31_STATE_BYTES;
    u32 *state = shader_graph(&g, out, "SoftmaxQ31", 1, state_bytes, SOFTMAX_Q31_PROGRAM_BYTES,
                              state_bytes - (74-5)*4, &(struct nbg_span){(const uint8_t *)table, sizeof table}, 1, 0, 0, 0, 1);
    if (!state) return 0;
    g.shader_range[1] = shader_softmax_q31(count/cols, cols, sign, wide, g.coeff, state);
    tensor(g.input, cols, count/cols, 0, 2+sign, 2, bits(x.scale), x.zero, "input/output[0]");
    if (wide) tensor(g.output, cols, count/cols, 0, EX_I16, 0, bits(1.f), 0, "uid_1_out_0");
    else tensor(g.output, cols, count/cols, 0, 2+sign, 2, bits(0x1p-8f), -128*sign, "uid_1_out_0");
    extents(g.input, rank, sizes);
    if (!row) extents(g.output, rank, sizes);
    return seal(&g);
}

static size_t row_f32(struct npu_buffer out, enum npu_reduction op, unsigned rank, const u32 *sizes,
                      unsigned out_rank, const u32 *result, u32 rows, u32 inner)
{
    u32 count = elements(rank, sizes);
    if (!count || count > UINT32_MAX/4 || !rows || count % rows || !inner || rows % inner) return 0;
    struct graph g = {0};
    int index = op >= REDUCE_ARGMAX && op <= REDUCE_ARGMIN_LAST;
    if (index && rows > UINT32_MAX/8) return 0;
    if (inner > 1 && op >= ROW_SOFTMAX) return 0;
    u32 cols = count / rows, bytes = inner > 1 ? SHADER_REDUCE_INDEX_STATE_BYTES : SHADER_REDUCE_STATE_BYTES;
    if (op > ROW_SOFTMAX) bytes = SHADER_ROUND_STATE_BYTES;
    u32 *state = shader_graph(&g, out, npu_reductions[op], 1, bytes,
                              shader_reduce_bytes(op, rows, cols, inner),
                              bytes - (74-5)*4, NULL, 0, 0, 0, 0, 1);
    if (!state || !shader_reduce(op, rows, cols, inner, g.coeff, state)) return 0;
    tensor(g.input, 1, 1, 0, EX_F32, 0, 0x3f800000, 0, "input/output[0]");
    tensor(g.output, 1, 1, 0, index ? EX_I64 : EX_F32, 0, 0x3f800000, 0, "uid_1_out_0");
    extents(g.input, rank, sizes);
    extents(g.output, out_rank, result);
    return seal(&g);
}

size_t npu_reduce_f32_inner(struct npu_buffer out, enum npu_reduction op, unsigned rank, const u32 *sizes,
                            unsigned out_rank, const u32 *result, u32 inner)
{
    if ((unsigned)op > REDUCE_ARGMIN_LAST) return 0;
    return row_f32(out, op, rank, sizes, out_rank, result, elements(out_rank, result), inner);
}

size_t npu_reduce_f32(struct npu_buffer out, enum npu_reduction op, unsigned rank, const u32 *sizes,
                      unsigned out_rank, const u32 *result)
{
    return npu_reduce_f32_inner(out, op, rank, sizes, out_rank, result, 1);
}

size_t npu_softmax_f32(struct npu_buffer out, enum npu_reduction op, unsigned rank, const u32 *sizes, u32 cols)
{
    u32 count = elements(rank, sizes);
    if (!cols || count % cols || op < ROW_SOFTMAX || op > ROW_SOFTMAX_BF16) return 0;
    return row_f32(out, op, rank, sizes, rank, sizes, count / cols, 1);
}

size_t npu_reciprocal(struct npu_buffer out, unsigned rank, const u32 *sizes, int fraction)
{
    u32 count = elements(rank, sizes);
    if (!count) return 0;
    struct packed_image im = packed_image(count, rank, sizes);
    struct graph g = {0};
    const uint16_t one = 0x3c00;
    u32 *state = shader_graph(&g, out, "TensorDiv", 1, SHADER_DIVISION_STATE_BYTES,
                              SHADER_DIVISION_CODE_BYTES, SHADER_DIVISION_PATCH_PROGRAM,
                              &(struct nbg_span){(const uint8_t *)&one, sizeof one}, 1, 1,
                              im.tail_start*2, im.tail_start*2, 1);
    if (!state || !shader_division(im.width, im.rows, fraction, 0, g.coeff, state)) return 0;
    if (im.tail && !shader_division(im.tail, 1, fraction, 0, g.coeff,
                                    state + SHADER_DIVISION_STATE_BYTES/4)) return 0;
    g.constant_range[1] = 4;
    g.constants[0] = 0x3f800000;
    matrix(g.input, 1, 1, fraction, "input/output[0]");
    /* ONNX Reciprocal lowers to a constant one followed by Divide. */
    if (fraction == -1) g.layer[18] = 2;
    matrix(g.output, 1, 1, fraction == -1 ? -1 : 15, fraction == -1 ? "uid_2_out_0" : "uid_1_out_0");
    extents(g.input, rank, sizes);
    extents(g.output, rank, sizes);
    return seal(&g);
}

size_t npu_unary(struct npu_buffer out, enum shader_op op, unsigned rank, const u32 *sizes)
{
    struct graph g = {0};
    u32 count = elements(rank, sizes);
    if (!count || !shader_code_bytes(op)) return 0;
    struct packed_image im = packed_image(count, rank, sizes);
    int activation = op != SHADER_FLOOR;
    u32 *state = shader_graph(&g, out, activation ? "ActivationLayer" : "TensorRounding", activation,
                              shader_state_bytes(op), shader_code_bytes(op), shader_patch_program(op),
                              NULL, 0, 0, im.tail_start*2, im.tail_start*2, 1);
    if (!state || !shader_elementwise(op, im.width, im.rows, g.coeff, state)) return 0;
    if (im.tail && !shader_elementwise(op, im.tail, 1, g.coeff, state + shader_state_bytes(op)/4)) return 0;
    matrix(g.input, 1, 1, -1, "input/output[0]");
    matrix(g.output, 1, 1, -1, "uid_1_out_0");
    extents(g.input, rank, sizes);
    extents(g.output, rank, sizes);
    return seal(&g);
}

size_t npu_gather(struct npu_buffer out, u32 rows, u32 cols, u32 count, const void *indices)
{
    return npu_gather_axis(out, 2, (u32[]){cols, rows}, 1, 1, &count, count, indices);
}

size_t npu_gather_axis(struct npu_buffer out, unsigned rank, const u32 *sizes, unsigned axis,
                       unsigned index_rank, const u32 *shape, u32 count, const void *indices)
{
    return npu_encode_gather(out, rank, sizes, axis, index_rank, shape, count, EX_F16, GATHER_CONSTANT, indices);
}

/* All 64-bit formats transfer as two adjacent words, including binary64. */
static int gather_type(unsigned type)
{
    return type == EX_F16 || type == EX_F32 || type == EX_I32 || type == EX_U32 ||
           nbg_format_bits(type) == 64;
}

size_t npu_encode_gather(struct npu_buffer out, unsigned rank, const u32 *sizes, unsigned axis,
                         unsigned index_rank, const u32 *shape, u32 count,
                         unsigned type, enum gather_indices format, const void *table)
{
    if (!gather_type(type)) return 0;
    u32 total = elements(rank, sizes);
    if (!total || axis >= rank || index_rank > 7 - rank ||
        !count || count > UINT32_MAX / (format == GATHER_I64 ? 8 : 4) ||
        (index_rank ? elements(index_rank, shape) : 1) != count || !shader_gather_bytes(format)) return 0;
    /* NBG represents a scalar as a one-element vector. For a scalar
     * result this is exactly a Gather with one vector index. */
    if (rank == 1 && !index_rank) {
        index_rank = 1;
        shape = &count;
    }
    u32 cols = axis ? elements(axis, sizes) : 1;
    u32 rows = sizes[axis], batch = total / cols / rows;
    struct graph g = {0};
    u32 cell = nbg_format_bits(type) / 8;
    /* Each index selects a whole row. Transfer both words of a wide
     * sample as adjacent columns while keeping logical port extents. */
    if (cell == 8) {
        if (cols > UINT16_MAX / 2) return 0;
        cols *= 2;
        cell = 4;
    }
    /* The same index vector addresses each matrix. Beyond the image
     * height field use GatherND's one-line planes with one coordinate. */
    int planes = rows > UINT16_MAX / batch || count > UINT16_MAX / batch;
    struct gather_layout layout = {batch, rows, cols, count, cell, 1, {rows},
                                   format ? format : GATHER_I32, 0, axis};
    u32 bytes = planes ? INDEX_STATE_BYTES : SHADER_GATHER_STATE_BYTES;
    u32 code = planes ? shader_index_bytes(&layout) : shader_gather_bytes(format);
    u32 *state = shader_graph(&g, out, "TensorGather", 1, bytes, code, bytes - (74-5)*4,
                              &(struct nbg_span){table, count * 4}, !format, 0, 0, 0, format ? 2 : 1);
    if (!state || (!format && !gather_table_valid(table, rows, count))) return 0;
    if (planes) shader_index(&layout, 1, g.coeff, state);
    else if (!shader_gather(batch, rows, cols, count, cell, format, g.coeff, state)) return 0;
    if (format) {
        tensor(g.input + 28, 1, 1, 0, format, 0, 0x3f800000, 0, "input/output[1]");
        extents(g.input + 28, index_rank ? index_rank : 1, index_rank ? shape : &count);
    }
    tensor(g.input, 1, 1, 0, type, 0, 0x3f800000, 0, "input/output[0]");
    tensor(g.output, 1, 1, 0, type, 0, 0x3f800000, 0, "uid_1_out_0");
    extents(g.input, rank, sizes);
    /* Replace the selected axis with the entire index shape. */
    u32 output[6];
    memcpy(output, sizes, axis * sizeof(u32));
    if (index_rank) memcpy(output + axis, shape, index_rank * sizeof(u32));
    memcpy(output + axis + index_rank, sizes + axis + 1, (rank - axis - 1) * sizeof(u32));
    extents(g.output, rank + index_rank - 1, output);
    return seal(&g);
}

size_t npu_encode_index(struct npu_buffer out, unsigned per_cell, unsigned axis, unsigned rank,
                        const u32 *sizes, unsigned index_rank, const u32 *shape,
                        unsigned type, enum gather_indices format, struct gather_layout *layout)
{
    /* Axis counts leading batch dimensions in ONNX order. NBG stores
     * extents in reverse order. A tuple replaces depth axes with the
     * non-batch index axes, leaving the trailing columns intact. */
    u32 total = elements(rank, sizes), indices = elements(index_rank, shape);
    if (!total || !indices || axis >= rank || axis >= index_rank ||
        (format != GATHER_I32 && format != GATHER_I64) || !gather_type(type)) return 0;
    u32 depth = per_cell ? 1 : shape[0];
    if (depth > rank - axis ||
        memcmp(sizes + rank - axis, shape + index_rank - axis, axis * sizeof(u32))) return 0;
    u32 tail = rank - axis - depth;
    u32 output[6], n = tail + index_rank - 1;
    if (per_cell) {
        if (rank != index_rank || memcmp(sizes, shape, tail * sizeof(u32))) return 0;
        n = rank;
        memcpy(output, shape, rank * sizeof(u32));
    } else {
        if (n > 6) return 0;
        memcpy(output, sizes, tail * sizeof(u32));
        memcpy(output + tail, shape + 1, (index_rank - 1) * sizeof(u32));
        if (!n) output[n++] = 1;
    }
    u32 cols = tail ? elements(tail, sizes) : 1;
    u32 batch = axis ? elements(axis, sizes + rank - axis) : 1;
    u32 rows = total / cols / batch, count = indices / (per_cell ? cols : depth) / batch;
    u32 cell = nbg_format_bits(type) / 8;
    if (indices > UINT32_MAX / (format == GATHER_I64 ? 8 : 4)) return 0;
    *layout = (struct gather_layout){batch, rows, cols, count, cell, depth, {0}, format, per_cell, axis};
    for (u32 d = 0; d < depth; ++d) layout->dims[d] = sizes[rank - axis - 1 - d];
    struct graph g = {0};
    u32 bytes = INDEX_STATE_BYTES;
    u32 *state = shader_graph(&g, out, per_cell ? "GatherCells" : "GatherND", 1, bytes,
                              shader_index_bytes(layout), bytes - (74-5)*4, NULL, 0, 0, 0, 0, 2);
    if (!state) return 0;
    shader_index(layout, 0, g.coeff, state);
    tensor(g.input, 1, 1, 0, type, 0, 0x3f800000, 0, "input/output[0]");
    tensor(g.input + 28, 1, 1, 0, format, 0, 0x3f800000, 0, "input/output[1]");
    tensor(g.output, 1, 1, 0, type, 0, 0x3f800000, 0, "uid_1_out_0");
    extents(g.input, rank, sizes);
    extents(g.input + 28, index_rank, shape);
    extents(g.output, n, output);
    return seal(&g);
}

size_t npu_concat(struct npu_buffer out, u32 width, u32 height, u32 left, u32 right)
{
    const u32 shapes[] = {width,height,left,1, width,height,right,1};
    return npu_concat_axis(out, 4, 2, 2, shapes);
}

static size_t concat_axis(struct npu_buffer out, unsigned rank, unsigned axis, unsigned count,
                          const u32 *shapes, u32 format, u32 quant, u32 scale, int zero,
                          unsigned mask, struct nbg_span data)
{
    if (!shapes || !count || count > NPU_CONCAT_INPUTS || rank > 6 || axis >= rank) return 0;
    if (mask >= (1u << count) - 1) return 0; /* At least one runtime port. */
    if (count == 1) axis = 0; /* Canonical identity copy. */
    u32 output[6];
    memcpy(output, shapes, rank * sizeof *output);
    output[axis] = 0;
    for (unsigned i = 0; i < count; ++i) {
        const u32 *s = shapes + i * rank;
        for (unsigned j = 0; j < rank; ++j)
            if (j != axis && s[j] != output[j]) return 0;
        if (!s[axis] || s[axis] > UINT32_MAX - output[axis]) return 0;
        output[axis] += s[axis];
    }
    u32 total = elements(rank, output), cell = nbg_format_bits(format) / 8;
    if (!total || !cell || total > UINT32_MAX / cell) return 0;

    /* Each input contributes a contiguous run per outer index. Plane
     * pitches advance by the input and output run lengths respectively.
     * With no outer repetition, use the axis itself as the plane count. */
    u32 inner = cell * (axis ? elements(axis, output) : 1);
    u32 outer = cell * total / inner / output[axis];
    u32 dst = outer == 1 ? inner : inner * output[axis];
    /* A full image plane fits if two tiles fit in each SRAM half.
     * Otherwise use single rows with a 16-bit byte pitch. */
    u32 row = cell * shapes[0];
    int image = outer == 1 && axis >= 2 && inner <= UINT16_MAX && inner / row <= 8191;
    u32 tile = image ? inner : UINT16_MAX / cell * cell;
    /* The output stride bounds every input stride. Beyond the NT
     * plane pitch field, patch a fresh address for each plane. */
    u32 batch = dst >= (1u << 28) ? 1 : 8191;
    u32 embedded[NPU_CONCAT_INPUTS] = {0}, runtime = count, packed = 0;
    u32 planes[NPU_CONCAT_INPUTS], strides[NPU_CONCAT_INPUTS], steps = 0;
    for (unsigned i = 0; i < count; ++i) {
        u32 extent = shapes[i * rank + axis];
        if (mask & (1u << i)) {
            embedded[i] = extent;
            packed += extent * inner * outer;
            --runtime;
        }
        planes[i] = outer == 1 ? extent : outer;
        strides[i] = outer == 1 ? inner : inner * extent;
        steps += ((planes[i] - 1) / batch + 1) * ((strides[i] - 1) / tile + 1);
    }
    struct graph g = {0};
    if (packed != data.bytes || packed > UINT32_MAX - sizeof embedded - 3) return 0;
    u32 bytes = mask ? (packed + sizeof embedded + 3) & ~3u : 0;
    struct layout layout = {runtime,1,steps,steps,steps,1 + 3*steps,40 + 32*steps,0,bytes,0,!!mask,0};
    if (!begin(&g, out, mask ? "concat_NCHW" : "f_NCHW", layout)) return 0;
    if (mask) {
        /* Keep the missing axis lengths beside the payload for canonical
         * decoding. Only the packed data is addressable by NT patches. */
        memcpy(g.constants, embedded, sizeof embedded);
        memcpy(g.constants + NPU_CONCAT_INPUTS, data.data, packed);
        g.constant_range[0] = sizeof embedded;
        g.constant_range[1] = packed;
    }
    *g.sram = 512 * 1024;
    tensor(g.output, 1, 1, 0, format, quant, scale, zero, "uid_1_out_0");
    extents(g.output, rank, output);
    memcpy(g.patch, (u32[7]){1,20,8,UINT32_MAX}, 28);
    u32 k = 0, offset = 0, port = 0, at = 0;
    for (unsigned i = 0; i < count; ++i) {
        const u32 *s = shapes + i * rank;
        u32 source = embedded[i] ? 6 : 1, index = 0, base = 0;
        if (embedded[i]) {
            base = at;
            at += inner * s[axis] * outer;
        } else {
            char name[] = "input/output[0]";
            name[13] = '0' + port;
            tensor(g.input + 28*port, 1, 1, 0, format, quant, scale, zero, name);
            extents(g.input + 28*port, rank, s);
            index = port++;
        }
        u32 src = strides[i];
        for (u32 p = 0; p < planes[i]; p += batch) {
            u32 n = planes[i] - p > batch ? batch : planes[i] - p;
            for (u32 b = 0; b < src; ++k) {
                u32 bytes = src - b > tile ? tile : src - b;
                u32 pitch = image ? row : bytes, first = 1 + 3*k;
                pass(&g, k, "TensorCopy", k + 1, 1, 8, first, 3);
                npu_slice_external(g.descriptor + 48*k, n, bytes / pitch, pitch, pitch, src, dst);
                const u32 patches[][7] = {{0,20,0,0,0,1},{1,24,source,index,base + p*src + b},
                                          {1,28,2,0,offset + p*dst + b}};
                memcpy(g.patch + 7*first, patches, sizeof patches);
                b += bytes;
            }
        }
        offset += inner * s[axis];
    }
    return finish(&g, 0, EXTERNAL_COPY, NULL, 0);
}

static int byte_affine(struct npu_affine q, int sign)
{
    return (unsigned)sign <= 1 && q.scale > 0 && __builtin_isfinite(q.scale) &&
           q.zero >= -128*sign && q.zero <= 255-128*sign;
}

static int begin_copy(struct graph *g, struct npu_buffer out, const char *name, u32 tiles,
                      unsigned rank, const u32 *shape, unsigned out_rank, const u32 *result,
                      unsigned format, const struct npu_affine *q)
{
    if (q && ((format != 2 && format != 3) || !byte_affine(*q, format == 3))) return 0;
    struct layout l = {1,1,tiles,tiles,tiles,1+3*tiles,40+32*tiles,0,0,0,0,0};
    if (!tiles || !begin(g, out, name, l)) return 0;
    *g->sram = 512*1024;
    u32 scale = q ? bits(q->scale) : 0x3f800000, zero = q ? q->zero : 0;
    tensor(g->input, 1, 1, 0, format, q ? 2 : 0, scale, zero, "input/output[0]");
    tensor(g->output, 1, 1, 0, format, q ? 2 : 0, scale, zero, "uid_1_out_0");
    extents(g->input, rank, shape);
    extents(g->output, out_rank, result);
    memcpy(g->patch, (u32[7]){1,20,8,UINT32_MAX}, 28);
    return 1;
}

static void copy_patch(struct graph *g, u32 i, const char *name, u32 port, u32 src, u32 dst)
{
    u32 first = 1 + 3*i;
    pass(g, i, name, i+1, 1, 8, first, 3);
    const u32 patches[][7] = {{0,20,0,0,0,1},{1,24,port,0,src},{1,28,2,0,dst}};
    memcpy(g->patch + 7*first, patches, sizeof patches);
}

/* NT copies byte ranges. A constant reads embedded data, while a BitCast
 * reads an equally sized input with its own declared element format. */
static size_t packed_copy(struct npu_buffer out, unsigned rank, const u32 *shape,
                          unsigned input, unsigned output, const struct npu_affine *q,
                          struct nbg_span data)
{
    u32 n = elements(rank, shape), unit = nbg_format_bits(output)/8;
    if (!n || !unit || n > UINT32_MAX/unit || nbg_format_bits(input) != unit*8) return 0;
    int embedded = data.data != NULL;
    u32 bytes = n*unit;
    if (embedded && (data.bytes != bytes || bytes > UINT32_MAX-3)) return 0;
    if (q && ((output != 2 && output != 3) || !byte_affine(*q, output == 3))) return 0;
    struct graph g = {0};
    /* Full planes use the largest eight-byte multiple in the NT pitch.
     * A partial plane gets its own descriptor so no padding is read. */
    u32 width = UINT16_MAX & ~7u, planes = bytes / width;
    u32 steps = (planes + 8190)/8191 + !!(bytes % width);
    struct layout l = {!embedded,1,steps,steps,steps,1+3*steps,40+32*steps,0,
                       embedded ? (bytes+3)&~3u : 0,0,embedded,0};
    if (!begin(&g, out, embedded ? "constant_NCHW" : "bitcast_NCHW", l)) return 0;
    if (embedded) {
        g.constant_range[1] = bytes;
        memcpy(g.constants, data.data, bytes);
    } else {
        tensor(g.input, 1, 1, 0, input, 0, bits(1), 0, "input/output[0]");
        extents(g.input, rank, shape);
    }
    tensor(g.output, 1, 1, 0, output, q ? 2 : 0, bits(q ? q->scale : 1), q ? q->zero : 0, "uid_1_out_0");
    extents(g.output, rank, shape);
    *g.sram = 512 * 1024;
    memcpy(g.patch, (u32[7]){1,20,8,UINT32_MAX}, 28);
    for (u32 at = 0, i = 0; i < steps; ++i) {
        u32 pitch = bytes-at < width ? bytes-at : width;
        u32 n = (bytes-at) / pitch;
        if (n > 8191) n = 8191;
        copy_patch(&g, i, "TensorCopy", embedded ? 6 : 1, at, at);
        npu_slice_external(g.descriptor + 48*i, n, 1, pitch, pitch, pitch, pitch);
        at += n*pitch;
    }
    return finish(&g, 0, EXTERNAL_COPY, NULL, 0);
}

size_t npu_constant(struct npu_buffer out, unsigned rank, const u32 *shape, unsigned format,
                    const struct npu_affine *q, struct nbg_span data)
{
    if (!data.data) return 0;
    return packed_copy(out, rank, shape, format, format, q, data);
}

size_t npu_bitcast(struct npu_buffer out, unsigned rank, const u32 *shape, unsigned input, unsigned output)
{
    return packed_copy(out, rank, shape, input, output, NULL, (struct nbg_span){0});
}

size_t npu_slice_axis(struct npu_buffer out, unsigned rank, const u32 *shape, unsigned axis,
                      u32 first, u32 count, int32_t step, unsigned format, const struct npu_affine *q)
{
    u32 n = elements(rank, shape), unit = nbg_format_bits(format) / 8;
    if (!n || !unit || n > UINT32_MAX / unit || axis >= rank ||
        !count || !step || first >= shape[axis]) return 0;
    int64_t last = first + (int64_t)(count-1)*step;
    if (last < 0 || last >= shape[axis]) return 0;
    if (count == 1) step = 1;
    if (step == 1 && count == shape[axis]) { /* Canonical identity. */
        axis = rank-1;
        count = shape[axis];
    }
    u32 result[6];
    memcpy(result, shape, rank * sizeof *shape);
    result[axis] = count;

    /* One plane per outer index. Adjacent cells merge into one run.
     * Otherwise NT reads one cell per row with the original stride
     * and transposes that column into a packed output row. */
    u32 cell = unit * (axis ? elements(axis, shape) : 1);
    u32 src = shape[axis]*cell, dst = count*cell;
    u32 planes = n*unit / src, rows = step == 1 ? 1 : count;
    if (step < 0) {
        if (q && ((format != 2 && format != 3) || !byte_affine(*q, format == 3))) return 0;
        struct graph g = {0};
        u32 code[32*4] = {0}, setup[SCAN_STATE_WORDS];
        u32 size = shader_slice(unit, cell/unit, shape[axis], planes, axis, first, count, step, code, setup);
        u32 *state = shader_graph(&g, out, "Slice", 1, sizeof setup, size,
                                  sizeof setup - (74-5)*4, NULL, 0, 0, 0, 0, 1);
        if (!state) return 0;
        memcpy(g.coeff, code, (size+255) & ~255u);
        memcpy(state, setup, sizeof setup);
        u32 scale = q ? bits(q->scale) : 0x3f800000, zero = q ? q->zero : 0;
        tensor(g.input, 1, 1, 0, format, q ? 2 : 0, scale, zero, "input/output[0]");
        tensor(g.output, 1, 1, 0, format, q ? 2 : 0, scale, zero, "uid_1_out_0");
        extents(g.input, rank, shape);
        extents(g.output, rank, result);
        return seal(&g);
    }
    u32 run = step == 1 ? dst : cell;
    if (src >= (1u << 28) || (step > 1 && step*cell >= (1u << 27))) return 0;
    /* Scratch pitches are 16 bits, row and plane counts 13 bits. */
    u32 width = run > UINT16_MAX ? UINT16_MAX / unit * unit : run;
    u32 height = UINT16_MAX / width;
    if (height > 8191) height = 8191;
    u32 tiles = ((planes-1)/8191+1) * ((rows-1)/height+1) * ((run-1)/width+1);
    struct graph g = {0};
    if (!begin_copy(&g, out, "slice_axis_NCHW", tiles, rank, shape, rank, result, format, q)) return 0;
    u32 k = 0;
    for (u32 p = 0; p < planes; p += 8191) {
        u32 np = planes-p > 8191 ? 8191 : planes-p;
        for (u32 r = 0; r < rows; r += height) {
            u32 nr = rows-r > height ? height : rows-r;
            for (u32 b = 0; b < run; b += width, ++k) {
                u32 bytes = run-b > width ? width : run-b;
                copy_patch(&g, k, "TensorCopy", 1, p*src + (first+r*step)*cell + b, p*dst + r*cell + b);
                npu_slice_external(g.descriptor + 48*k, np, nr, bytes, step == 1 ? bytes : step*cell, src, dst);
            }
        }
    }
    return finish(&g, 0, EXTERNAL_COPY, NULL, 0);
}

size_t npu_transpose_blocks(struct npu_buffer out, unsigned rank, const u32 *shape,
                            u32 planes, u32 cols, u32 cell,
                            unsigned out_rank, const u32 *result, struct npu_affine q, int sign)
{
    if ((unsigned)sign > 1) return 0;
    return npu_transpose(out, rank, shape, planes, cols, cell, out_rank, result, 2+sign, &q);
}

size_t npu_transpose(struct npu_buffer out, unsigned rank, const u32 *shape,
                     u32 planes, u32 cols, u32 cell,
                     unsigned out_rank, const u32 *result, unsigned format, const struct npu_affine *q)
{
    u32 n = elements(rank, shape), bytes = nbg_format_bits(format) / 8;
    if (!n || n != elements(out_rank, result) || !bytes || n > UINT32_MAX / bytes ||
        !planes || n % planes || !cols || n / planes % cols || !cell || n / planes / cols % cell) return 0;
    struct npu_byte_matrix m = {planes, n / planes / cols / cell, cols, cell * bytes};
    u32 tiles = npu_transpose_byte_tiles(m);
    struct graph g = {0};
    if (!begin_copy(&g, out, "transpose_NCHW", tiles, rank, shape, out_rank, result, format, q)) return 0;
    for (u32 i = 0; i < tiles; ++i) {
        u32 src, dst;
        if (!npu_transpose_byte_tile(g.descriptor + 48*i, m, i, &src, &dst)) return 0;
        copy_patch(&g, i, "TensorTranspose", 1, src, dst);
    }
    return finish(&g, 0, EXTERNAL_COPY, NULL, 0);
}

static size_t unary_bytes(struct npu_buffer out, unsigned rank, const u32 *shape,
                          struct npu_affine x, int xs, struct npu_affine y, int ys, const uint8_t *codes)
{
    u32 n = elements(rank, shape), bytes = (ACT_BYTES + 63) & ~63u;
    if (!n || !byte_affine(x, xs) || !byte_affine(y, ys)) return 0;
    /* Preserve packed rows when possible. A pointwise operation can
     * split anywhere else, including before a final short row. */
    u32 width = shape[0] <= 8191 && n/shape[0] <= 8191 ? shape[0] : 8191;
    u32 steps = (n/width + 8190)/8191 + (n%width != 0);
    struct graph g = {0};
    struct layout l = {1,1,1,1,steps,1+4*steps,40+104*steps,1,0,0,0,0};
    if (!begin(&g, out, codes ? "lookup_NCHW" : "sigmoid_NCHW", l) || bytes > g.capacity) return 0;
    *g.sram = SRAM_BASE;
    tensor(g.input, 1, 1, 0, 2+xs, 2, bits(x.scale), x.zero, "input/output[0]");
    tensor(g.output, 1, 1, 0, 2+ys, 2, bits(y.scale), y.zero, "uid_1_out_0");
    extents(g.input, rank, shape);
    extents(g.output, rank, shape);
    layer(&g, 0, "ActivationLayer_SP", 1, 1, 1);
    activation_byte_table(g.coeff, codes, x, xs);
    g.coeff_range[1] = ACT_BYTES;
    memset(g.coeff + ACT_WORDS, 0, bytes - ACT_BYTES);
    memcpy(g.patch, (u32[7]){1,20,8,UINT32_MAX}, 28);
    for (u32 i = 0, at = 0; i < steps; ++i) {
        u32 left = n-at, w = left < width ? left : width, h = left/w > 8191 ? 8191 : left/w;
        u32 first = 1 + 4*i, *d = g.descriptor + 48*i;
        operation(&g, i, 0, 6, first, 4, 0);
        const u32 patch[][7] = {{0,92,0,0,0,1},{1,24,1,0,at},{1,28,2,0,at},{1,20,5,0,0,1}};
        memcpy(g.patch + 7*first, patch, sizeof patch);
        activation_byte_descriptor(h, w, d);
        d[27] |= ((4*i) & 255) << 4;
        at += w*h;
    }
    u32 prefix[18];
    activation_byte_program(prefix);
    return finish(&g, bytes, UNARY, prefix, 0);
}

size_t npu_lookup_bytes(struct npu_buffer out, unsigned rank, const u32 *shape,
                        struct npu_affine x, int xs, struct npu_affine y, int ys, const uint8_t codes[256])
{
    return codes ? unary_bytes(out, rank, shape, x, xs, y, ys, codes) : 0;
}

size_t npu_sigmoid_bytes(struct npu_buffer out, unsigned rank, const u32 *shape, struct npu_affine q, int sign)
{
    struct npu_affine y = {0x1p-8f, sign ? -128 : 0};
    return unary_bytes(out, rank, shape, q, sign, y, sign, NULL);
}

size_t npu_concat_data(struct npu_buffer out, unsigned rank, unsigned axis, unsigned count,
                       const u32 *shapes, unsigned format, const struct npu_affine *q,
                       unsigned mask, struct nbg_span data)
{
    if (!mask || !data.data || (q && ((format != 2 && format != 3) || !byte_affine(*q, format == 3)))) return 0;
    return concat_axis(out, rank, axis, count, shapes, format, q ? 2 : 0,
                       bits(q ? q->scale : 1), q ? q->zero : 0, mask, data);
}

size_t npu_concat_typed(struct npu_buffer out, unsigned rank, unsigned axis, unsigned count,
                        const u32 *shapes, unsigned format)
{
    return concat_axis(out, rank, axis, count, shapes, format, 0, bits(1), 0, 0, (struct nbg_span){0});
}

size_t npu_concat_axis(struct npu_buffer out, unsigned rank, unsigned axis, unsigned count,
                       const u32 *shapes)
{
    return npu_concat_typed(out, rank, axis, count, shapes, 1);
}

size_t npu_concat_q(struct npu_buffer out, unsigned rank, unsigned axis, unsigned count,
                    const u32 *shapes, int32_t position)
{
    return concat_axis(out, rank, axis, count, shapes, 5, 1, position, 0, 0, (struct nbg_span){0});
}

size_t npu_concat_u8(struct npu_buffer out, unsigned rank, unsigned axis, unsigned count,
                     const u32 *shapes, float scale, unsigned zero)
{
    if (zero > 255 || !(scale > 0 && __builtin_isfinite(scale))) return 0;
    return concat_axis(out, rank, axis, count, shapes, 2, 2, bits(scale), zero, 0, (struct nbg_span){0});
}

size_t npu_concat_i8(struct npu_buffer out, unsigned rank, unsigned axis, unsigned count,
                     const u32 *shapes, float scale, int zero)
{
    if (zero < -128 || zero > 127 || !(scale > 0 && __builtin_isfinite(scale))) return 0;
    return concat_axis(out, rank, axis, count, shapes, 3, 2, bits(scale), zero, 0, (struct nbg_span){0});
}

/* A one-tap filter implements round_even((x - zx) * src / dst) + zy.
 * Every centered byte has magnitude <= 255, so 255/512 < 1/2 rounds
 * to zero. At the other end a single step of 255 reaches either rail.
 * Split off a power of two to keep the NN multiplier below two without
 * rounding it again. The positive tap must fit the filter's signedness. */
int npu_affine_gain(float src, float dst, int sign, u32 *weight, u32 *gain)
{
    if (!(src > 0 && dst > 0 && __builtin_isfinite(src) && __builtin_isfinite(dst))) return 0;
    float ratio = src / dst;
    if (ratio < 1.0f/512) ratio = 1.0f/512;
    if (ratio > 255) ratio = 255;
    u32 tap = 1;
    while (ratio >= 2) {
        tap *= 2;
        ratio *= 0.5f;
    }
    if (sign && tap > 127) return 0;
    *weight = tap;
    *gain = bits(ratio);
    return 1;
}

size_t npu_concat_affine(struct npu_buffer out, unsigned rank, unsigned axis, unsigned count,
                         const u32 *shapes, const struct npu_affine *q, int sign)
{
    if (!shapes || !q || !count || count > NPU_CONCAT_INPUTS || rank > 6 || axis >= rank ||
        (sign != 0 && sign != 1)) return 0;
    const struct npu_affine y = q[count];
    u32 banks = 0, length[NPU_CONCAT_INPUTS], width[NPU_CONCAT_INPUTS];
    for (unsigned i = 0; i <= count; ++i) {
        if (q[i].zero < -128*sign || q[i].zero > 255-128*sign ||
            !(q[i].scale > 0 && __builtin_isfinite(q[i].scale))) return 0;
        banks += q[i].scale != y.scale || q[i].zero != y.zero;
    }
    if (!banks) return concat_axis(out, rank, axis, count, shapes, 2+sign, 2, bits(y.scale), y.zero, 0, (struct nbg_span){0});

    /* Each input occupies one contiguous output range. A single input
     * changes only its representation, so the axis is immaterial. */
    u32 output[6], steps = 0, patches = 1;
    memcpy(output, shapes, rank * sizeof *output);
    output[axis] = 0;
    for (unsigned i = 0; i < count; ++i) {
        const u32 *s = shapes + rank*i;
        for (unsigned j = 0; j < rank; ++j)
            if ((j != axis && s[j] != output[j]) || (count > 1 && j > axis && s[j] != 1)) return 0;
        length[i] = elements(rank, s);
        if (!length[i] || s[axis] > UINT32_MAX - output[axis]) return 0;
        output[axis] += s[axis];
        /* Keep existing rows when both extents fit. Otherwise flatten
         * into complete rectangles and at most one short final row. */
        int copy = q[i].scale == y.scale && q[i].zero == y.zero;
        u32 limit = copy ? UINT16_MAX : 8191;
        u32 w = s[0] <= limit && length[i]/s[0] <= 8191 ? s[0] : limit;
        width[i] = w;
        u32 n = (length[i]/w + 8190)/8191 + (length[i]%w != 0);
        steps += n;
        patches += (copy ? 3 : 4) * n;
    }
    if (!elements(rank, output)) return 0;

    struct graph g = {0};
    struct layout l = {count,1,steps,steps,steps,patches,40+32*steps,banks,0,0,0,0};
    if (!begin(&g, out, "concat_NCHW", l)) return 0;
    *g.sram = 512 * 1024;
    tensor(g.output, 1, 1, 0, 2+sign, 2, bits(y.scale), y.zero, "uid_1_out_0");
    extents(g.output, rank, output);
    memcpy(g.patch, (u32[7]){1,20,8,UINT32_MAX}, 28);
    u32 k = 0, first = 1, offset = 0, bank = 0, bytes = 0;
    for (unsigned i = 0; i < count; ++i) {
        char name[] = "input/output[0]";
        name[13] = '0' + i;
        tensor(g.input + 28*i, 1, 1, 0, 2+sign, 2, bits(q[i].scale), q[i].zero, name);
        extents(g.input + 28*i, rank, shapes + rank*i);
        int copy = q[i].scale == y.scale && q[i].zero == y.zero;
        u32 weight, gain, size = 0;
        if (!npu_affine_gain(q[i].scale, y.scale, sign, &weight, &gain)) return 0;
        uint8_t tap = weight;
        int32_t bias = 0;
        float scale;
        memcpy(&scale, &gain, 4);
        struct npu_conv c = {.kernel=1, .inputs=1, .outputs=1, .weights=&tap, .bias=&bias,
            .input_zero=q[i].zero, .output_zero=y.zero, .input_scale=1, .output_scale=1,
            .weight_scale=sign ? 0 : scale, .channel_scale=sign ? &scale : NULL};
        for (u32 at = 0; at < length[i]; ++k) {
            u32 left = length[i]-at, w = left < width[i] ? left : width[i];
            u32 h = left/w > 8191 ? 8191 : left/w;
            u32 *d = g.descriptor + 48*k;
            if (copy) {
                pass(&g, k, "TensorCopy", k+1, 1, 8, first, 3);
                npu_slice_external(d, h, 1, w, w, w, w);
            } else {
                pass(&g, k, "ConvolutionReluPoolingLayer2", k+1, 1, 2, first, 4);
                c.width = w;
                c.height = h;
                u32 sram;
                if (!at) {
                    size = npu_conv_lower(&c, d, (uint8_t *)g.coeff + bytes, g.capacity - bytes, &sram, NULL);
                    if (!size) return 0;
                    g.coeff_range[2*bank] = bytes;
                    g.coeff_range[2*bank+1] = size;
                    bytes += size;
                } else if (!npu_conv_layout(&c, d, size, &sram)) return 0;
            }
            const u32 p[][7] = {{0,20,0,0,0,1},{1,24,1,i,at},{1,28,2,0,offset+at},{1,20,5,bank,0,1}};
            memcpy(g.patch + 7*first, p, (copy ? 3 : 4) * sizeof *p);
            first += copy ? 3 : 4;
            at += w*h;
        }
        offset += length[i];
        bank += !copy;
    }
    return finish(&g, bytes, STANDARD, NULL, 0);
}

/* An NT plane copies one row or border strip. Consecutive blocks
 * within a row gather pixels at sx without changing their codes.
 * For a border (sx=0), reuse a packed constant across transfers. */
struct copies { struct graph *g; u32 steps, limit, fill; };

static int copy_strips(struct copies *p, u32 count, u32 bytes, u32 dst, u32 pitch,
                       u32 src, u32 advance, u32 sx, u32 port)
{
    if (!bytes) return 1;
    u32 limit = 8191;
    if (!sx) {
        advance = bytes;
        if (UINT16_MAX / bytes < limit) limit = UINT16_MAX / bytes;
    }
    /* NT advances planes using only the low 28 bits. For a wider pitch
     * start each plane at its own patched address instead. */
    if ((advance | pitch) >= (1u << 28)) limit = 1;
    while (count) {
        u32 n = count < limit ? count : limit;
        if (p->steps == p->limit || !n) return 0;
        u32 i = p->steps++;
        if (!sx && n*bytes > p->fill) p->fill = n*bytes;
        if (p->g) {
            copy_patch(p->g, i, "TensorCopy", port, src, dst);
            u32 *d = p->g->descriptor + 48*i;
            if (sx > 1) npu_slice_external(d, n, bytes, 1, sx, advance, pitch);
            else npu_slice_external(d, n, 1, bytes, bytes, advance, pitch);
        }
        if (sx) src += n*advance;
        dst += n*pitch;
        count -= n;
    }
    return 1;
}

static int strips(struct copies *p, u32 count, u32 bytes, u32 dst, u32 pitch,
                  u32 src, u32 advance, u32 sx)
{
    return copy_strips(p, count, bytes, dst, pitch, src, advance, sx, sx ? 1 : 6);
}

/* Factor out [planes, copies, block]. Each recursive call handles
 * another group of singleton axes inside one block. */
static int expand(struct copies *p, unsigned rank, const u32 *x, const u32 *y, u32 unit, u32 src, u32 dst)
{
    u32 planes = 1, copies = 1;
    while (rank && x[rank-1] == y[rank-1]) planes *= y[--rank];
    while (rank && x[rank-1] == 1) copies *= y[--rank];
    u32 input = unit * (rank ? elements(rank, x) : 1);
    u32 block = unit * (rank ? elements(rank, y) : 1);
    u32 pitch = copies * block;
    int nested = input != block;
    if (nested)
        for (u32 i = 0; i < planes; ++i)
            if (!expand(p, rank, x, y, unit, src+i*input, dst+i*pitch)) return 0;

    /* Read a single copy directly from the input when possible.
     * Otherwise double the completed prefix. The copied range ends
     * before the destination and never crosses the plane boundary. */
    for (u32 done = nested; done < copies; ) {
        u32 count = done ? done : 1;
        if (count > copies-done) count = copies-done;
        int reuse = nested || count > 1;
        u32 bytes = block * count;
        for (u32 b = 0; b < bytes; ) {
            u32 n = bytes-b > UINT16_MAX ? UINT16_MAX/unit*unit : bytes-b;
            if (!copy_strips(p, planes, n, dst+done*block+b, pitch, (reuse ? dst : src)+b,
                             reuse ? pitch : input, 1, reuse ? 2 : 1)) return 0;
            b += n;
        }
        done += count;
    }
    return 1;
}

size_t npu_expand(struct npu_buffer out, unsigned rank, const u32 *shape,
                  unsigned out_rank, const u32 *result, unsigned format)
{
    u32 unit = nbg_format_bits(format)/8, total = elements(out_rank, result);
    if (!unit || !total || total > UINT32_MAX/unit || rank > out_rank || !elements(rank, shape)) return 0;
    u32 x[6] = {1,1,1,1,1,1};
    memcpy(x, shape, rank * sizeof *x);
    for (unsigned i = 0; i < rank; ++i)
        if (x[i] != 1 && x[i] != result[i]) return 0;
    struct copies p = {.limit = (out.bytes > UINT32_MAX ? UINT32_MAX : out.bytes)/192};
    struct graph g = {0};
    if (!expand(&p, out_rank, x, result, unit, 0, 0) ||
        !begin_copy(&g, out, "expand_NCHW", p.steps, rank, shape, out_rank, result, format, NULL)) return 0;
    p = (struct copies){.g=&g,.limit=p.steps};
    if (!expand(&p, out_rank, x, result, unit, 0, 0)) return 0;
    return finish(&g, 0, EXTERNAL_COPY, NULL, 0);
}

/* First output whose source coordinate reaches the specified edge. */
static u32 clip_start(int64_t edge, u32 step, u32 extent)
{
    if (edge <= 0) return 0;
    return edge > (int64_t)step*extent ? extent : (edge-1)/step + 1;
}

static int sampling(struct copies *p, const u32 size[3], u32 w, u32 h, struct npu_sampling s)
{
    u32 x = size[0], y = size[1], channels = size[2];
    for (u32 r = 0; r < s.kh; ++r) for (u32 c = 0; c < s.kw; ++c) {
        int64_t left = s.left - (int64_t)c*s.dx, top = s.top - (int64_t)r*s.dy;
        u32 a = clip_start(left, s.sx, w), b = clip_start(left+x, s.sx, w);
        u32 u = clip_start(top, s.sy, h), v = clip_start(top+y, s.sy, h);
        u32 base = (r*s.kw+c)*channels*w*h;
        if (a == b) v = u;
        /* Fill whole rows above and below the valid rectangle. */
        for (u32 i = 0; i < h; ) {
            if (i == u && v > u) { i = v; continue; }
            u32 rows = (i < u ? u : h) - i;
            if (rows > UINT16_MAX/w) rows = UINT16_MAX/w;
            if (!strips(p, channels, rows*w, base+i*w, w*h, 0, 0, 0)) return 0;
            i += rows;
        }
        if (u == v) continue;
        /* Combine channels and rows when both pitches continue
         * across the plane boundary. Otherwise loop over the shorter axis. */
        int packed = !u && v == h && y == h*s.sy;
        int planes = !packed && (channels > v-u || s.sy > y);
        u32 loops = packed ? 1 : planes ? v-u : channels;
        u32 n = packed ? channels*h : planes ? channels : v-u;
        u32 src = (u*s.sy-top)*x + a*s.sx-left;
        u32 dst = base+u*w;
        u32 pitch = planes ? w*h : w;
        u32 advance = planes ? x*y : x*s.sy;
        for (u32 i = 0; i < loops; ++i) {
            if (!strips(p, n, a, dst, pitch, 0, 0, 0) ||
                !strips(p, n, b-a, dst+a, pitch, src, advance, s.sx) ||
                !strips(p, n, w-b, dst+b, pitch, 0, 0, 0)) return 0;
            src += planes ? x*s.sy : x*y;
            dst += planes ? w : w*h;
        }
    }
    return 1;
}

size_t npu_windows_bytes(struct npu_buffer out, const u32 size[3], u32 w, u32 h,
                         struct npu_sampling s, struct npu_affine q, int sign, unsigned fill)
{
    /* A horizontal gather uses one 13-bit NT row per pixel. A packed
     * horizontal copy uses one 16-bit cell. Row skips advance whole planes. */
    if (!elements(3, size) || fill > 255 || !byte_affine(q, sign) ||
        !s.dx || !s.dy || s.dx == UINT32_MAX || s.dy == UINT32_MAX ||
        !s.sx || !s.sy || s.sy == UINT32_MAX || s.sx > UINT16_MAX || s.sy > UINT32_MAX / size[0] ||
        w > (s.sx > 1 ? 8191u : UINT16_MAX) || h > UINT32_MAX / s.sy ||
        !elements(5, (u32[]){w,h,size[2],s.kw,s.kh})) return 0;
    struct graph g = {0};
    struct copies p = {.limit = (out.bytes > UINT32_MAX ? UINT32_MAX : out.bytes)/192};
    if (!sampling(&p, size, w, h, s)) return 0;
    /* Clipping discards the original sampling geometry. Keep it after
     * the fill bytes so the emulator can rebuild every descriptor. */
    u32 n = p.steps, bytes = (p.fill + 3)&~3u;
    struct layout l = {1,1,n,n,n,1+3*n,40+32*n,0,bytes+sizeof s,0,1,0};
    if (!begin(&g, out, "windows_NCHW", l)) return 0;
    *g.sram = 512*1024;
    g.constant_range[1] = bytes + sizeof s;
    memset(g.constants, fill, bytes);
    memcpy(g.constants + bytes/4, &s, sizeof s);
    tensor(g.input, size[0], size[1], size[2], 2+sign, 2, bits(q.scale), q.zero, "input/output[0]");
    tensor(g.output, w, h, size[2]*s.kw*s.kh, 2+sign, 2, bits(q.scale), q.zero, "uid_1_out_0");
    memcpy(g.patch, (u32[7]){1,20,8,UINT32_MAX}, 28);
    p = (struct copies){.g=&g,.limit=n};
    if (!sampling(&p, size, w, h, s)) return 0;
    return finish(&g, 0, EXTERNAL_COPY, NULL, 0);
}

/* An interval of packed NCHW planes needs only a source byte offset.
 * Padding copies the full input and reuses one row of fill bytes. */
static size_t copy_channels(struct npu_buffer out, const u32 size[3], u32 channel, u32 count,
                            u32 before, u32 after, struct npu_affine q, int sign, unsigned fill)
{
    if (!size || !size[0] || !size[1] || !count || channel >= size[2] || count > size[2] - channel ||
        fill > 255 || !byte_affine(q, sign)) return 0;
    uint64_t channels = (uint64_t)before + count + after;
    uint64_t plane = (uint64_t)size[0] * size[1];
    if (size[2] > UINT32_MAX / plane || channels > UINT32_MAX / plane) return 0;
    const u32 length[] = {plane * count, plane * before, plane * after};
    u32 fill_bytes = length[1] > length[2] ? length[1] : length[2];
    if (fill_bytes > UINT16_MAX) fill_bytes = UINT16_MAX;
    u32 steps = 0;
    for (unsigned i = 0; i < 3; ++i)
        steps += (length[i] + (uint64_t)UINT16_MAX - 1) / UINT16_MAX;
    struct graph g = {0};
    struct layout l = {1,1,steps,steps,steps,1+3*steps,40+32*steps,0,(fill_bytes+3)&~3u,0,!!fill_bytes,0};
    if (!begin(&g, out, fill_bytes ? "pad_NCHW" : "slice_NCHW", l)) return 0;
    *g.sram = 512 * 1024;
    if (fill_bytes) {
        g.constant_range[1] = fill_bytes;
        memset(g.constants, fill, fill_bytes);
    }
    tensor(g.input, size[0], size[1], size[2], 2+sign, 2, bits(q.scale), q.zero, "input/output[0]");
    tensor(g.output, size[0], size[1], channels, 2+sign, 2, bits(q.scale), q.zero, "uid_1_out_0");
    memcpy(g.patch, (u32[7]){1,20,8,UINT32_MAX}, 28);
    const u32 src = channel * plane;
    const u32 start[] = {length[1], 0, length[1]+length[0]};
    u32 k = 0;
    for (unsigned i = 0; i < 3; ++i) {
        for (u32 at = 0; at < length[i]; ++k) {
            u32 bytes = length[i] - at;
            if (bytes > UINT16_MAX) bytes = UINT16_MAX;
            copy_patch(&g, k, "TensorCopy", i ? 6 : 1, i ? 0 : src+at, start[i]+at);
            npu_slice_external(g.descriptor + 48*k, 1, 1, bytes, bytes, bytes, bytes);
            at += bytes;
        }
    }
    return finish(&g, 0, EXTERNAL_COPY, NULL, 0);
}

size_t npu_pad_channels(struct npu_buffer out, const u32 size[3], u32 before, u32 after,
                        struct npu_affine q, int sign, unsigned fill)
{
    if (!size || !(before || after)) return 0;
    return copy_channels(out, size, 0, size[2], before, after, q, sign, fill);
}

size_t npu_slice_channels(struct npu_buffer out, const u32 size[3], u32 first, u32 count,
                          struct npu_affine q, int sign)
{
    return copy_channels(out, size, first, count, 0, 0, q, sign, 0);
}

size_t npu_relative_shift(struct npu_buffer out, u32 heads, u32 frames)
{
    struct graph g = {0};
    struct layout layout = {1,1,3,3,4,13,40 + RELATIVE_STATE_BYTES + 3*32,0,0,1,0,1};
    if (!begin(&g, out, "conv3x3_NCHW", layout)) return 0;
    u32 *state = states(&g, RELATIVE_PROGRAM_WORDS * 4);
    if (!state || !relative_lower(heads, frames, g.coeff, state + 10, g.descriptor)) return 0;
    tensor(g.input, 2*frames - 1, frames, heads, 0, 0, 0x3f800000, 0, "input/output[0]");
    tensor(g.output, frames, frames, heads, 0, 0, 0x3f800000, 0, "uid_1_sub_uid_1_out_0");
    g.input[0] = g.output[0] = 3;
    *g.sram = 512 * 1024;
    /* Both crops use external memory. Skip the first T floats of each
     * padded plane and split the remaining 2T-1 rows over two launches. */
    const u32 row = 4 * frames, half = row * frames, padded = 256;
    const u32 cropped = padded + heads * 2 * half;
    *g.pool = cropped + heads * (2 * half - row) + 1024; /* 1 KiB external tail as in subsample. */
    pass(&g, 0, "TensorPadOperation2", 5, 5, 1, 1, 3);
    layer(&g, 1, "TensorStrideSlice", 6, 1, 3);
    layer(&g, 2, "TensorStrideSlice", 7, 1, 1);
    g.shader_range[1] = RELATIVE_CODE_BYTES;
    g.ranges[2] = 40;
    g.ranges[3] = RELATIVE_STATE_BYTES;
    const u32 pad[][7] = {{1,20,8,UINT32_MAX},{0,RELATIVE_PATCH_PROGRAM,0,UINT32_MAX},
                         {0,28,1},{0,124,3,UINT32_MAX,padded}};
    memcpy(g.patch, pad, sizeof pad);
    for (u32 i = 0; i < 3; ++i) {
        u32 final = i == 2, first = 4 + 3*i, src = final ? cropped : padded + row + i*half;
        operation(&g, i+1, 1+final, 8, first, 3, 1+final);
        g.operation[(i+2)*8+1] = i; /* The shader has its own descriptor table. */
        const u32 patch[][7] = {{0,20,0,0,0,1},{1,24,3,UINT32_MAX,src},
                               {1,28,final ? 2 : 3,final ? 0 : UINT32_MAX,final ? 0 : cropped + i*half}};
        memcpy(g.patch + 7*first, patch, sizeof patch);
        const u32 run[] = {0x08010e4c,0x0493e040,0x08010e5a,0x00451440,0x08010428,0,0x08010429,0};
        u32 off = 40 + RELATIVE_STATE_BYTES + i * sizeof run;
        g.ranges[4+2*i] = off;
        g.ranges[5+2*i] = sizeof run;
        memcpy(state + off / 4, run, sizeof run);
    }
    return seal(&g);
}

static int valid_dot_rows(const void *table, u32 outputs, u32 k, u32 pitch, int sign, int wz,
                          int *right_only)
{
    const int8_t *row = table;
    *right_only = 1;
    for (u32 i = 0; i < outputs; ++i, row += pitch) {
        int32_t params[4];
        memcpy(params, row + pitch - 16, 16);
        if (params[0] < 0) return 0;
        if (sign) {
            int r = params[2];
            if (r < -30 || r > 31 || params[3] != (r > 0 ? 1 << (r-1) : 0)) return 0;
        } else if (params[1] < -31 || params[1] > 30 ||
                   params[3] != wz || wz < INT8_MIN || wz > INT8_MAX) return 0;
        /* Even before cancellation, fewer than 4096 pairs of DP16
         * blocks cost at most 2*65504*128^2, within a signed word. */
        int64_t lo = params[sign ? 1 : 2], hi = lo;
        for (u32 j = 0; j < k; ++j) {
            int a = (row[j]-wz) * INT8_MIN, b = (row[j]-wz) * INT8_MAX;
            lo += a < b ? a : b;
            hi += a > b ? a : b;
        }
        for (u32 j = k; j < pitch-16; ++j) if (row[j] != wz) return 0;
        int left = sign ? -params[2] : params[1];
        if (left < 0) left = 0;
        if (left) *right_only = 0;
        if (lo < (INT32_MIN >> left) || hi > (INT32_MAX >> left)) return 0;
    }
    return 1;
}

/* The 3x3 shader can insert one pad cell at either end; the 5x5 shader
 * inserts up to two pad cells at each end and also accepts unused trailing pixels. */
static int dw_axis(u32 n, u32 count, u32 stride, u32 pad, u32 k)
{
    u32 halo = k / 2;
    return n && n <= UINT16_MAX && count && count <= UINT16_MAX && pad <= halo &&
           (count-1)*stride + k <= n + pad + halo && count*stride + k > n + pad;
}

size_t npu_dw_i8(struct npu_buffer out, struct npu_dw_i8 s, struct npu_affine x, struct npu_affine y,
                 const void *table, u32 k)
{
    if (k != 3 && k != 5) return 0;
    u32 row_stride = k == 3 ? 4 : 8, pitch = dot_pitch(k * row_stride);
    if (!table || !s.c || s.c > UINT16_MAX || (k == 3 && s.w < 4) || (s.stride != 1 && s.stride != 2) ||
        !dw_axis(s.w, s.ow, s.stride, s.left, k) || !dw_axis(s.h, s.oh, s.stride, s.top, k) ||
        s.c > UINT32_MAX/s.w/s.h || !byte_affine(x, 1) || !byte_affine(y, !s.unsigned_output)) return 0;
    for (u32 i = 0; i < s.c; ++i) {
        const int8_t *row = (const int8_t *)table + (size_t)i * pitch;
        for (u32 r = 0; r < k; ++r)
            for (u32 c = k; c < row_stride; ++c)
                if (row[r * row_stride + c]) return 0;
    }
    int right_only;
    if (!valid_dot_rows(table, s.c, k * row_stride, pitch, 1, 0, &right_only)) return 0;
    struct graph g = {0};
    u32 program_bytes = k == 3 ? DW3_PROGRAM_BYTES : dw5_program_bytes(s);
    u32 *state = shader_graph(&g, out, k == 3 ? "Depthwise3" : "Depthwise5", 1,
                              k == 3 ? DOT_STATE_BYTES : DW5_STATE_BYTES, program_bytes,
                              k == 3 ? DOT_PATCH_PROGRAM : DW5_PATCH_PROGRAM,
                              &(struct nbg_span){table, (size_t)s.c * pitch}, 1, 0, 0, 0, 1);
    if (!state) return 0;
    u32 code = k == 3 ? shader_dw3(s, x.zero, y.zero, g.coeff, state, right_only)
                      : shader_dw5(s, x.zero, y.zero, g.coeff, state, right_only);
    if (!code || code > program_bytes) return 0;
    g.shader_range[1] = code;
    tensor(g.input, s.w, s.h, s.c, 3, 2, bits(x.scale), x.zero, "input/output[0]");
    tensor(g.output, s.ow, s.oh, s.c, s.unsigned_output ? 2 : 3, 2, bits(y.scale), y.zero, "uid_1_out_0");
    return seal(&g);
}

size_t npu_dot_bytes(struct npu_buffer out, u32 w, u32 h, u32 k, u32 outputs, u32 groups,
                     int sign, int out_sign, struct npu_affine x, struct npu_affine y, const void *table)
{
    u32 pitch = dot_pitch(k);
    if (!pitch || !w || !h || !outputs || w > UINT16_MAX || h > UINT16_MAX || outputs > UINT16_MAX ||
        (groups != 1 && groups != outputs) || !table || (unsigned)out_sign > (unsigned)sign ||
        !byte_affine(x, sign) || !byte_affine(y, out_sign) ||
        k > UINT32_MAX / w / h / groups || outputs > UINT32_MAX / w / h) return 0;
    int32_t wz = 0;
    if (!sign) memcpy(&wz, (const uint8_t *)table + pitch-4, 4);
    int right_only;
    if (!valid_dot_rows(table, outputs, k, pitch, sign, wz, &right_only)) return 0;
    struct graph g = {0};
    u32 *state = shader_graph(&g, out, "DotProduct", 1, DOT_STATE_BYTES, dot_program_bytes(outputs, groups, sign),
                              DOT_PATCH_PROGRAM, &(struct nbg_span){table, outputs*pitch}, 1, 0, 0, 0, 1);
    if (!state) return 0;
    /* A single long row avoids masked lanes at every spatial row end.
     * Split at the original row boundary if it exceeds the image field. */
    u32 rows = w*h > UINT16_MAX ? h : 1;
    g.shader_range[1] = shader_dot_bytes(w*h/rows, rows, k, outputs, groups, sign, out_sign, wz, y.zero,
                                        g.coeff, state, right_only);
    tensor(g.input, w, h, k*groups, 2+sign, 2, bits(x.scale), x.zero, "input/output[0]");
    if (k > 1 && w*h*groups > 1) extents(g.input, 4, (u32[]){k, w, h, groups});
    tensor(g.output, w, h, outputs, 2+out_sign, 2, bits(y.scale), y.zero, "uid_1_out_0");
    return seal(&g);
}

static u32 requant_depth(u32 w, u32 h, u32 c, u32 windows, int sign, struct npu_affine y,
                         const void *table, int *right_only, int *variable)
{
    if (!w || !h || !c || !windows || w > UINT16_MAX || h > UINT16_MAX || c > UINT16_MAX ||
        (int64_t)windows * INT16_MIN < INT32_MIN || (int64_t)windows * INT16_MAX > INT32_MAX ||
        windows > UINT32_MAX / c || !table || (unsigned)sign > 1 || !byte_affine(y, sign)) return 0;
    *right_only = 1;
    u32 depth = 0;
    int packed = 0;
    for (u32 i = 0; i < c; ++i) {
        int32_t params[4];
        memcpy(params, (const uint8_t *)table + (size_t)i * 16, sizeof params);
        if (params[0] < 0 || params[1] < -31 || params[1] > 30) return 0;
        if (!i) packed = params[3] != 0;
        u32 count = windows;
        if (packed) {
            count = (uint16_t)params[3];
            if (windows != 1 || !count || ((u32)params[3] >> 16) != depth) return 0;
        } else if (params[3]) return 0;
        depth += count;
        int left = params[1] > 0 ? params[1] : 0;
        if (left) *right_only = 0;
        int64_t lo = params[2] + (int64_t)count * INT16_MIN;
        int64_t hi = params[2] + (int64_t)count * INT16_MAX;
        if (lo < (INT32_MIN >> left) || hi > (INT32_MAX >> left)) return 0;
    }
    if ((uint64_t)w * h > UINT32_MAX / 2 / depth) return 0;
    *variable = packed;
    return depth;
}

size_t npu_requant_bytes(struct npu_buffer out, u32 w, u32 h, u32 c, u32 windows, int sign,
                              struct npu_affine y, const void *table)
{
    int right_only, packed;
    u32 depth = requant_depth(w, h, c, windows, sign, y, table, &right_only, &packed);
    if (!depth) return 0;
    struct graph g = {0};
    u32 *state = shader_graph(&g, out, sign ? "RequantI8" : "RequantU8", 1, REQUANT_STATE_BYTES, REQUANT_PROGRAM_BYTES,
                              REQUANT_PATCH_PROGRAM, &(struct nbg_span){table, (size_t)c * 16},
                              1, 0, 0, 0, 1);
    if (!state) return 0;
    u32 rows = w * h > UINT16_MAX ? h : 1;
    g.shader_range[1] = shader_requant_bytes(w * h / rows, rows, c, depth, packed ? 0 : windows,
                                             sign, y.zero, g.coeff, state, right_only);
    tensor(g.input, w, h, depth, 5, 2, 0x3f800000, 0, "input/output[0]");
    tensor(g.output, w, h, c, 2 + sign, 2, bits(y.scale), y.zero, "uid_1_out_0");
    return seal(&g);
}


/* A filter may occupy several INT16 planes. Cut only between complete
 * filters so no partial sum has to survive a tile boundary. */
static u32 requant_tile(const unsigned char *table, u32 first, u32 channels, u32 windows,
                        u32 limit, u32 *depth)
{
    u32 end = first;
    *depth = 0;
    while (end < channels) {
        u32 count = windows;
        if (!windows) {
            uint16_t n;
            memcpy(&n, table + 16*end + 12, sizeof n);
            count = n;
        }
        if (!count || count > limit - *depth) break;
        *depth += count;
        ++end;
    }
    return end;
}

size_t npu_conv_requant(struct npu_buffer out, const struct npu_conv *c, u32 channels, u32 windows,
                        int sign, struct npu_affine y, const void *table,
                        int (*decode)(const void *, unsigned, struct npu_conv *), const void *context)
{
    u32 limit = npu_conv_resident_block(c);
    if (!limit || !table || !channels || channels > c->outputs || c->outputs > NPU_CONV_OUTPUTS ||
        !windows || windows > c->outputs || (!decode && (!c->weights || !c->bias))) return 0;
    u32 w = npu_conv_width(c), h = npu_conv_height(c), tiles = 0, start;
    memcpy(&start, (const uint8_t *)table + 12, 4);
    u32 stride = start ? 0 : windows;
    if (start && windows != 1) return 0;
    for (u32 ch = 0, count; ch < channels; ++tiles) {
        u32 end = requant_tile(table, ch, channels, stride, limit, &count);
        if (end == ch) return 0;
        ch = end;
    }
    /* Each extra bank reloads the input. Spill if that would transfer
     * at least as much as writing and reading the intermediate. */
    if ((uint64_t)(tiles - 1) * c->width * c->height * c->inputs >=
        (uint64_t)4 * w * h * c->outputs) return 0;
    struct graph g = {0};
    struct layout layout = {1,1,1,2,2*tiles,1+8*tiles,40+(32+REQUANT_STATE_BYTES)*tiles,
                            tiles+1,0,tiles,0,0};
    if (!begin(&g, out, "ConvRequant", layout) || channels*16 > g.capacity) return 0;
    layer(&g, 0, "ConvRequant", 2, 2, 1);
    tensor(g.input, c->width, c->height, c->inputs, 2, 2, bits(c->input_scale), c->input_zero, "input/output[0]");
    tensor(g.output, w, h, channels, 2+sign, 2, bits(y.scale), y.zero, "uid_1_out_0");
    memcpy(g.patch, (u32[7]){1,20,8,UINT32_MAX}, 28);

    /* One row table and one shader program serve all channel tiles. */
    u32 bytes = (channels*16 + 63) & ~63u;
    if (bytes > g.capacity) return 0;
    g.coeff_range[2*tiles + 1] = channels*16;
    memcpy(g.coeff, table, channels*16);
    memset(g.coeff + channels*4, 0, bytes - channels*16);
    u32 k = c->kernel ? c->kernel : 3;
    u32 ch = 0, first = 0, taps = c->inputs*k*k;
    int right = 1;
    for (u32 i = 0; i < tiles; ++i) {
        u32 depth, end = requant_tile(table, ch, channels, stride, limit, &depth);
        if (depth > c->outputs - first) return 0;
        if (!stride && !decode) {
            for (u32 j = ch; j < end; ++j)
                g.coeff[4*j+3] -= first << 16;
        }
        int right_only, packed;
        if (requant_depth(w, h, end-ch, windows, sign, y, g.coeff + 4*ch, &right_only, &packed) != depth ||
            packed != !stride) return 0;
        right &= right_only;
        struct npu_conv part = *c;
        part.outputs = depth;
        if (decode) {
            if (!decode(context, i, &part)) return 0;
        } else {
            part.weights += (size_t)first * taps;
            part.bias += first;
        }
        u32 *d = g.descriptor + 48*i, used, addr;
        u32 size = npu_conv_lower(&part, d, (uint8_t *)g.coeff + bytes, g.capacity - bytes, &used, &addr);
        if (!size) return 0;
        if (*g.sram < used) *g.sram = used;
        g.coeff_range[2*i] = bytes;
        g.coeff_range[2*i+1] = size;
        bytes += size;
        operation(&g, 2*i, 0, 2, 1+8*i, 4, 0);
        operation(&g, 2*i+1, 0, 1, 5+8*i, 4, 1);
        g.operation[8*(2*i+1)+1] = g.operation[8*(2*i+2)+1] = i;
        const u32 patches[][7] = {
            {0,20,0,0,0,1},{1,24,1},{1,28,8,UINT32_MAX,addr},{1,20,5,i,0,1},
            {0,REQUANT_PATCH_PROGRAM,0,UINT32_MAX},{0,28,8,UINT32_MAX,addr},
            {0,76,5,tiles,16*ch},{0,124,2,0,ch*w*h}
        };
        memcpy(g.patch + 7*(1+8*i), patches, sizeof patches);
        first += depth;
        ch = end;
    }
    if (first != c->outputs || !end_coefficients(&g, bytes)) return 0;
    u32 *state = states(&g, REQUANT_PROGRAM_BYTES);
    if (!state) return 0;
    ch = 0;
    u32 rows = w*h > UINT16_MAX ? h : 1;
    for (u32 i = 0; i < tiles; ++i) {
        u32 off = 40 + i*(32+REQUANT_STATE_BYTES);
        u32 *p = state + off/4;
        const u32 execute[] = {0x08010e4c,0x0493e040,0x08010e5a,0x00451440,0x08010428,0,0x08010429,0};
        memcpy(p, execute, sizeof execute);
        memcpy(g.ranges + 2 + 4*i, (u32[]){off,32,off+32,REQUANT_STATE_BYTES}, 16);
        u32 depth, end = requant_tile(table, ch, channels, stride, limit, &depth);
        g.shader_range[2*i+1] = shader_requant_bytes(w*h/rows, rows, end-ch, depth, stride,
                                                    sign, y.zero, g.coeff, p+8, right);
        ch = end;
    }
    return seal(&g);
}

size_t npu_resize(struct npu_buffer out, u32 width, u32 height, u32 channels)
{
    return npu_resize_to(out, width, height, channels, 2 * width, 2 * height);
}

static size_t resize_image(struct npu_buffer out, u32 width, u32 height, u32 channels, u32 ow, u32 oh,
                           u32 format, struct npu_affine q, enum resize_mode mode)
{
    struct graph g = {0};
    u32 quant = format == 1 ? 0 : 2;
    u32 bytes = shader_resize_bytes(width, height, ow, oh, mode);
    const char *name = mode == BILINEAR_U8 || mode == BILINEAR_I8 ? "Bilinear2x" : "TensorScale";
    u32 *state = shader_graph(&g, out, name, 1, SHADER_RESIZE_STATE_BYTES,
                              bytes, SHADER_RESIZE_PATCH_PROGRAM, NULL, 0, 0, 0, 0, 1);
    if (!state || !shader_resize(width, height, channels, ow, oh, mode, g.coeff, state)) return 0;
    tensor(g.input, width, height, channels, format, quant, bits(q.scale), q.zero, "input/output[0]");
    tensor(g.output, ow, oh, channels, format, quant, bits(q.scale), q.zero, "uid_1_out_0");
    return seal(&g);
}

size_t npu_resize_to(struct npu_buffer out, u32 width, u32 height, u32 channels, u32 ow, u32 oh)
{
    return resize_image(out, width, height, channels, ow, oh, 1, (struct npu_affine){1,0}, NEAREST_HALF);
}

size_t npu_resize_bytes(struct npu_buffer out, u32 width, u32 height, u32 channels, u32 ow, u32 oh,
                        struct npu_affine q, int sign)
{
    if (!byte_affine(q, sign)) return 0;
    return resize_image(out, width, height, channels, ow, oh, 2+sign, q, NEAREST_BYTE);
}

size_t npu_bilinear_bytes(struct npu_buffer out, u32 width, u32 height, u32 channels, u32 ow, u32 oh,
                          struct npu_affine q, int sign)
{
    if (!byte_affine(q, sign)) return 0;
    return resize_image(out, width, height, channels, ow, oh, 2+sign, q, sign ? BILINEAR_I8 : BILINEAR_U8);
}

/* Separable temporal convolution. Four loads share the low ring, followed
 * by a diagonal 31-tap convolution + SiLU, a pair of layout changes, a 1x1
 * projection, a final transpose and a mixed-precision residual add. Each
 * consumer releases its input ring for the next result. */
size_t npu_temporal(struct npu_buffer out, const struct npu_temporal *t)
{
    enum { C = NPU_DW_CHANNELS, N = NPU_LINEAR_DFP_ROWS, H = N + NPU_DW_TAPS - 1,
           PLANE = 2 * C * N, WINDOW = (2 * C * H + 255) & ~255,
           SCRATCH = 36 * 1024, LOADS = 4 };
    if (!t || t->depth.output_fl > 30 || t->point_fl > 30 ||
        npu_transpose_tiles(H, C, SCRATCH) != LOADS) return 0;
    /* Depthwise already produces the channel-major plane required by the
     * 1x1 projection. Only the reference stream converts it out and back. */
    u32 point = t->layout == NPU_ENCODER_REFERENCE ? 3 : 1;
    u32 steps = LOADS + point + 3, layers = point + 4;
    struct graph g = {0};
    struct layout layout = {2,1,layers,layers,steps,34 + point * 5,40 + steps * 32 + 104,2,0,0,0,0};
    if (!begin(&g, out, "f_NCHW", layout)) return 0;
    u32 *d = g.descriptor, *dw = d + LOADS * 48, *pw = dw + point * 48;
    u32 first, second;
    if (!npu_depthwise_lower(&t->depth, dw, (uint8_t *)g.coeff, g.capacity, &first) ||
        first > g.capacity || (first & 63)) return 0;
    struct npu_linear linear = {N,C,C,1.0f / (1u << t->depth.output_fl),1.0f / (1u << t->point_fl),
                                t->weights,t->bias,t->scales};
    const u32 low = SRAM_BASE, end = low + PLANE;
    if (!npu_linear_dfp_lower(&linear, pw, (uint8_t *)g.coeff + first, g.capacity - first, &second, end, t->layout))
        return 0;
    /* The same gap holds each convolution's kernel cache at different times.
     * The load scratch area is free before the high ring becomes live. */
    u32 high = pw[12] > dw[12] ? pw[12] : dw[12];
    u32 limit = high + PLANE;
    if (limit > 512 * 1024 || dw[11] < low + WINDOW) return 0;
    *g.sram = limit > low + WINDOW + SCRATCH ? limit : low + WINDOW + SCRATCH;
    g.coeff_range[1] = g.coeff_range[2] = first;
    g.coeff_range[3] = second;
    u32 prefix[26];
    if ((point > 1 && (!npu_transpose_sram(dw + 48, C, N) || !npu_transpose_sram(dw + 96, N, C))) ||
        !npu_transpose_sram(pw + 48, C, N) ||
        !sp_residual_descriptor(N, C, t->point_fl, t->output_fl, high, pw + 96, prefix)) return 0;
    matrix(g.input, C, H, t->depth.input_fl, "input/output[0]");
    matrix(g.input + 28, C, N, -1, "input/output[1]");
    tensor(g.output, C, N, 0, 5, 1, (u32)t->output_fl, 0, "uid_1_out_0");

    /* Preserve the exported source-layer identities even when one operation
     * is split into four launches or has no corresponding input node. */
    const u32 last = UINT32_MAX;
    layer(&g, 0, "TensorTranspose", 8, 1, 9);
    layer(&g, 1, "ConvolutionReluPoolingLayer2", 18, 1, 5);
    if (point > 1) {
        layer(&g, 2, "TensorTranspose", 11, 1, 15);
        layer(&g, 3, "TensorTranspose", 14, 1, last);
    }
    layer(&g, point + 1, "ConvolutionReluPoolingLayer2", 16, 1, last);
    layer(&g, point + 2, "TensorTranspose", 15, 1, 2);
    layer(&g, point + 3, "TensorAdd_SP", 13, 1, 1);
    memcpy(g.patch, (u32[7]){1,20,8,last}, 28);
    u32 patch = 1;
    for (u32 i = 0; i < LOADS; ++i) {
        u32 src, dst;
        if (!npu_transpose_load_tile(d + i * 48, H, C, low, SCRATCH, i, &src, &dst)) return 0;
        operation(&g, i, 0, 8, patch, 4, 0);
        const u32 load[][7] = {{0,20,0,0,0,1},{1,24,1,0,src},
                               {1,28,8,last,low + dst},{1,76,8,last,low + WINDOW,1}};
        memcpy(g.patch + patch * 7, load, sizeof load);
        patch += 4;
    }
    for (u32 i = 0; i < point + 2; i++) {
        u32 src = i % 2 ? high : low, dst = i % 2 ? low : high;
        u32 kind = i == 0 ? 7 : i == point ? 2 : 8;
        u32 count = kind == 8 ? 5 : 6;
        operation(&g, LOADS + i, i + 1, kind, patch, count, i + 1);
        const u32 transfer[][7] = {
            {0,20,0,0,0,1},{1,24,8,last,src},{1,84,8,last,src + (i ? PLANE : WINDOW),1},
            {1,28,8,last,dst},{1,76,8,last,dst + PLANE,1},{1,20,5,i == point,0,1}
        };
        memcpy(g.patch + patch * 7, transfer, count * sizeof *transfer);
        patch += count;
    }
    operation(&g, steps - 1, layers - 1, 6, patch, 5, layers - 1);
    const u32 add[][7] = {{0,124,0,0,0,1},{1,136,8,last,high},{1,140,8,last,limit,1},{1,24,1,1},{1,28,2}};
    memcpy(g.patch + patch * 7, add, sizeof add);
    return finish(&g, first + second, TEMPORAL, prefix, steps - 1);
}

/* Project into a low SRAM ring. Compression determines the cache size,
 * so allocate it from the high input ring down once the stream is known. */
static int project_down(struct graph *g, const struct npu_linear *l, u32 *d, u32 index,
                        u32 offset, u32 input, u32 *size, enum npu_encoder_layout layout)
{
    if (offset > g->capacity || !npu_linear_dfp_lower(l, d, (uint8_t *)g->coeff + offset,
                                                     g->capacity - offset, size, SRAM_BASE, layout)) return 0;
    u32 cache = d[12] - d[11];
    if (SRAM_BASE + 2 * l->rows * l->outputs + cache > input) return 0;
    d[11] = input - cache;
    d[12] = input;
    g->coeff_range[index * 2] = offset;
    g->coeff_range[index * 2 + 1] = *size;
    return 1;
}

static size_t feedforward(struct npu_buffer out, const struct npu_feedforward *f,
                          const struct npu_entry *entry)
{
    enum { N = 128, C = 176, H = 4 * C, PLANE = 2 * N * C, WIDE = 2 * N * H,
           END = SRAM_BASE + 2 * WIDE, HALF = 7, ADD = 8 };
    if (!f || !f->affine || f->up.rows != N || f->up.inputs != C || f->up.outputs != H ||
        f->down.rows != N || f->down.inputs != H || f->down.outputs != C ||
        !npu_layernorm_parameters(C, f->affine, f->affine + C, f->norm_fl) ||
        !npu_layernorm_parameters(C, f->affine + 2*C, f->affine + 3*C, f->output_fl)) return 0;
    u32 norm = npu_layernorm_steps(N, C), init = npu_layernorm_states(N, C);
    u32 patch = npu_layernorm_patches(N, C) + npu_layernorm_groups(C);
    /* Swish is elementwise, so retain the up projection's layout through
     * the activation. Physical stage order selects the ring, while source
     * stage IDs select parameters and preserve layer identities. */
    static const uint8_t native[] = {0,1,2,4,6,7,9,10};
    const int reference = f->layout == NPU_ENCODER_REFERENCE;
    const u32 layers = reference ? 11 : sizeof native;
    const u32 stages = layers - 2;
    const u32 down_at = reference ? 5 : 3, swish_at = (down_at + 1) / 2;
    u32 prefix[18];
    struct layout layout = {1,1,layers,stages + 10,2 * norm + stages,2 * patch + stages * 5 + 3,
                            2 * init - 40 + stages * 32 + (reference ? sizeof prefix : 0),5,4*C*4,0,4,0};
    struct npu_head_site site = {layers, layout.steps, layout.patches - 1, layout.state_bytes, f->layout};
    struct graph g = {0};
    if (entry) {
        if (entry->q_fl > 16 || entry->k_fl > 16 || entry->v_fl > 16) return 0;
        int direct = f->layout == NPU_ENCODER_NATIVE;
        u32 head_steps = direct ? NPU_HEAD_STEPS : NPU_HEAD_REFERENCE_STEPS;
        layout.outputs = 4;
        layout.layers += direct ? head_steps : 12;
        layout.operations += direct ? head_steps : 12;
        layout.steps += head_steps;
        /* Exporting the residual eliminates the SRAM ring-end patch. */
        layout.patches = site.patch + (direct ? NPU_HEAD_PATCHES : NPU_HEAD_REFERENCE_PATCHES);
        layout.state_bytes += head_steps * 32;
        layout.coefficients += 3;
    }
    if (!begin(&g, out, "f_NCHW", layout) || g.capacity < 3 * NPU_LN_COEFF) return 0;
    *g.sram = END;
    tensor(g.input, C, N, 0, 5, 1, f->input_fl, 0, "input/output[0]");
    if (entry) {
        tensor(g.output, C, N, 0, 5, 1, f->residual_fl, 0, "uid_7_out_0");
        tensor(g.output+28, 44, N, 8, 5, 1, entry->q_fl, 0, "uid_6_out_0");
        tensor(g.output+56, N, 44, 4, 5, 1, entry->k_fl, 0, "uid_5_out_0");
        tensor(g.output+84, 45, N, 4, 5, 1, entry->v_fl, 0, "uid_4_out_0");
        g.output[28] = g.output[56] = g.output[84] = 3;
    } else matrix(g.output, C, N, f->output_fl, "uid_1_out_0");
    memcpy(g.constants, f->affine, 4 * C * sizeof(float));
    for (u32 i = 0; i < 4; ++i) {
        g.constant_range[2*i] = i * C * 4;
        g.constant_range[2*i+1] = C * 4;
    }

    /* The two normalized tensors each feed one consumer. Alternate the
     * low and high rings and reuse the intervening space for coefficients. */
    u32 *d = g.descriptor + norm * 48, up, down;
    if (!project_down(&g, &f->up, d + 48, 1, NPU_LN_COEFF, END - PLANE, &up, f->layout) ||
        !project_down(&g, &f->down, d + down_at*48, 3, 2*NPU_LN_COEFF + up, END - WIDE, &down, f->layout)) return 0;
    const u32 tables[] = {0, NPU_LN_COEFF + up, 2*NPU_LN_COEFF + up + down};
    u32 bytes = tables[2] + NPU_LN_COEFF;
    if (entry) bytes = npu_heads_lower(g.descriptor, g.operation, g.patch, g.ranges,
        &entry->q, &entry->v, &entry->k, g.coeff, g.coeff_range, bytes, g.capacity, site);
    u32 *state = states(&g, bytes);
    if (!state) return 0;
    if (entry) npu_heads_states(state + site.state_bytes / 4, layout.steps - site.step);
    for (u32 i = 0; i < 3; ++i) {
        g.coeff_range[4*i] = tables[i];
        g.coeff_range[4*i+1] = NPU_LN_TABLE;
        memset(g.coeff + tables[i]/4, 0, NPU_LN_COEFF);
    }
    if (!npu_layernorm_embedded(NPU_LN_INPUT, 0, END, f->input_fl, f->norm_fl, g.descriptor, g.operation,
                            g.patch, g.ranges, state, g.coeff) ||
        !npu_layernorm_embedded(entry ? NPU_LN_QKV : NPU_LN_OUTPUT, stages, END, f->residual_fl, f->output_fl, g.descriptor, g.operation,
                            g.patch, g.ranges, state, g.coeff + tables[2]/4) ||
        !npu_transpose_sram(d, N, C) ||
        (reference &&
         (!npu_transpose_sram(d + 2*48, H, N) || !npu_transpose_sram(d + 4*48, N, H))) ||
        !activation_swish_lower(N, H, f->linear1_fl, f->swish_fl, d + swish_at*48, g.coeff + tables[1]/4) ||
        !npu_transpose_sram(d + (down_at + 1)*48, C, N) ||
        (reference && !activation_half_lower(N, C, 54, d + (stages - 2)*48, prefix)) ||
        !activation_residual_lower(N, C, f->input_fl, f->linear2_fl, f->residual_fl,
                                   entry ? END - 512 : SRAM_BASE + PLANE, !entry, d + (stages - 1)*48)) return 0;

    /* IDs and source nodes describe the exported graph before splitting
     * projections into layout changes and kernels. UINT32_MAX is synthetic. */
    const u32 last = UINT32_MAX;
    /* The same computation sits at different source nodes in each block. */
    static const char *const names[] = {
        "LayerNormalizationLayer_SP", "TensorTranspose", "ConvolutionReluPoolingLayer2",
        "TensorTranspose", "ActivationLayer", "TensorTranspose", "ConvolutionReluPoolingLayer2",
        "TensorTranspose", "TensorMul_SP", "TensorAdd", "LayerNormalizationLayer_SP"
    };
    const u32 source[][11] = {{9,last,last,7,6,last,last,4,3,2,1},
                              {22,last,last,21,18,last,last,16,12,7,15}};
    const u32 id[] = {7,14,16,15,9,17,19,18,11,12,13};
    for (u32 index = 0; index < layers; ++index) {
        u32 i = reference ? index : native[index];
        layer(&g, index, names[i], id[i] + (entry ? i >= 1 && i <= 7 && i != 4 ? 15 : 9 : 0),
              i == 0 || i == 10 ? 5 : 1, source[!!entry][i]);
    }
    if (entry) {
        const u32 tail[] = {11,6,13,4,19,5};
        u32 index = layers;
        for (u32 i = 0; i < 3; ++i) {
            u32 node = 35 + 3*i;
            int direct = f->layout == NPU_ENCODER_NATIVE;
            if (!direct || !i) layer(&g, index++, "TensorTranspose", node, 1, last);
            layer(&g, index++, "ConvolutionReluPoolingLayer2", node+2, 1, direct && i == 2 ? tail[5] : last);
            if (!direct) layer(&g, index++, "TensorTranspose", node+1, 1, tail[2*i]);
            if (!direct || i != 2) layer(&g, index++, "TensorTranspose", 26+i, 1, tail[2*i+1]);
        }
    }

    const u32 width[] = {PLANE, PLANE, WIDE, WIDE, WIDE, WIDE, PLANE, PLANE, PLANE, PLANE};
    u32 offset = init;
    for (u32 pos = 0; pos < stages; ++pos) {
        u32 i = reference ? pos : native[pos + 1] - 1u;
        u32 index = norm + pos, in = pos % 2 ? END - width[i] : SRAM_BASE;
        u32 dest = pos % 2 ? SRAM_BASE : END - width[i+1];
        /* Halving changes the binary point only. The adder already
         * applies it. Transpose straight into a free plane between
         * its low input cache and the high residual destination. */
        const u32 transposed = SRAM_BASE + 2 * PLANE;
        if (!reference && i == HALF - 1) dest = transposed;
        if (!reference && i == ADD) {
            in = transposed;
            dest = END - PLANE;
        }
        u32 kernel = i == 1 || i == 3 || i == 5;
        u32 kind = i == 3 ? 7 : i == HALF ? 6 : kernel || i == ADD ? 2 : 8;
        u32 count = 5 + kernel + (i == ADD && !entry);
        operation(&g, index, pos + 1, kind, patch, count, pos + 5);
        u32 program = i == HALF ? sizeof prefix : 0;
        const u32 transfer[][7] = {
            {0,20+program,0,0,0,1}, {1,24,8,last,in}, {1,84,8,last,in+width[i],1},
            {1,28,8,last,dest}, {1,76,8,last,dest+width[i+1],1}, {1,20,5,(i+1)/2,0,1}
        };
        const u32 residual[][7] = {
            {0,20,0,0,0,1}, {1,136,8,last,in}, {1,140,8,last,in+PLANE,1},
            {1,24,1,0}, {1,28,entry ? 2 : 8,entry ? 0 : last,entry ? 0 : dest}, {1,76,8,last,END,1}
        };
        memcpy(g.patch + patch * 7, i == ADD ? residual : transfer, count * 28);
        patch += count;
        g.ranges[2*index+2] = offset;
        g.ranges[2*index+3] = program + 32;
        if (program) memcpy(state + offset/4, prefix, program);
        const u32 run[] = {0x08010e4c,i == ADD ? 0x04b3f040 : 0x04b3e040,
                           0x08010e5a,0x00451440,0x08010428,0,0x08010429,0};
        memcpy(state + (offset + program)/4, run, sizeof run);
        offset += program + sizeof run;
    }
    return seal(&g);
}

size_t npu_feedforward(struct npu_buffer out, const struct npu_feedforward *f)
{
    return feedforward(out, f, NULL);
}

size_t npu_entry(struct npu_buffer out, const struct npu_entry *e)
{
    return e ? feedforward(out, &e->ff, e) : 0;
}

/* The projections and normalization reuse the same scratch space. */
size_t npu_context(struct npu_buffer out, const struct npu_context *c)
{
    enum { C = 176, N = 128, PLANE = 2*N*C };
    if (!c || c->input_fl > 15 || c->project_fl > 15 ||
        c->project.rows != N || c->project.inputs != C || c->project.outputs != C ||
        c->gate.rows != N || c->gate.inputs != C || c->gate.outputs != 2*C ||
        !c->affine || !npu_layernorm_parameters(C, c->affine, c->affine+C, c->norm_fl)) return 0;
    struct graph g = {0};
    int direct = c->layout == NPU_ENCODER_NATIVE;
    u32 loads = direct ? 1 : NPU_TRANSPOSE_HEAD_TILES;
    u32 project = loads + !direct, norm = project + 3;
    u32 gate = norm + npu_layernorm_steps(N, C);
    u32 patch = 1 + 4*loads + 5*!direct + 6 + 5 + 5;
    u32 gate_patch = patch + npu_layernorm_patches(N, C) - 1 + npu_layernorm_groups(C);
    u32 add[26], glu[NPU_GLU_PREFIX_WORDS];
    u32 bytes = npu_layernorm_states(N, C) + (norm + 4) * 32 + sizeof add + sizeof glu;
    struct layout l = {2,2,10-direct,14-direct,gate+4,gate_patch+22,bytes,3,2*C*4,0,2,0};
    if (!begin(&g, out, "f_NCHW", l)) return 0;
    u32 *d = g.descriptor, *first = d + project*48, *second = d + (gate+1)*48;
    u32 a, b;
    if (!npu_linear_dfp_lower(&c->project, first, (uint8_t *)g.coeff, g.capacity, &a, SRAM_BASE, c->layout) ||
        a + NPU_LN_COEFF > g.capacity) return 0;
    u32 offset = a + NPU_LN_COEFF;
    if (!npu_linear_dfp_lower(&c->gate, second, (uint8_t *)g.coeff + offset,
                              g.capacity - offset, &b, SRAM_BASE + 2*PLANE, c->layout)) return 0;
    /* Compression can make either cache smaller than the space needed
     * for normalization's two float planes and 128 row statistics. */
    u32 size = first[12] - first[11], high = SRAM_BASE + PLANE + size;
    if (high < second[12]) high = second[12];
    if (high < SRAM_BASE + 3*PLANE + 4*N) high = SRAM_BASE + 3*PLANE + 4*N;
    u32 end = high + PLANE;
    if (end > 512*1024) return 0;
    first[11] = high - size;
    first[12] = high;
    *g.sram = end;
    const u32 coeffs[] = {0,a,a,NPU_LN_TABLE,offset,b};
    memcpy(g.coeff_range, coeffs, sizeof coeffs);
    g.constant_range[1] = g.constant_range[2] = g.constant_range[3] = C*4;
    memcpy(g.constants, c->affine, 2*C*4);
    tensor(g.input, 44, N, 4, 5, 1, c->input_fl, 0, "input/output[0]");
    g.input[0] = 3; /* heads, frames, channels */
    matrix(g.input+28, C, N, -1, "input/output[1]");
    tensor(g.output, C, N, 0, 5, 1, c->residual_fl, 0, "uid_3_out_0");
    matrix(g.output+28, C, N, c->output_fl, "uid_2_out_0");
    const u32 last = UINT32_MAX;
    u32 index = 0;
    layer(&g, index++, "TensorTranspose", 10, 1, 10);
    if (!direct) layer(&g, index++, "TensorTranspose", 17, 1, last);
    layer(&g, index++, "ConvolutionReluPoolingLayer2", 19, 1, last);
    layer(&g, index++, "TensorTranspose", 18, 1, 6);
    layer(&g, index++, "TensorAdd_SP", 12, 1, 3);
    layer(&g, index++, "LayerNormalizationLayer_SP", 13, 5, 9);
    layer(&g, index++, "TensorTranspose", 20, 1, last);
    layer(&g, index++, "ConvolutionReluPoolingLayer2", 22, 1, last);
    layer(&g, index++, "TensorTranspose", 21, 1, 7);
    layer(&g, index++, "MultiStreamProcessor_SP", 23, 1, last);
    u32 *state = states(&g, offset + b);
    memset(g.coeff + a/4, 0, NPU_LN_COEFF);
    if (!state || !sp_residual_descriptor(N, C, c->project_fl, c->residual_fl, high, first + 96, add) ||
        !npu_glu_projection(N, 2*C, c->gate_fl, c->output_fl, 60, second + 96, glu)) return 0;

    const u32 base[] = {1,20,8,last};
    memcpy(g.patch, base, sizeof base);
    for (u32 i = 0; i < loads; ++i) {
        u32 src = 0, dst = 0, at = direct ? high : SRAM_BASE;
        if (direct) {
            if (!npu_transpose_heads(d, 4, C/4, high, 0)) return 0;
        } else if (!npu_transpose_head_tile(d + 48*i, at, i, &src, &dst)) return 0;
        operation(&g, i, 0, 8, 1 + 4*i, 4, 0);
        const u32 load[][7] = {{0,20,0,0,0,1},{1,24,1,0,src},
                               {1,28,8,last,at + dst},{1,76,8,last,at + PLANE,1}};
        memcpy(g.patch + (1 + 4*i)*7, load, sizeof load);
    }
    /* The native head load already writes channel-major rows into the
     * high ring. The normalized gate input still needs a transpose. */
    for (u32 i = 0; i < 2; ++i) {
        u32 start = i ? gate : project - 1, layer_id = (i ? 6 : 1) - direct;
        u32 fn = i ? layer_id + 4 : layer_id;
        u32 row = i ? gate_patch : 1 + loads * 4;
        u32 width = (i+1) * PLANE, dest = end - width;
        u32 skip = !i && direct;
        if ((!skip && !npu_transpose_sram(d + start*48, N, C)) ||
            !npu_transpose_sram(d + (start+2)*48, (i+1)*C, N)) return 0;
        for (u32 j = skip; j < 3; ++j) {
            u32 count = j == 1 ? 6 : 5;
            operation(&g, start+j, layer_id+j, j == 1 ? 2 : 8, row, count, fn+j);
            const u32 move[][7] = {
                {0,20,0,0,0,1},{1,24,8,last,j == 1 ? high : SRAM_BASE},
                {1,84,8,last,j == 1 ? end : SRAM_BASE + (j ? width : PLANE),1},
                {1,28,8,last,j == 1 ? SRAM_BASE : j ? dest : high},
                {1,76,8,last,j == 1 ? SRAM_BASE + width : end,1},{1,20,5,2*i,0,1}
            };
            memcpy(g.patch + row*7, move, count * 28);
            row += count;
        }
        operation(&g, start+3, layer_id+3, 6, row, 5+i, fn+3);
        const u32 sum[][7] = {{0,20+sizeof add,0,0,0,1},{1,136,8,last,high},
                              {1,140,8,last,end,1},{1,24,1,1},{1,28,2}};
        const u32 gated[][7] = {{0,20+sizeof glu,0,0,0,1},{1,136,8,last,dest},
                               {1,140,8,last,end,1},{1,24,8,last,dest + 2*C},
                               {1,84,8,last,end,1},{1,28,2,1}};
        memcpy(g.patch + row*7, i ? gated : sum, i ? sizeof gated : sizeof sum);
    }
    if (!npu_layernorm_embedded(NPU_LN_GLU, norm, end, c->residual_fl, c->norm_fl,
            d, g.operation, g.patch, g.ranges, state, g.coeff + a/4)) return 0;
    u32 pos = 40;
    for (u32 i = 0; i < g.steps; ++i) {
        if (i >= norm && i < gate) { pos += g.ranges[2*i+3]; continue; }
        u32 prefix = i + 1 == norm ? sizeof add : i + 1 == g.steps ? sizeof glu : 0;
        g.ranges[2*i+2] = pos;
        g.ranges[2*i+3] = prefix + 32;
        if (prefix) memcpy(state + pos/4, i + 1 == norm ? add : glu, prefix);
        const u32 run[] = {0x08010e4c,prefix ? 0x04b3f040 : 0x04b3e040,
                           0x08010e5a,0x00451440,0x08010428,0,0x08010429,0};
        memcpy(state + (pos + prefix)/4, run, sizeof run);
        pos += prefix + sizeof run;
    }
    return pos == g.state_bytes ? seal(&g) : 0;
}

/* Each stage appends its descriptor, operand patches and completion packet
 * in execution order. Only the reciprocal program has no NN descriptor. */
void attn_emit(struct attn_sections *s, u32 owner, u32 sub, u32 kind,
               const u32 data[][7], u32 count, u32 slots, int more)
{
    u32 i = ++s->step, shader = kind == 1;
    u32 index = shader ? 0 : s->neural++;
    const u32 op[] = {kind,index,s->layer[owner],i,s->patch,count,0,s->first[owner] + sub};
    memcpy(s->operations + 8 * i, op, sizeof op);
    memcpy(s->patches + s->patch * 7, data, count * sizeof *data);
    s->patch += count;
    u32 bytes = SHADER_DIVISION_STATE_BYTES;
    if (!shader) {
        u32 prefix = slots ? 8 + 16 * slots : 0;
        u32 flags = data[1][1] == 136 ? 0x04b3f040 : 0x04b3e040;
        const u32 run[] = {0x08010e4c,flags,0x08010e5a,0x00451440,0x08010428,more,0x08010429,0};
        bytes = prefix + (more ? 24 : 32);
        memcpy(s->states + (s->offset + prefix) / 4, run, bytes - prefix);
        s->d += 48;
        s->slot += slots;
    }
    s->ranges[2*i] = s->offset;
    s->ranges[2*i+1] = bytes;
    s->offset += bytes;
}

size_t npu_attention(struct npu_buffer out, const struct npu_attention *f)
{
    enum { TABLE = 4160, COEFF = 3 * TABLE + 64 };
    if (!f || (unsigned)f->layout > NPU_ENCODER_REFERENCE) return 0;
    int direct = f->layout == NPU_ENCODER_NATIVE;
    struct graph g = {0};
    /* A direct relative-score view replaces one shift. Both row products
     * replace four pairs of vector loads and per-head multiplications. */
    struct layout l = direct ? (struct layout){8,3,23,26,ATTN_NATIVE_NN+1,202,2856,4,64,1,1,0}
                             : (struct layout){8,3,24,29,ATTN_REFERENCE_NN+1,266,5256,4,64,1,1,0};
    if (!begin(&g, out, "f_NCHW", l)) return 0;
    u32 *coeff = g.coeff;
    u32 pos = (u32)(coeff - g.base) * 4;
    /* Shader instructions have stricter alignment than the tables. */
    u32 bytes = COEFF + (-(pos + COEFF) & 255);
    if (g.capacity < bytes) return 0;
    section(g.base, g.tail, NBG_COEFF, pos, COEFF, 1);
    g.tail += ENTRY;
    g.capacity -= bytes;
    g.coeff += bytes / 4;
    memset(coeff, 0, bytes);
    coeff[3 * TABLE / 4] = 0x3c00;
    const u32 tables[] = {0,ACT_BYTES,TABLE,ACT_BYTES,2*TABLE,ACT_BYTES,3*TABLE,2};
    memcpy(g.coeff_range, tables, sizeof tables);
    g.constants[0] = 0x3f800000;
    g.constant_range[1] = 4;
    g.shader_range[1] = f->check_midpoint ? SHADER_MASS_CODE_BYTES : SHADER_DIVISION_CODE_BYTES;
    u32 *state = states(&g, (f->check_midpoint ? SHADER_MASS_PROGRAM_WORDS : SHADER_DIVISION_PROGRAM_WORDS) * 4);
    if (!state) return 0;
    *g.sram = SRAM_BASE + (4 * 64 * (190 + 191 + 128) * 2);
    const u32 init[] = {1,20,8,UINT32_MAX};
    memcpy(g.patch, init, sizeof init);

    const int fl[] = {f->q,f->k,f->position,-1,f->v,f->context,-1,f->previous_sum,
                      f->maximum,f->sum,f->output};
    const u32 dims[][3] = {{44,64,8},{128,44,4},{191,44,4},{128,1,1},{45,128,4},
                           {44,64,4},{1,64,4},{1,64,4},{1,64,4},{1,64,4},{44,64,4}};
    char input[] = "input/output[0]", output[] = "uid_5_out_0";
    for (u32 i = 0; i < 11; ++i) {
        u32 *t = i < 8 ? g.input + 28*i : g.output + 28*(i-8);
        int half = i == 3 || i == 6;
        if (!half && (fl[i] < 0 || fl[i] > 16)) return 0;
        input[13] = '0' + i;
        if (i >= 8) output[4] = '5' - (i - 8);
        tensor(t, dims[i][0], dims[i][1], dims[i][2], half ? 1 : 5, !half,
               half ? 0x3f800000u : (u32)fl[i], 0, i < 8 ? input : output);
        t[0] = 3;
    }
    static const char *const names[] = {
        "TensorStrideSlice","BatchGemm","TensorStrideSlice","BatchGemm","TensorStrideSlice",
        "TensorAdd","TensorAdd_SP","TensorReduceMax_SP","TensorSub_SP","ActivationLayer",
        "TensorAdd_SP","TensorSub_SP","LUT","TensorAdd_SP","BatchGemm","TensorSub_SP",
        "LUT","TensorAdd_SP","TensorMul","TensorMul_SP","TensorAdd","TensorAdd","TensorDiv","TensorMul_SP"
    };
    static const u32 ids[] = {29,30,31,32,33,34,35,36,37,38,39,40,42,44,46,41,43,45,47,48,50,49,51,52};
    static const u32 nodes[] = {30,26,34,33,31,21,19,10,20,11,5,28,23,16,15,29,25,17,8,12,6,4,7,3};
    struct attn_sections s = {
        .d=g.descriptor,.operations=g.operation,.patches=g.patch,.ranges=g.ranges,
        .states=state,.coeff=coeff,.shader=g.coeff,.direct=direct,.patch=1,.offset=g.ranges[1]
    };
    u32 layers = 0, ops = 0;
    for (u32 i = 0; i < ATTN_LAYERS; ++i) {
        if (direct && i == 4) continue;
        int factor = i == 19 || i == 23;
        u32 count = 1 + (i == 6 || i == 7 || i == 11 || (factor && !direct));
        s.layer[i] = layers;
        s.first[i] = ops;
        const char *name = direct && i == 11 ? "TensorSub" :
                           direct && factor ? "TensorMul" : names[i];
        layer(&g, layers++, name, ids[i], count, nodes[i]);
        ops += count;
    }
    if (layers != l.layers || ops != l.operations || !attn_dot_lower(&s, f) ||
        !attn_reduce_lower(&s, f) || !attn_rescale_lower(&s, f) || !attn_finish_lower(&s, f) ||
        s.step != l.steps || s.patch != l.patches || s.offset != l.state_bytes) return 0;
    return seal(&g);
}

size_t npu_subsample(struct npu_buffer out, const struct npu_subsample_kernel stages[3],
                     const struct npu_cancel *cancel)
{
    struct graph g = {0};
    struct layout l = {2,1,7,9,SUBSAMPLE_STEPS,SUBSAMPLE_PATCHES,SUBSAMPLE_STATE_BYTES,5,0,0,0,1};
    if (!stages || npu_cancelled(cancel) || !begin(&g, out, "f_NCHW", l) ||
        g.capacity < SUBSAMPLE_PAD_BYTES + SUBSAMPLE_SHIFT_BYTES) return 0;
    u32 offset = SUBSAMPLE_PAD_BYTES;
    for (u32 i = 0; i < 3; ++i) {
        u32 size;
        if (!npu_subsample_encode(i, stages + i, (uint8_t *)g.coeff + offset,
                                   g.capacity - offset - SUBSAMPLE_SHIFT_BYTES, &size) ||
            npu_cancelled(cancel)) return 0;
        g.coeff_range[2*i+2] = offset;
        g.coeff_range[2*i+3] = size;
        offset += size;
    }
    u32 *state = states(&g, offset + SUBSAMPLE_SHIFT_BYTES);
    if (!state || !subsample_layout(g.descriptor, g.operation, g.patch, g.ranges, state,
                                    g.coeff, g.coeff_range, g.sram, g.pool)) return 0;
    tensor(g.input, 80, 515, 1, 5, 1, 12, 0, "input/output[0]");
    tensor(g.input+28, 41, 258, 1, 5, 1, 12, 0, "input/output[1]");
    tensor(g.output, 176, 128, 0, 5, 1, (u32)-1, 0, "uid_1_out_0");
    layer(&g, 0, "TensorPadOperation2", 13, 1, 12);
    layer(&g, 1, "TensorTranspose", 14, 2, 10);
    layer(&g, 2, "TensorCopy", 16, 1, 8);
    layer(&g, 3, "ConvolutionReluPoolingLayer2", 25, 1, 6);
    layer(&g, 4, "ConvolutionReluPoolingLayer2", 26, 1, 4);
    layer(&g, 5, "ConvolutionReluPoolingLayer2", 27, 1, 3);
    layer(&g, 6, "TensorTranspose", 22, 2, 2);
    return seal(&g);
}

/* Internal addresses are byte offsets into the external pool. UINT32_MAX
 * connects two consecutive filters through SRAM. Regenerate all descriptors
 * from decoded parameters before applying the memory layout. */
size_t npu_vision(struct npu_buffer out, struct npu_decode_workspace *w, struct npu_vision_layout layout,
                  int (*next)(void *, struct npu_vision_step *), void *context)
{
    struct graph g = {0};
    u32 steps = layout.steps, kernels = layout.kernels, links = layout.links;
    if (layout.input_scale < 0x00800000 || layout.input_scale >= 0x7f800000 ||
        layout.output_scale < 0x00800000 || layout.output_scale >= 0x7f800000) return 0;
    u32 residual = layout.residual ? steps - kernels : 0;
    int resident = layout.residual == UINT32_MAX;
    if (!kernels || kernels > steps || (!resident && layout.residual > 256) ||
        (resident && (links != steps-1 || layout.pieces)) ||
        layout.rgb > 1 || (layout.rgb && residual) ||
        (layout.residual && !residual) || links >= steps ||
        layout.pieces > steps || steps > UINT32_MAX / 192 || steps > out.bytes / 192) return 0;
    struct layout l = {1,1,steps,steps,steps,1+3*steps+kernels+2*links+residual*(1+resident)+layout.pieces,
                       40+32*steps-8*links,kernels,0,0,0,1};
    if (!begin(&g, out, "vision", l)) return 0;
    memcpy(g.patch, (u32[7]){1,20,8,UINT32_MAX}, 28);
    u32 produced = 0; /* Output bytes produced in each plane, in row order. */
    u32 bank_offset = 0, bank_ring = 0;
    /* A strip chain can accumulate a complete image above its two
     * temporary rings. The full consumer releases it after the last row. */
    u32 held = 0, filled = 0, full_pitch = 0, writer = 0;
    u32 full_width = 0, planes = 0, zero_point = 0, image_zero = UINT32_MAX;
    int complete = 0;
    u32 ci = 0, first = 1, off = 0, peak = 0, pending = 0, address = 0, projected_rows = 0;
    for (u32 i = 0; i < steps; ++i) {
        struct npu_vision_step s = {0};
        if (!next(context, &s)) return 0;
        u32 *d = g.descriptor + i*48, *p = s.words;
        int last = i + 1 == steps;
        struct npu_pool2d window;
        int pool = !s.bytes && npu_decode_maxpool_bytes(p, &window);
        int internal = resident && !s.bytes;
        int add = !resident && !s.bytes && !pool && residual;
        int projection = s.halo & VISION_PROJECTION;
        int load = s.src == UINT32_MAX, store = s.dst == UINT32_MAX;
        int input = !i || (s.halo & VISION_INPUT), output = last || add || (s.halo & VISION_OUTPUT);
        /* A whole-image suffix supplies explicit SRAM offsets. Its first
         * step refills from the pool and its last drains to the output. */
        int placed = s.height == UINT32_MAX;
        u32 parent = 0, end = 0, other = 0;
        if (resident && (!placed || (internal && (!i || last || pool)) || input != !i || output != last)) return 0;
        if (placed) {
            if ((s.halo & ~(VISION_OUTPUT | (resident ? VISION_INPUT : 0))) || s.ring_bytes ||
                (!resident && (input || residual)) || held || bank_offset ||
                (pending && pending != UINT32_MAX) || (!s.bytes && !pool && !internal)) return 0;
            load = pending != 0;
            store = !last;
            /* Packed images have implicit pitches. The two pitch slots
             * instead describe the complete destination allocation. */
            if (internal) other = s.src_pitch;
            parent = internal ? s.dst : s.src_pitch;
            end = s.dst_pitch;
            s.src_pitch = s.dst_pitch = s.height = 0;
        } else if (pending == UINT32_MAX) return 0;
        int secondary = add && input;
        if (add != !!projected_rows || (projection && (!residual || add)) ||
            (residual && !resident && output && !add)) return 0;
        s.halo &= ~(VISION_INPUT | VISION_OUTPUT | VISION_PROJECTION);
        if (s.height >= 8192 || s.halo > 15 || (s.halo && !s.height)) return 0;
        unsigned top = s.halo & 3, bottom = s.halo >> 2;
        if (load != !!pending || (load && input && !secondary) || (store && (!links || output)) ||
            ((load || store) && !s.bytes && !add && !internal && !pool)) return 0;
        if (s.ring_bytes % 256 || s.ring_bytes > 512*1024 - SRAM_BASE) return 0;
        if (!load) {
            if (filled && s.ring_bytes != held) return 0;
            held = s.ring_bytes;
            s.ring_bytes = 0;
        }
        if (held && (!store || projection || add || s.ring_bytes)) return 0;
        if (complete && (projection || add)) return 0;
        if (bank_offset && s.ring_bytes != bank_ring) return 0;
        if (s.ring_bytes && (!store || !s.bytes || projection || s.height || complete)) return 0;
        u32 limit = 512 * 1024 - held, piece = 0;
        u32 bank = UINT32_MAX;
        if (!load) image_zero = UINT32_MAX;
        uint64_t read, written;
        if (internal) {
            /* Keep the two rounded operands in their original order.
             * The skip ring uses 32-byte units, the others use 64. */
            u32 shape[] = {p[1] >> 6 & 8191, p[1] >> 19, p[4] & 16383};
            if (g.input[7] != 3 || !nbg_add_descriptor(d, shape, p[22] & 255, p[22] >> 8 & 255,
                    nbg_add_left(p), nbg_add_right(p), p[36] & 65535, p[29], p[30], 1, p[40] ? 0 : -1) ||
                (!s.encoded && memcmp(p, d, sizeof s.words))) return 0;
            read = written = (uint64_t)shape[0]*shape[1]*shape[2];
            if ((other & 255) || other < SRAM_BASE || other >= limit || read > limit - other) return 0;
            d[33] = ((read + 255) & ~255u) / 32;
            d[35] &= 0xfc000000;
        } else if (add) {
            const u32 *shape = g.input + 1;
            u32 width = shape[0], h = shape[1], c = shape[2], oz = layout.residual - 1;
            u32 pitch = width*h, plane = width*projected_rows;
            int sign = g.input[7] == 3, skip = (int32_t)g.input[11];
            u32 left = secondary ? (uint8_t)skip : image_zero;
            uint8_t right = secondary ? image_zero : (uint8_t)skip;
            u32 band[] = {width, projected_rows, c};
            if (!load || s.dst != produced || layout.output_rank != 4 ||
                s.src_pitch || s.dst_pitch || s.height || s.halo || plane > pitch - produced ||
                last != (produced + plane == pitch) ||
                (!s.encoded && (!nbg_restore_add(d, p, shape, left, oz, sign, right) ||
                                memcmp(d, p, sizeof s.words))) ||
                !nbg_restore_add(d, p, band, left, oz, sign, right)) return 0;
            if (secondary) {
                if (!nbg_link_secondary_add(d, pitch, address, (pending + 255) & ~255u)) return 0;
            } else nbg_add_pitch(d, pitch);
            read = (uint64_t)plane*c;
            written = (uint64_t)(c-1)*pitch + plane;
            produced += plane;
            projected_rows = 0;
            if (last) tensor(g.output, width, h, c, 2 + sign, 2, layout.output_scale,
                             oz - sign * 128, "uid_1_out_0");
        } else if (s.bytes) {
            /* All three type fields must agree across the image graph.
             * INT8 stores the input zero as a raw byte and biases only
             * the output zero by 128. */
            u32 sign = (p[1] & 63) == 0x2a;
            if (ci >= kernels || (i && g.input[7] != 2 + sign) ||
                (sign && layout.rgb)) return 0;
            u32 channels = p[4] & 16383, groups = p[22] & (1u << 17) ? channels : 1;
            struct npu_conv c = {.width=p[1] >> 6 & 8191,.height=p[1] >> 19,
                .inputs=groups > 1 ? channels : p[0] >> 6 & 16383,.outputs=channels,
                .input_zero=p[15] >> 2,.output_zero=(p[22] >> 8) ^ (sign * 128),
                .input_scale=1,.output_scale=1,.groups=groups};
            npu_conv_geometry(&c, p);
            u32 sram;
            uint8_t *banks = (uint8_t *)g.coeff, *dst = banks + off;
            struct npu_conv_bank *b = w->conv;
            if (!npu_conv_unpack(p, s.coeff, s.bytes, &c, sign ? b->weights : w->single.weights,
                                 sign ? sizeof b->weights : sizeof w->single.weights,
                                 sign ? b->bias : w->single.bias, sign ? b->scales : NULL)) return 0;
            if (s.ring_bytes && (c.kernel != 1 || c.stride != 1 || c.max_pool || groups != 1))
                return 0;
            if (!s.encoded && (npu_conv_lower(&c, d, dst, g.capacity - off, &sram, NULL) != s.bytes ||
                               memcmp(dst, s.coeff, s.bytes) || memcmp(d, p, sizeof s.words))) return 0;
            if (s.height) {
                /* The chain supplies real rows at internal seams. Only
                 * the top and bottom image edges can use padding. */
                if ((!load && !store) || c.max_pool || c.kernel < c.stride ||
                    top > c.pads.top || bottom > c.pads.bottom) return 0;
                c.pads.top = top;
                c.pads.bottom = bottom;
                c.height = s.height;
            }
            /* Independent pixels can form 64-lane rows. Interleave two
             * 32-wide or four 16-wide rows for shorter planes. */
            u32 area = c.width * c.height;
            if (!input && !output && !projection && !(held && s.dst_pitch) &&
                c.kernel == 1 && c.stride == 1 && groups == 1 && !c.max_pool &&
                (load || (uint64_t)area*c.inputs <= p[14] - p[13]) && (area <= 64 || !(area % 16))) {
                u32 width = area <= 64 ? area : area % 32 ? 16 : area % 64 ? 32 : 64;
                if (area / width < 8192) {
                    c.width = width;
                    c.height = area / width;
                }
            }
            /* Reshaping a pointwise plane may change its kernel group
             * and thus the interleaving of its coefficient stream. */
            if (!s.encoded && (s.height || c.width != (p[1] >> 6 & 8191))) {
                if (!npu_conv_layout(&c, d, s.bytes, &sram)) return 0;
                if (groups == 1 && d[0] != p[0]) {
                    s.bytes = npu_conv_lower(&c, d, dst, g.capacity - off, &sram, NULL);
                    if (!s.bytes) return 0;
                }
            }
            /* Bands can share the final packed filters. On replay the
             * input already has that layout. Rebuild in the matching
             * span so even a final duplicate needs no extra space. */
            const uint8_t *packed = s.encoded ? s.coeff : dst;
            u32 pos = off;
            for (u32 j = 0; j < ci; ++j) {
                u32 prior = g.coeff_range[2*j];
                if (g.coeff_range[2*j+1] == s.bytes && !memcmp(banks + prior, packed, s.bytes)) {
                    pos = prior;
                    break;
                }
            }
            if (s.encoded) {
                if (s.bytes > g.capacity - pos ||
                    npu_conv_lower(&c, d, banks + pos, s.bytes, &sram, NULL) != s.bytes ||
                    memcmp(banks + pos, packed, s.bytes)) return 0;
            }
            if (*g.sram < sram) *g.sram = sram;
            g.coeff_range[2*ci] = pos;
            bank = pos;
            g.coeff_range[2*ci+1] = s.bytes;
            if (pos == off) off += s.bytes;
            /* A strip reads a subrange of each external plane. */
            u32 input_pitch = s.src_pitch ? s.src_pitch : area;
            if (complete && (area != full_pitch || c.inputs != planes ||
                    (zero_point != UINT32_MAX && c.input_zero != zero_point) ||
                    (c.width != full_width && (c.kernel != 1 || c.stride != 1 || c.max_pool)))) return 0;
            image_zero = c.output_zero;
            if (input_pitch != area && (load || !store || input_pitch < area || c.max_pool)) return 0;
            read = (uint64_t)(c.inputs - 1) * input_pitch + area;
            u32 width = npu_conv_width(&c), height = npu_conv_height(&c);
            if (projection) {
                if (!store || !load || width != g.input[1] || c.outputs != g.input[3] ||
                    c.max_pool) return 0;
                projected_rows = height;
            }
            /* A branch can write into alternating planes of an external
             * tensor. The gap is neither written nor marked as ready. */
            u32 plane = width * height, pitch = s.dst_pitch ? s.dst_pitch : plane;
            if (pitch < plane || (store && pitch != plane && !held)) return 0;
            if (held && pitch != plane) {
                if (c.max_pool) return 0;
                piece = plane;
            }
            if (pitch != plane) {
                d[8] = (d[8] & 65535) | pitch << 16;
                d[26] = (d[26] & 65535) | (pitch & 0xffff0000);
            }
            if (!store && (pitch | s.dst) % 64) d[19] &= ~(1u << 27);
            written = (uint64_t)(c.outputs - 1) * pitch + plane;
            /* A pitched port retains its full shape. Input strips may
             * overlap at halos. Output strips must partition every plane. */
            if (input) {
                u32 zero = sign ? (int8_t)c.input_zero : c.input_zero;
                /* Independent branches may reread the whole input into
                 * the pool. A partial read still requires an SRAM edge. */
                if (input_pitch % c.width || s.src % c.width || s.src > input_pitch - area ||
                    (!i && s.src) || (i && output)) return 0;
                if (!i) tensor(g.input, c.width, input_pitch / c.width, c.inputs, 2 + sign, 2,
                               layout.input_scale, zero, "input/output[0]");
                else if (g.input[1] != c.width || g.input[2] != input_pitch / c.width ||
                         g.input[3] != c.inputs || g.input[11] != zero) return 0;
                if (layout.rgb) {
                    /* Plan bands in pixels. A single RGB group has a byte
                     * offset and pitch, but the row stride counts pixels. */
                    if (c.inputs != 3 || input_pitch > UINT32_MAX/3) return 0;
                    d[24] = 2;
                    s.src *= 3;
                    input_pitch *= 3;
                    read = 3 * area;
                }
            }
            d[16] = (d[16] & 65535) | input_pitch << 16;
            d[26] = (d[26] & 0xffff0000) | (input_pitch >> 16);
            if (!load && (input_pitch | s.src) % 64) d[19] &= ~(1u << 26);
            if (output) {
                u32 zero = sign ? (int8_t)c.output_zero : c.output_zero;
                int flat = layout.output_rank == 2;
                if (s.dst != produced || pitch % width || produced > pitch - plane ||
                    (pitch != plane && !load) || last != (produced + plane == pitch) ||
                    (flat ? (pitch != 1) : layout.output_rank != 4)) return 0;
                if (!produced) tensor(g.output, flat ? c.outputs : width, pitch / width,
                                      flat ? 0 : c.outputs, 2 + sign, 2, layout.output_scale,
                                      zero, "uid_1_out_0");
                else if (g.output[1] != width || g.output[2] != pitch / width ||
                         g.output[3] != c.outputs || g.output[11] != zero) return 0;
                produced += plane;
            }
        } else if (pool) {
            u32 width, height, bytes = 0, sram;
            if (input || output || g.input[7] != 2u + (window.kind == NPU_MAX_POOL_I8) ||
                !npu_window_lower(window, NULL, d, NULL, &sram, &bytes, &width, &height) ||
                (!s.encoded && memcmp(d, p, sizeof s.words))) return 0;
            if (s.height) {
                if ((!load && !store) || top > (unsigned)window.edges.top ||
                    bottom > (unsigned)window.edges.bottom) return 0;
                window.height = s.height;
                window.edges.top = top;
                window.edges.bottom = bottom;
                if (!npu_window_lower(window, NULL, d, NULL, &sram, &bytes, &width, &height)) return 0;
            }
            if (sram > *g.sram) *g.sram = sram;
            u32 area = window.width * window.height, plane = width * height;
            u32 input_pitch = s.src_pitch ? s.src_pitch : area, pitch = s.dst_pitch ? s.dst_pitch : plane;
            if (complete && (area != full_pitch || window.channels != planes || window.width != full_width))
                return 0;
            if ((input_pitch != area && (load || !store || input_pitch < area)) ||
                pitch < plane || (store && pitch != plane && !held)) return 0;
            if (held && pitch != plane) piece = plane;
            d[16] = (d[16] & 65535) | input_pitch << 16;
            d[8] = (d[8] & 65535) | pitch << 16;
            d[26] = input_pitch >> 16 | (pitch & 0xffff0000);
            if (!load && (s.src | input_pitch) % 64) d[19] &= ~(1u << 26);
            if (!store && (s.dst | pitch) % 64) d[19] &= ~(1u << 27);
            read = (uint64_t)(window.channels - 1)*input_pitch + area;
            written = (uint64_t)(window.channels - 1)*pitch + plane;
        } else {
            u32 n = p[0], bytes = p[1], src = p[2], dst = p[3];
            if (input || output || !n || n > 8191 || !bytes || bytes > UINT16_MAX ||
                src < bytes || dst < bytes || bytes > NPU_LINEAR_COEFF_MAX / n) return 0;
            npu_slice_external(d, n, 1, bytes, bytes, src, dst);
            *g.sram = 512*1024; /* NT divides the entire image cache into two windows. */
            read = (uint64_t)(n-1)*src + bytes;
            written = (uint64_t)(n-1)*dst + bytes;
        }
        /* Internal edges marked by the planner bypass the external pool.
         * The producer and consumer must agree on the exact byte extent. */
        u32 read_end = 0, write_end = 0;
        if (placed) {
            /* No wrapping or row clipping. Low cache windows must end
             * before either image starts. Slices own whole cache lines. */
            u32 cache = d[12] - d[11], base = SRAM_BASE;
            if (load) {
                if (s.src % 256 || s.src >= limit || read > limit - s.src) return 0;
                read_end = s.src + ((read + 255) & ~255u);
                nbg_link_primary(d, read_end - s.src);
                if (internal && other < end && parent < other + d[33]*32) return 0;
            } else if (d[14]) base = d[14];
            if (cache) {
                d[11] = base;
                d[12] = base + cache;
            }
            if (load && s.src < base + cache) return 0;
            if (store) {
                /* A slice can begin on a cache line. All writers share
                 * the burst-aligned ring read by the joined consumer. */
                if ((parent | end) % 256 || parent < base + cache || end > limit ||
                    s.dst % 64 || s.dst < parent || s.dst >= end || written > end - s.dst ||
                    (load && s.src < end && parent < read_end)) return 0;
                write_end = end;
                d[18] |= (end - parent) / 64;
                d[19] &= 1u << 26;
                --links;
            }
            *g.sram = limit;
            pending = store ? UINT32_MAX : 0;
        } else if (load) {
            u32 used, cache = d[12] - d[11];
            if (pending != read) return 0;
            s.src = address;
            read_end = address + ((pending + 255) & ~255u);
            if (complete) {
                /* The last writer already has its own cache below the
                 * saved image. Only configure the whole consumer here. */
                if (cache > address - SRAM_BASE) return 0;
                if (cache) {
                    d[11] = SRAM_BASE;
                    d[12] = SRAM_BASE + cache;
                }
                nbg_link_primary(d, read_end - address);
                complete = 0;
            } else if (bank_offset) {
                /* All banks read the same image and store consecutive planes. */
                const u32 *prior = d - 48;
                if (d[1] != prior[1] || d[2] != prior[2] || d[3] != prior[3] ||
                    d[15] != prior[15] || d[16] != prior[16] || d[17] != prior[17] ||
                    d[22] != prior[22] || d[26] != prior[26]) return 0;
                nbg_link_primary(d, read_end - address);
            } else {
                if (!npu_conv_link(d - 48, pending, address != SRAM_BASE, limit, &used)) return 0;
                if (*g.sram < used) *g.sram = used;
                if (store) d[12] = d[11] + cache;
            }
            if (s.ring_bytes) {
                bank_ring = s.ring_bytes;
                if (written > bank_ring - bank_offset || written + 255 >= bank_ring ||
                    bank_ring + cache > 512*1024 - SRAM_BASE - (read_end - address)) return 0;
                d[11] = address == SRAM_BASE ? read_end : SRAM_BASE + bank_ring;
                d[12] = d[11] + cache;
                d[18] |= bank_ring / 64;
                d[19] = 0;
                *g.sram = 512*1024;
            } else pending = 0;
        }
        if (piece) {
            /* A filter or a reduction can write successive rows of one
             * retained image. All pieces must use the same layout. */
            u32 width = d[17] & 65535, channels = d[4] & 16383, pitch = s.dst_pitch;
            if (!load || !width || pitch % width || filled > pitch - piece ||
                (uint64_t)channels*pitch > held || held - channels*pitch >= 256) return 0;
            if (filled && (full_pitch != pitch || full_width != width || planes != channels ||
                           zero_point != image_zero || writer != bank)) return 0;
            full_pitch = pitch;
            full_width = width;
            planes = channels;
            zero_point = image_zero;
            writer = bank;
            s.dst = limit + filled;
            write_end = *g.sram = 512 * 1024;
            d[18] |= held / 64;
            d[19] = 0;
            filled += piece;
            if (filled == full_pitch) {
                pending = full_pitch * (d[4] & 16383);
                address = limit;
                complete = 1;
                held = filled = 0;
                --links;
            } else {
                if (!layout.pieces) return 0;
                --layout.pieces;
            }
        } else if (store && !placed) {
            if (written > limit - SRAM_BASE) return 0;
            u32 size = s.ring_bytes ? s.ring_bytes : (written + 255) & ~255u;
            u32 base = load && s.src == SRAM_BASE ? limit - size : SRAM_BASE;
            s.dst = base + bank_offset;
            write_end = base + size;
            bank_offset += written;
            if (bank_offset + 255 >= size) {
                pending = bank_offset;
                address = base;
                bank_offset = 0;
            } else if (bank_offset % 256) return 0;
            --links;
        }
        uint64_t x = s.src + read, y = s.dst + written;
        if (x > UINT32_MAX - 1024 || y > UINT32_MAX - 1024 ||
            (!input && !output && !load && !store && s.src < y && s.dst < x)) return 0;
        if (!input && !load && x > peak) peak = x;
        if (!output && !store && y > peak) peak = y;
        u32 count = 3 + !!s.bytes + load + store + add + 2*internal;
        if (count > l.patches - first) return 0;
        pass(&g, i, add || internal ? "TensorAdd" : s.bytes ? "Convolution" : pool ? "Max Pooling" : "TensorCopy",
             i+1, s.bytes ? 2 : 1, s.bytes || add || internal || pool ? 2 : 8, first, count);
        const u32 patches[][7] = {{0,20,0,0,0,1},
            {1,24,input ? 1 : load ? 8 : 3,input ? 0 : UINT32_MAX,secondary ? s.dst : s.src},
            {1,28,store ? 8 : output ? 2 : 3,output ? 0 : UINT32_MAX,s.dst},
            {1,secondary ? 140 : 84,8,UINT32_MAX,read_end,1},{1,76,8,UINT32_MAX,write_end,1},{1,20,5,ci,0,1}};
        u32 *patch = g.patch + first*7;
        memcpy(patch, patches, 3 * sizeof patches[0]);
        if (load) memcpy(patch + 21, patches[3], sizeof patches[3]);
        if (store) memcpy(patch + (3+load)*7, patches[4], sizeof patches[4]);
        if (s.bytes) memcpy(patch + (count-1)*7, patches[5], sizeof patches[5]);
        if (internal) {
            memcpy(patch + 5*7, (u32[7]){1,136,8,UINT32_MAX,other}, 28);
            memcpy(patch + 6*7, (u32[7]){1,140,8,UINT32_MAX,other + d[33]*32,1}, 28);
        }
        if (add) memcpy(patch + (count-1)*7, (u32[7]){1,136,secondary ? 8 : 1,
                           secondary ? UINT32_MAX : 0,secondary ? s.src : s.dst}, 28);
        first += count;
        ci += !!s.bytes;
    }
    if (layout.rgb) {
        /* Port dimensions are fastest first, so (W,H,C) becomes (C,W,H). */
        g.input[3] = g.input[2];
        g.input[2] = g.input[1];
        g.input[1] = 3;
    }
    *g.pool = peak ? peak + 1024 : 0; /* Same external access tail as the subsampler. */
    return ci == kernels && !links && !pending && !held && !layout.pieces ? finish(&g, off, resident ? RESIDENT : VISION, NULL, 0) : 0;
}
