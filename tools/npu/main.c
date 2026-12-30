#include "encoding.h"
#include "gather.h"
#include "sh_eval.h"
#include "legacy.h"
#include "softmax.h"
#include "sp.h"
#include "nbg_assembly.h"
#include "nbg_checksum.h"
#include "nbg_crc.h"
#include "npu-graph-index.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int exact(FILE *f, void *data, size_t bytes)
{
    return (!bytes || fread(data, 1, bytes, f) == bytes) && fgetc(f) == EOF && !ferror(f);
}

static int write_all(const void *data, size_t bytes)
{
    return fwrite(data, 1, bytes, stdout) == bytes && !fflush(stdout);
}

static unsigned number(const char *s)
{
    if (!*s || strspn(s, "0123456789") != strlen(s)) return UINT32_MAX;
    unsigned long v = strtoul(s, NULL, 10);
    return v < UINT32_MAX ? (unsigned)v : UINT32_MAX;
}

static unsigned wire_format(const char *type)
{
    static const char *const types[] = {"f32","f16","u8","i8","u16","i16","char","bf16",
                                        "i32","u32","i64","u64","f64",[16]="bool"};
    for (unsigned i = 0; i < sizeof types / sizeof *types; ++i)
        if (types[i] && !strcmp(type, types[i])) return i;
    return UINT32_MAX;
}

static float scale(const char *s)
{
    char *end;
    float value = strtof(s, &end);
    return *end ? 0 : value;
}

static unsigned zero_point(const char *s, int i8)
{
    if (!i8) return number(s);
    int negative = *s == '-';
    unsigned v = number(s + negative);
    if (v > (negative ? 128u : 127u)) return UINT32_MAX;
    return (uint8_t)(negative ? -v : v);
}

static struct npu_affine affine(char **a, int sign)
{
    unsigned z = zero_point(a[1], sign);
    if (z > 255) return (struct npu_affine){0};
    return (struct npu_affine){scale(a[0]), sign ? (int8_t)z : (int)z};
}

static struct npu_workspace scratch;

static size_t convolution(struct npu_buffer *out, char **a, int branches, int i8)
{
    struct npu_buffer b = {scratch.decoded.canonical, sizeof scratch.decoded.canonical};
    int chain = !strcmp(a[0], "subsample2");
    int resident = !strncmp(a[0], "conv-requant-", 13);
    int accumulator = resident || !strcmp(a[0], "conv-acc");
    int flat = !strcmp(a[0], i8 ? "classifier-i8" : "classifier");
    unsigned pool = 0;
    unsigned shape[4] = {number(a[1]), number(a[2]), number(a[3]), 1};
    int stride = i8 ? 8 : 10;
    struct npu_conv c[2];
    unsigned k = flat ? 1 : 3, step = 1, groups = 1;
    struct npu_conv_pads pads = {0};
    if (branches == 1 && a[stride + 1]) {
        k = number(a[stride + 1]);
        const char *arg = a[stride + 2];
        unsigned pad = number(arg);
        pads = (struct npu_conv_pads){pad, pad, pad, pad};
        char extra;
        if (pad == UINT32_MAX && sscanf(arg, "%1u,%1u,%1u,%1u%c", &pads.top, &pads.left,
                                        &pads.bottom, &pads.right, &extra) != 4) return 0;
        step = number(a[stride + 3]);
        if (!resident && a[stride + 4]) {
            groups = number(a[stride + 4]);
            if (a[stride + 5]) {
                if (!strcmp(a[stride + 5], "maxpool")) pool = 1;
                else if (!strcmp(a[stride + 5], "maxpool3")) pool = 3;
                else return 0;
            }
        }
        if (!groups || !k || k > 7 || !step) return 0;
    }
    for (int i = 0; i < branches; ++i, a += stride) {
        struct npu_conv_bank *bank = scratch.decoded.conv + i;
        unsigned inputs = number(a[3]), outputs = number(a[4]);
        if (flat) {
            if (!shape[0] || !shape[1] || inputs > 16383 / shape[0] / shape[1]) return 0;
            inputs *= shape[0] * shape[1];
        }
        unsigned x = zero_point(a[6], i8), w = i8 ? 0 : number(a[8]), y = zero_point(a[stride], i8);
        if (!inputs || inputs >= 16384 || !outputs || (x | w | y) > 255 ||
            (groups > 1 && (inputs != groups || outputs != groups))) return 0;
        c[i] = (struct npu_conv){number(a[1]), number(a[2]), inputs, outputs,
                                 scale(a[5]), i8 ? 0 : scale(a[7]), scale(a[stride - 1]),
                                 x, w, y, bank->weights, bank->bias, i8 ? bank->scales : NULL, k, pads, step, groups, pool,
                                 accumulator};
        if (flat) c->width = c->height = 1;
        uint64_t count = (uint64_t)(inputs/groups) * outputs * k * k;
        if (resident) {
            unsigned channels = number(a[14]), windows = a[17] ? number(a[17]) : 1;
            int sign = !strcmp(a[0], "conv-requant-i8");
            if (!channels || channels > outputs || outputs > NPU_CONV_OUTPUTS ||
                count > NPU_CONV_WEIGHTS || fread(bank->weights, 1, count, stdin) != count ||
                fread(bank->bias, 4, outputs, stdin) != outputs) return 0;
            void *table = scratch.decoded.conv[1].weights;
            if (!exact(stdin, table, 16 * channels)) return 0;
            return npu_conv_requant(b, c, channels, windows, sign, affine(a + 15, sign), table, NULL, NULL);
        }
        if (count > NPU_CONV_WEIGHTS || outputs > NPU_CONV_OUTPUTS) {
            /* The graph has 32-bit byte offsets. Each tap needs at least
             * three bits plus a bias and optional scale per output. */
            uint64_t params = (i8 ? 8ull : 4ull) * outputs;
            if (branches != 1 || count + params > SIZE_MAX || 3*count + 8*params > 8ull*UINT32_MAX) return 0;
            unsigned block = npu_conv_block(c);
            if (!block && (count > NPU_CONV_SINGLE || outputs > NPU_CONV_OUTPUTS)) return 0;
            int32_t *bias = malloc(count + params);
            if (!bias) return 0;
            uint8_t *weights = (uint8_t *)bias + params;
            c->weights = weights;
            c->bias = bias;
            if (i8) c->channel_scale = (float *)(bias + outputs);
            size_t size = 0;
            if (fread(weights, 1, count, stdin) == count && exact(stdin, bias, params)) {
                /* Allow 13 bits per tap, up to eight pad taps per kernel
                 * and 2 KiB each for fixed records and each bank's aligned
                 * streams, descriptor, patches and commands. */
                unsigned banks = block ? 1 + (outputs-1)/block : 1;
                uint64_t bound = 2048 + 2048ull*banks + params + 2*(count + 8ull*outputs);
                if (bound > out->bytes) {
                    out->bytes = bound < UINT32_MAX ? bound : UINT32_MAX;
                    out->words = malloc(out->bytes);
                }
                if (out->words) size = npu_encode_conv(*out, c, flat ? shape : NULL);
            }
            free(bias);
            return size;
        }
        if (fread(bank->weights, 1, count, stdin) != count ||
            fread(bank->bias, sizeof *bank->bias, outputs, stdin) != outputs ||
            (i8 && fread(bank->scales, sizeof *bank->scales, outputs, stdin) != outputs)) return 0;
    }
    if (fgetc(stdin) != EOF || ferror(stdin)) return 0;
    if (chain) return npu_subsample2(b, c);
    return branches == 1 ? npu_encode_conv(b, c, flat ? shape : NULL) : npu_dual(b, c);
}

/* A signed fixed-point position is metadata, independent of tensor dimensions. */
static int position(const char *s, int *out)
{
    char *end;
    int64_t value = strtoll(s, &end, 10);
    if (end == s || *end || value < INT32_MIN || value > INT32_MAX) return 0;
    *out = (int)value;
    return 1;
}

static int fraction(const char *s)
{
    int negative = *s == '-';
    unsigned v = number(s + negative);
    if (v > 126) return INT32_MAX;
    return negative ? -(int)v : (int)v;
}

struct plan { const uint8_t *data; size_t bytes; };

static int read_vision(void *context, struct npu_vision_step *s)
{
    struct plan *p = context;
    uint32_t h[7];
    if (p->bytes < sizeof h) return 0;
    memcpy(h, p->data, sizeof h);
    p->data += sizeof h;
    p->bytes -= sizeof h;
    s->src = h[0];
    s->dst = h[1];
    if (h[2] == UINT32_MAX) { /* Only a plane copy has no descriptor. */
        memcpy(s->words, h + 3, 16);
        return 1;
    }
    s->bytes = h[2];
    s->src_pitch = h[3];
    s->dst_pitch = h[4];
    s->height = h[5];
    s->halo = h[6] & 127;
    if (h[6] >> 7 > (512-96)*4) return 0;
    s->ring_bytes = (h[6] >> 7) * 256;
    if (p->bytes < sizeof s->words || s->bytes > p->bytes - sizeof s->words) return 0;
    memcpy(s->words, p->data, sizeof s->words);
    s->coeff = p->data + sizeof s->words;
    p->data = s->coeff + s->bytes;
    p->bytes -= sizeof s->words + s->bytes;
    return 1;
}

static size_t compile_vision(struct npu_buffer *out)
{
    struct npu_vision_layout layout;
    if (fread(&layout, sizeof layout, 1, stdin) != 1) return 0;
    /* Size allocations from received bytes, never a claimed bank size. */
    uint8_t *data = NULL;
    size_t used = 0, size = 0;
    while (!feof(stdin)) {
        if (used == UINT32_MAX) goto done;
        size_t cap = !used ? 65536 : used <= UINT32_MAX/2 ? 2*used : UINT32_MAX;
        void *next = realloc(data, cap);
        if (!next) goto done;
        data = next;
        used += fread(data + used, 1, cap - used, stdin);
        if (ferror(stdin)) goto done;
    }
    /* The directory and fixed records fit in 2 KiB. Each 28-byte
     * step adds at most 516 bytes of records including six patches.
     * Reshaping a pointwise bank can change the final symbol of each
     * of eight streams. Allow one more 64-byte line per stream. */
    if (!layout.kernels || layout.kernels > layout.steps || layout.links >= layout.steps ||
        28ull * layout.steps + 192ull * layout.kernels > used) goto done;
    uint64_t bound = 2048 + (uint64_t)used + 1024ull * layout.steps;
    out->bytes = bound < UINT32_MAX ? bound : UINT32_MAX;
    out->words = malloc(out->bytes);
    struct plan plan = {data, used};
    if (out->words) size = npu_vision(*out, &scratch.decoded, layout, read_vision, &plan);
    if (plan.bytes) size = 0;
done:
    free(data);
    return size;
}

/* Embedded tables and the program share the canonical output. */
static void *read_weights(struct npu_buffer *out, size_t bytes)
{
    void *data = malloc(bytes);
    if (!data) return NULL;
    if (exact(stdin, data, bytes)) {
        if (bytes + NPU_SMALL_BYTES > out->bytes) {
            out->bytes = bytes + NPU_SMALL_BYTES;
            out->words = malloc(out->bytes);
        }
        if (out->words) return data;
    }
    free(data);
    return NULL;
}

static size_t compile(struct npu_buffer *out, int n, char **a)
{
    struct npu_buffer b = *out;
    int reference = n > 1 && !strcmp(a[0], "--reference-layout");
    if (reference) { ++a; --n; }
    int attention = !strcmp(a[0], "attention") || !strcmp(a[0], "attention-rounded");
    if (attention || !strcmp(a[0], "subsample") || !strcmp(a[0], "temporal") || !strcmp(a[0], "context") ||
        !strcmp(a[0], "entry") || !strcmp(a[0], "feedforward")) {
        enum npu_encoder_layout layout = reference ? NPU_ENCODER_REFERENCE : NPU_ENCODER_NATIVE;
        int v[21];
        if (n > 22) return 0;
        for (int i = 1; i < n; ++i) v[i-1] = fraction(a[i]);
        if (attention) return npu_encoder_block(b, layout, a[0], v, n-1, NULL, 0, NULL);
        void *data = malloc(NPU_ENCODER_INPUT_BYTES);
        if (!data) return 0;
        size_t bytes = fread(data, 1, NPU_ENCODER_INPUT_BYTES, stdin);
        size_t result = fgetc(stdin) == EOF && !ferror(stdin) ?
            npu_encoder_block(b, layout, a[0], v, n-1, data, bytes, NULL) : 0;
        free(data);
        return result;
    }
    if (reference) return 0;
    if ((n == 4 || n == 5) && !strcmp(a[0], "glu"))
        return npu_glu(b, number(a[1]), number(a[2]), n == 5 ? number(a[3]) : 13, number(a[n-1]));
    int signed_out = !strcmp(a[0], "requant-i8");
    if ((n == 6 || n == 7) && (signed_out || !strcmp(a[0], "requant-u8"))) {
        unsigned w = number(a[1]), h = number(a[2]), c = number(a[3]);
        unsigned windows = n == 7 ? number(a[6]) : 1;
        if (!c || c > UINT16_MAX || !windows || windows == UINT32_MAX) return 0;
        void *table = read_weights(out, (size_t)c * 16);
        size_t size = table ? npu_requant_bytes(*out, w, h, c, windows, signed_out, affine(a + 4, signed_out), table) : 0;
        free(table);
        return size;
    }
    int rebase = !strcmp(a[n-1], "out-u8");
    int dw5 = n == 13 + rebase && !strcmp(a[0], "depthwise5-i8");
    int spatial = dw5 || (n == 13 + rebase && !strcmp(a[0], "depthwise-i8"));
    if (spatial || (n == 10 + rebase && !strcmp(a[0], "dot-i8")) ||
        (n == 10 && !strcmp(a[0], "dot-u8"))) {
        int sign = spatial || a[0][4] == 'i';
        int out_sign = sign && !rebase;
        unsigned k = spatial ? (dw5 ? 40 : 12) : number(a[3]);
        unsigned channels = number(a[spatial ? 3 : 4]), pitch = dot_pitch(k);
        if (!pitch || !channels || channels > UINT16_MAX) return 0;
        size_t bytes = pitch * channels;
        void *table = malloc(bytes);
        size_t size = 0;
        if (table && exact(stdin, table, bytes)) {
            /* For signed filters the weight zero point is always zero.
             * Use its word to prepare rounding once per filter. */
            if (sign) {
                for (unsigned i = 0; i < channels; ++i) {
                    int32_t *p = (int32_t *)((uint8_t *)table + (size_t)(i+1)*pitch - 16);
                    if (p[3] || p[1] < -31 || p[1] > 30) { free(table); return 0; }
                    int right = -p[1];
                    p[1] = p[2];
                    p[2] = right;
                    p[3] = right > 0 ? 1u << (right-1) : 0;
                }
            }
            if (bytes + NPU_SMALL_BYTES > out->bytes) {
                out->bytes = bytes + NPU_SMALL_BYTES;
                out->words = malloc(out->bytes);
            }
            if (spatial && out->words) {
                struct npu_dw_i8 s = {number(a[1]), number(a[2]), channels, number(a[4]), number(a[5]),
                                    number(a[6]), number(a[7]), number(a[8]), rebase};
                size = npu_dw_i8(*out, s, affine(a+9, 1), affine(a+11, out_sign), table, dw5 ? 5 : 3);
            } else if (out->words)
                size = npu_dot_bytes(*out, number(a[1]), number(a[2]), k, channels, number(a[5]),
                                     sign, out_sign, affine(a+6, sign), affine(a+8, out_sign), table);
        }
        free(table);
        return size;
    }
    int scatter = !strcmp(a[0], "scatter-elements") || !strcmp(a[0], "scatter-nd");
    int cells = !strcmp(a[0], "gather-elements") || !strcmp(a[0], "scatter-elements");
    if (n >= 7+scatter && n <= 17+scatter && (scatter || cells || !strcmp(a[0], "gather-nd"))) {
        const char *mode = scatter ? a[--n] : NULL;
        unsigned rank = number(a[4]);
        if (!rank || rank > 6 || 5 + rank >= (unsigned)n) return 0;
        unsigned ir = n - 5 - rank;
        if (ir > 6) return 0;
        uint32_t sizes[6], shape[6];
        for (unsigned i = 0; i < rank; ++i) sizes[i] = number(a[4+rank-i]);
        for (unsigned i = 0; i < ir; ++i) shape[i] = number(a[n-1-i]);
        if (scatter) {
            unsigned axis = number(a[3]);
            if (cells ? axis >= rank : axis != 0) return 0;
            const char *modes[] = {"none","add","mul","min","max"};
            for (unsigned m = 0; m <= SCATTER_MAX; ++m)
                if (!strcmp(mode, modes[m]))
                    return npu_scatter(b, (struct npu_scatter){cells ? rank-1-axis : rank, m, wire_format(a[1]),
                                       wire_format(a[2]), rank, ir, sizes, shape, 0, 0, 0});
            return 0;
        }
        struct gather_layout layout;
        return npu_encode_index(b, cells, number(a[3]), rank, sizes, ir, shape,
                                wire_format(a[1]), wire_format(a[2]), &layout);
    }
    int gather = n == 4 && !strcmp(a[0], "gather");
    enum gather_indices format = !strcmp(a[0], "gather-i32") ? GATHER_I32 :
                                 !strcmp(a[0], "gather-i64") ? GATHER_I64 : GATHER_CONSTANT;
    if (gather || (n >= 4 && n <= 11 && (format || !strcmp(a[0], "gather-axis")))) {
        unsigned type = gather ? UINT32_MAX : wire_format(a[1]);
        if (type == UINT32_MAX) type = EX_F16;
        else { ++a; --n; }
        unsigned axis = gather ? 0 : number(a[1]), rank = gather ? 2 : number(a[2]);
        unsigned first = gather ? 1 : 3;
        if (rank > 6 || axis >= rank || first + rank > (unsigned)n) return 0;
        unsigned index_rank = n - first - rank;
        if (index_rank > 7 - rank) return 0;
        uint32_t sizes[6], shape[6], count = 1;
        for (unsigned i = 0; i < rank; ++i) sizes[i] = number(a[first+rank-1-i]);
        unsigned limit = (UINT32_MAX - (format ? 0 : NPU_SMALL_BYTES)) / (format == GATHER_I64 ? 8 : 4);
        for (unsigned i = 0; i < index_rank; ++i) {
            shape[i] = number(a[n-1-i]);
            if (!shape[i] || shape[i] > limit / count) return 0;
            count *= shape[i];
        }
        int32_t *indices = format ? NULL : read_weights(out, count * sizeof(int32_t));
        size_t len = format || indices ?
            npu_encode_gather(*out, rank, sizes, rank-1-axis, index_rank, shape, count, type, format, indices) : 0;
        free(indices);
        return len;
    }
    if (n == 2 && !strcmp(a[0], "compact")) return npu_compact(b, number(a[1]));
    int cumprod = !strcmp(a[0], "cumprod");
    if (n >= 6 && n <= 11 && (cumprod || !strcmp(a[0], "cumsum") || !strcmp(a[0], "topk"))) {
        uint32_t sizes[6];
        unsigned rank = n-5, axis = number(a[2]);
        if (axis >= rank) return 0;
        for (unsigned i = 0; i < rank; ++i) sizes[i] = number(a[n-1-i]);
        if (!strcmp(a[0], "topk"))
            return npu_topk(b, wire_format(a[1]), rank, sizes, rank-1-axis, number(a[3]), number(a[4]));
        return npu_scan(b, wire_format(a[1]), rank, sizes, rank-1-axis, number(a[3]), number(a[4]), cumprod);
    }
    if (n >= 5 && !strcmp(a[0], "expand")) {
        unsigned rank = number(a[2]);
        if (!rank || rank > 6 || n < 3+2*(int)rank || n > 9+(int)rank) return 0;
        uint32_t shape[6], result[6];
        for (unsigned i = 0; i < rank; ++i) shape[i] = number(a[2+rank-i]);
        for (int i = 0; i < n-3-(int)rank; ++i) result[i] = number(a[n-1-i]);
        return npu_expand(b, rank, shape, n-3-rank, result, wire_format(a[1]));
    }
    if (n >= 8 && n <= 13 && !strcmp(a[0], "lookup")) {
        int xs = !strcmp(a[1], "i8"), ys = !strcmp(a[4], "i8");
        uint8_t codes[256];
        uint32_t shape[6];
        if ((!xs && strcmp(a[1], "u8")) || (!ys && strcmp(a[4], "u8")) ||
            !exact(stdin, codes, sizeof codes)) return 0;
        for (int i = 0; i < n-7; ++i) shape[i] = number(a[n-1-i]);
        return npu_lookup_bytes(b, n-7, shape, affine(a+2, xs), xs, affine(a+5, ys), ys, codes);
    }
    if (n >= 4 && n <= 9 && (!strcmp(a[0], "sigmoid-u8") || !strcmp(a[0], "sigmoid-i8"))) {
        int sign = !strcmp(a[0], "sigmoid-i8");
        uint32_t shape[6];
        for (int i = 0; i < n-3; ++i) shape[i] = number(a[n-1-i]);
        return npu_sigmoid_bytes(b, n-3, shape, affine(a+1, sign), sign);
    }
    int bitcast = !strcmp(a[0], "bitcast");
    int cast = bitcast || !strcmp(a[0], "cast"), constant = !strcmp(a[0], "constant");
    if ((cast && n >= 4) || (constant && n >= 3) || (n >= 7 && !strcmp(a[0], "slice"))) {
        unsigned format = wire_format(a[1]), dst = cast ? wire_format(a[2]) : format;
        int first = constant ? 2 : cast ? 3 : 6;
        struct npu_affine q, *quant = NULL;
        if (n >= first+4 && !strcmp(a[n-3], "affine")) {
            q = affine(a+n-2, format == EX_I8 || dst == EX_I8);
            quant = &q;
            n -= 3;
        }
        unsigned rank = n-first;
        if (rank > 6) return 0;
        uint32_t shape[6];
        for (unsigned i = 0; i < rank; ++i) shape[i] = number(a[n-1-i]);
        if (constant) {
            size_t bytes = nbg_format_bits(format)/8;
            if (!bytes) return 0;
            for (unsigned i = 0; i < rank; ++i) {
                if (!shape[i] || shape[i] > (UINT32_MAX-NPU_SMALL_BYTES)/bytes) return 0;
                bytes *= shape[i];
            }
            void *data = read_weights(out, bytes);
            size_t size = npu_constant(*out, rank, shape, format, quant, (struct nbg_span){data,bytes});
            free(data);
            return size;
        }
        if (bitcast) return quant ? 0 : npu_bitcast(b, rank, shape, format, dst);
        if (cast) return npu_cast(b, rank, shape, format, dst, quant);
        unsigned axis = number(a[2]);
        int step;
        if (axis >= rank || !position(a[5], &step)) return 0;
        return npu_slice_axis(b, rank, shape, rank-1-axis, number(a[3]), number(a[4]), step,
                              format, quant);
    }
    int typed = !strcmp(a[0], "transpose");
    if ((typed && n >= 6) || (n >= 7 && (!strcmp(a[0], "transpose-u8") || !strcmp(a[0], "transpose-i8")))) {
        int sign = !strcmp(a[0], "transpose-i8");
        unsigned format = 2+sign, planes = 1, cell = 1;
        struct npu_affine q;
        if (typed) {
            format = wire_format(a[1]);
            if (format == UINT32_MAX) return 0;
        } else q = affine(a+1, sign);
        int prefix = typed ? 2 : 3;
        a += prefix;
        n -= prefix;
        if (n >= 7 && !strcmp(a[n-3], "blocks")) {
            planes = number(a[n-2]);
            cell = number(a[n-1]);
            n -= 3;
        }
        unsigned rank = number(a[1]);
        if (!rank || rank > 6 || n <= 2+(int)rank || n > 8+(int)rank) return 0;
        uint32_t shape[6], output[6];
        for (unsigned i = 0; i < rank; ++i) shape[i] = number(a[1+rank-i]);
        for (int i = 0; i < n-2-(int)rank; ++i) output[i] = number(a[n-1-i]);
        return npu_transpose(b, rank, shape, planes, number(a[0]), cell,
                             n-2-rank, output, format, typed ? NULL : &q);
    }
    if (n >= 8 && (!strcmp(a[0], "join-u8") || !strcmp(a[0], "join-i8"))) {
        int sign = !strcmp(a[0], "join-i8");
        unsigned axis = number(a[3]), rank = number(a[4]);
        if (rank > 6 || axis >= rank || (n-5) % (rank+2)) return 0;
        unsigned count = (n-5) / (rank+2);
        if (count > NPU_CONCAT_INPUTS) return 0;
        uint32_t shapes[6*NPU_CONCAT_INPUTS];
        struct npu_affine q[NPU_CONCAT_INPUTS+1];
        q[count] = affine(a+1, sign);
        for (unsigned i = 0; i < count; ++i) {
            char **p = a+5+i*(rank+2);
            q[i] = affine(p, sign);
            for (unsigned j = 0; j < rank; ++j)
                shapes[i*rank+j] = number(p[1+rank-j]);
        }
        return npu_concat_affine(b, rank, rank-1-axis, count, shapes, q, sign);
    }
    if ((n == 15 || n == 17) && (!strcmp(a[0], "windows-u8") || !strcmp(a[0], "windows-i8"))) {
        int sign = !strcmp(a[0], "windows-i8");
        uint32_t size[] = {number(a[1]), number(a[2]), number(a[3])};
        struct npu_sampling s = {number(a[6]),number(a[7]),number(a[8]),number(a[9]),
                                 n == 17 ? number(a[15]) : 1, n == 17 ? number(a[16]) : 1,0,0};
        if (!position(a[10], &s.left) || !position(a[11], &s.top)) return 0;
        return npu_windows_bytes(b, size, number(a[4]), number(a[5]), s, affine(a+12, sign),
                                 sign, zero_point(a[14], sign));
    }
    if (n == 8 && (!strcmp(a[0], "slice-u8") || !strcmp(a[0], "slice-i8"))) {
        int sign = !strcmp(a[0], "slice-i8");
        uint32_t size[] = {number(a[1]), number(a[2]), number(a[3])};
        return npu_slice_channels(b, size, number(a[4]), number(a[5]), affine(a+6, sign), sign);
    }
    if (n == 9 && (!strcmp(a[0], "channels-u8") || !strcmp(a[0], "channels-i8"))) {
        int sign = !strcmp(a[0], "channels-i8");
        uint32_t size[] = {number(a[1]), number(a[2]), number(a[3])};
        return npu_pad_channels(b, size, number(a[4]), number(a[5]), affine(a+6, sign), sign,
                                zero_point(a[8], sign));
    }
    int concat_i8 = !strcmp(a[0], "concat-i8"), concat_u8 = !strcmp(a[0], "concat-u8");
    int concat_q = !strcmp(a[0], "concat-q"), concat_typed = !strcmp(a[0], "concat");
    if (concat_typed && n == 5 && number(a[1]) != UINT32_MAX)
        return npu_concat(b, number(a[1]), number(a[2]), number(a[3]), number(a[4]));
    int embedded = !strcmp(a[0], "concat-data");
    if (embedded || concat_i8 || concat_u8 || concat_q || concat_typed || !strcmp(a[0], "concat-axis")) {
        int first = embedded ? 8 : concat_i8 || concat_u8 ? 5 : concat_q || concat_typed ? 4 : 3;
        if (n <= first) return 0;
        unsigned axis = number(a[first-2]), rank = number(a[first-1]);
        if (rank > 6 || axis >= rank || (n - first) % rank) return 0;
        unsigned count = (n - first) / rank;
        if (count > NPU_CONCAT_INPUTS) return 0;
        uint32_t shapes[6 * NPU_CONCAT_INPUTS];
        for (unsigned i = 0; i < count; ++i)
            for (unsigned j = 0; j < rank; ++j)
                shapes[i*rank+j] = number(a[first + (i+1)*rank - 1 - j]);
        if (embedded) {
            unsigned format = wire_format(a[1]), mask = number(a[4]), bytes = number(a[5]);
            struct npu_affine q = affine(a+2, format == 3);
            if (!bytes || bytes == UINT32_MAX) return 0;
            void *data = read_weights(out, bytes);
            size_t size = npu_concat_data(*out, rank, rank-1-axis, count, shapes, format,
                                          format == 2 || format == 3 ? &q : NULL, mask,
                                          (struct nbg_span){data,bytes});
            free(data);
            return size;
        }
        if (concat_typed)
            return npu_concat_typed(b, rank, rank-1-axis, count, shapes, wire_format(a[1]));
        if (concat_q) {
            int pos;
            if (!position(a[1], &pos)) return 0;
            return npu_concat_q(b, rank, rank-1-axis, count, shapes, pos);
        }
        if (concat_i8) {
            unsigned z = zero_point(a[2], 1);
            if (z > 255) return 0;
            return npu_concat_i8(b, rank, rank-1-axis, count, shapes, scale(a[1]), (int8_t)z);
        }
        if (concat_u8)
            return npu_concat_u8(b, rank, rank-1-axis, count, shapes, scale(a[1]), number(a[2]));
        return npu_concat_axis(b, rank, rank-1-axis, count, shapes);
    }
    if (n == 18 && !strcmp(a[0], "spatial-f32")) {
        const char *modes[] = {"conv","filter","filter-bias","max","avg","avg-pad"};
        unsigned mode = 0;
        while (mode <= SP_AVG_PAD && strcmp(a[1], modes[mode])) ++mode;
        struct npu_spatial s = {number(a[2]),number(a[3]),number(a[4]),number(a[5]),number(a[6]),
                                number(a[7]),number(a[8]),number(a[9]),number(a[10]),number(a[11]),
                                number(a[12]),number(a[13]),number(a[14]),number(a[15]),number(a[16]),
                                number(a[17]),mode};
        if (mode != SP_FILTER && mode != SP_FILTER_BIAS) return npu_spatial(b, s, NULL, 0);
        if (!s.group || !s.m || s.m > UINT16_MAX || s.c > UINT16_MAX ||
            s.kh > UINT16_MAX || s.kw > UINT16_MAX) return 0;
        uint64_t terms = (uint64_t)s.kh*s.kw*(s.c/s.group) + (mode == SP_FILTER_BIAS);
        if (!terms || terms > (UINT32_MAX-NPU_SMALL_BYTES)/4/s.m) return 0;
        size_t bytes = terms*4*s.m;
        void *data = read_weights(out, bytes);
        size_t result = data ? npu_spatial(*out, s, data, bytes) : 0;
        free(data);
        return result;
    }
    int bias = !strcmp(a[0], "linear-bias-f32");
    unsigned product_format = bias ? EX_F32 :
        (!strncmp(a[0], "matmul-", 7) || !strncmp(a[0], "linear-", 7)) ? wire_format(a[0]+7) : UINT32_MAX;
    if (n >= 6 && n <= 14 && (product_format == EX_F32 || product_format == EX_I32 || product_format == EX_U32)) {
        uint32_t x[6], z[6];
        int split = 1;
        while (split < n && strcmp(a[split], "x")) ++split;
        int na = split - 1, nb = n - split - 1;
        if (na < 2 || na > 6 || nb < 2 || nb > 6) return 0;
        for (int i = 0; i < na; ++i) x[i] = number(a[split-i-1]);
        size_t bytes = 4;
        for (int i = 0; i < nb; ++i) {
            z[i] = number(a[n-1-i]);
            if (!z[i] || z[i] > (UINT32_MAX - NPU_SMALL_BYTES) / bytes) return 0;
            bytes *= z[i];
        }
        if (a[0][0] == 'm') return npu_product(b, na, x, nb, z, NULL, product_format, 0);
        if (bias) {
            if (4*z[0] > UINT32_MAX - NPU_SMALL_BYTES - bytes) return 0;
            bytes += 4*z[0];
        }
        void *data = read_weights(out, bytes);
        size_t result = data ? npu_product(*out, na, x, nb, z, data, product_format, bias) : 0;
        free(data);
        return result;
    }

    int matmul_relu = !strcmp(a[0], "matmul-relu");
    if (n >= 7 && n <= 17 && (matmul_relu || !strcmp(a[0], "matmul"))) {
        uint32_t x[6], z[6];
        int split = 1, end = n - 3;
        while (split < end && strcmp(a[split], "x")) ++split;
        int na = split - 1, nb = end - split - 1;
        if (split == end) {
            /* Compact form with matching batch axes and a shared K. */
            na = nb = n - 5;
            if (na > 6) return 0;
            x[0] = z[1] = number(a[end-2]);
            x[1] = number(a[end-3]);
            z[0] = number(a[end-1]);
            for (int i = 2; i < na; ++i) x[i] = z[i] = number(a[end-i-2]);
        } else {
            if (na < 2 || nb < 2 || na > 6 || nb > 6) return 0;
            for (int i = 0; i < na; ++i) x[i] = number(a[split-i-1]);
            for (int i = 0; i < nb; ++i) z[i] = number(a[end-i-1]);
        }
        int left, right, result;
        if (!position(a[end], &left) || !position(a[end+1], &right) || !position(a[end+2], &result)) return 0;
        return npu_matmul(b, na, x, nb, z, left, right, result, matmul_relu);
    }
    if (n == 6 && (!strcmp(a[0], "linear") || !strcmp(a[0], "linear-q"))) {
        /* Decode and verify one bank at a time. Only this host importer
         * stores all raw weights. The emulator rebuilds the entire graph. */
        b.bytes = sizeof scratch.decoded.canonical;
        unsigned k = number(a[2]), n = number(a[3]);
        if (!k || k > NPU_LINEAR_FEATURES || !n || n > NPU_LINEAR_FEATURES ||
            3ull*k*n + 80ull*n > 8*b.bytes) return 0;
        int32_t *bias = malloc(n * (k + sizeof *bias + sizeof(float)));
        if (!bias) return 0;
        float *scales = (float *)(bias + n);
        int8_t *weights = (int8_t *)(scales + n);
        struct npu_linear l = {number(a[1]), k, n, scale(a[4]), scale(a[5]), weights, bias, scales};
        size_t size = fread(weights, k, n, stdin) == n && fread(bias, sizeof *bias, n, stdin) == n &&
                      exact(stdin, scales, n * sizeof *scales) ?
                      npu_encode_projection(b, &l, !strcmp(a[0], "linear-q")) : 0;
        free(bias);
        return size;
    }
    if ((n == 9 || n == 12 || n == 13) && !strcmp(a[0], "conv-i8")) return convolution(out, a, 1, 1);
    if (n == 11 && !strcmp(a[0], "classifier")) return convolution(out, a, 1, 0);
    if (n == 9 && !strcmp(a[0], "classifier-i8")) return convolution(out, a, 1, 1);
    if ((n == 11 || n == 14 || n == 15 || n == 16) &&
        (!strcmp(a[0], "conv") || (n != 16 && !strcmp(a[0], "conv-acc")))) return convolution(out, a, 1, 0);
    if ((n == 17 || n == 18) && (!strcmp(a[0], "conv-requant-i8") || !strcmp(a[0], "conv-requant-u8")))
        return convolution(out, a, 1, 0);
    if (n == 21 && (!strcmp(a[0], "dual-u8") || !strcmp(a[0], "subsample2"))) return convolution(out, a, 2, 0);
    if (n == 17 && !strcmp(a[0], "dual-i8")) return convolution(out, a, 2, 1);
    enum npu_op chain = !strcmp(a[0], "mul-add") ? NPU_MUL_ADD :
                        !strcmp(a[0], "mul-add-rhs") ? NPU_MUL_ADD_RHS :
                        !strcmp(a[0], "add-mul-rhs") ? NPU_ADD_MUL_RHS : 0;
    if (chain) {
        int scaled = *a[n-1] == 'q', rank = n - 1 - (scaled ? 5 : 0);
        if (rank < 1 || rank > 6) return 0;
        uint32_t sizes[6];
        for (int i = 0; i < rank; ++i) sizes[i] = number(a[rank-i]);
        int add = chain == NPU_ADD_MUL_RHS;
        if (!scaled) return npu_pointwise(b, chain, rank, sizes, add ? 11 : 12);
        int q[5] = {0};
        for (int i = 0; i < 5; ++i) {
            const char *arg = a[rank+1+i];
            if (add ? i < 2 : i == 2) {
                if (strcmp(arg, "f16")) return 0;
            } else if (*arg != 'q' || !position(arg + 1, &q[i])) return 0;
        }
        return npu_chain(b, chain, rank, sizes, q[0], q[1], q[2], q[3], q[4]);
    }
    static const struct { const char *name; enum npu_op op; int fraction; } matrix[] = {
        {"relu", NPU_RELU, 0}, {"sigmoid", NPU_SIGMOID, 15},
        {"tanh", NPU_TANH, 0}, {"swish", NPU_SWISH, 13}
    };
    static const char *const shaders[] = {
        [SHADER_FLOOR]="floor", [SHADER_EXP]="exp", [SHADER_SIN]="sin",
        [SHADER_REFERENCE_EXP]="exp-reference", [SHADER_REFERENCE_SIN]="sin-reference"
    };
    if (n >= 6 && (!strcmp(a[0], "expression") || !strncmp(a[0], "expression-", 11))) {
        static const char *const names[] = {"add","sub","mul","min","max","floor","neg","abs","relu",
                                             "ceil","sign","gt","lt","ge","le","eq","ne","where",
                                             "div","sqrt","rsqrt","reciprocal","exp","log","erf","sin","cos","tan",
                                             "and","or","xor","shl","shr","not","mod","fmod","div-rn",
                                             "isnan","isinf","isposinf","isneginf","pow","floor-mod","clz","modshift"};
        _Static_assert(sizeof names / sizeof *names == EX_COUNT, "expression names");
        unsigned inputs = number(a[1]), rank = number(a[2]), count = 0;
        if (!inputs || inputs > 8 || !rank || rank > 6 || rank + 3 >= (unsigned)n) return 0;
        uint32_t sizes[6];
        for (unsigned i = 0; i < rank; ++i) sizes[i] = number(a[rank+2-i]);
        unsigned format = !strcmp(a[0], "expression") ? EX_F16 :
                          !strcmp(a[0], "expression-f32-bool") ? EX_F32_MASK :
                          !strcmp(a[0], "expression-i32-scale") ? EX_I32_SCALE : wire_format(a[0]+11);
        struct nbg_span table[8];
        unsigned constants = 0, cell = expression_cell(format);
        size_t bytes = 0;
        int first = rank + 3;
        struct nbg_tensor sources[8] = {0};
        if (!strcmp(a[first], "read")) {
            ++first;
            for (unsigned i = 0; i < inputs; ++i) {
                if (first >= n) return 0;
                unsigned dims = number(a[first++]);
                if (!dims || dims > rank || first + (int)dims >= n) return 0;
                sources[i].dimensions = dims;
                for (unsigned j = dims; j; --j) sources[i].sizes[j-1] = number(a[first++]);
            }
        }
        if (!strcmp(a[first], "const")) {
            ++first;
            while (first < n && number(a[first]) != UINT32_MAX) {
                unsigned size = number(a[first++]);
                if (!size || inputs >= 8 - constants || size > (UINT32_MAX - bytes)/cell) return 0;
                table[constants++].bytes = size * cell;
                bytes += size * cell;
            }
            if (!constants) return 0;
        }
        struct shader_node nodes[256];
        for (int i = first; i < n; ) {
            unsigned op = 0;
            while (op < EX_COUNT && strcmp(a[i], names[op])) ++op;
            ++i;
            int has_b = expression_has_b(op);
            if (op == EX_COUNT || n-i < 1 + has_b + expression_has_c(op) || count == 256) return 0;
            unsigned x = number(a[i++]);
            unsigned y = has_b ? number(a[i++]) : x;
            unsigned z = expression_has_c(op) ? number(a[i++]) : x;
            if (x > UINT8_MAX || y > UINT8_MAX || z > UINT8_MAX) return 0;
            nodes[count++] = (struct shader_node){op,x,y,z};
        }
        size_t overhead = NPU_SMALL_BYTES + shader_expression_bytes(format, inputs+constants, count, nodes);
        if (bytes > UINT32_MAX - overhead) return 0;
        if (bytes + overhead > out->bytes) {
            out->bytes = bytes + overhead;
            out->words = malloc(out->bytes);
            if (!out->words) return 0;
        }
        if (!constants) return npu_expression(*out, format, rank, sizes, inputs, sources, 0, NULL, count, nodes);
        uint8_t *data = malloc(bytes);
        size_t size = 0;
        if (data && exact(stdin, data, bytes)) {
            size_t at = 0;
            for (unsigned i = 0; i < constants; ++i) {
                table[i].data = data + at;
                at += table[i].bytes;
            }
            size = npu_expression(*out, format, rank, sizes, inputs, sources, constants, table, count, nodes);
        }
        free(data);
        return size;
    }
    if (n >= 3 && n <= 8 && !strcmp(a[0], "reciprocal")) {
        uint32_t sizes[6];
        for (int i = 0; i < n - 2; ++i) sizes[i] = number(a[n-2-i]);
        int f = -1;
        if (strcmp(a[n-1], "f16") && (!position(a[n-1], &f) || f < 0)) return 0;
        return npu_reciprocal(b, n - 2, sizes, f);
    }
    int qadd = !strcmp(a[0], "add-i8-q31") || !strcmp(a[0], "add-u8-q31");
    int qmul = !strcmp(a[0], "mul-i8-q31") || !strcmp(a[0], "mul-u8-q31");
    int add = qadd || !strcmp(a[0], "add-u8") || !strcmp(a[0], "add-i8");
    int mul = qmul || !strcmp(a[0], "mul-u8") || !strcmp(a[0], "mul-i8");
    if ((add || mul) && n >= 9 && n <= 14) {
        int sign = a[0][4] == 'i';
        uint32_t size[6] = {1, 1, 1, 1};
        int channel = mul && !strcmp(a[n-1], "channel");
        if (channel) --n;
        int rank = 4;
        if (!strcmp(a[1], "shape")) {
            rank = n - 8;
            if (rank < 1 || channel) return 0;
            for (int i = 0; i < rank; ++i) size[i] = number(a[n-7-i]);
        } else {
            if (n != 10) return 0;
            for (int i = 0; i < 3; ++i) size[i] = number(a[1+i]);
        }
        struct npu_affine q[] = {affine(a+n-6, sign), affine(a+n-4, sign), affine(a+n-2, sign)};
        if (add && !qadd) return npu_encode_add(b, rank, size, q, sign);
        return npu_encode_image(b, rank, size, q, sign, channel, qadd ? ADD_Q31 : qmul ? MUL_Q31 : MUL_FLOAT);
    }
    enum npu_op binary = !strcmp(a[0], "add") ? NPU_ADD : !strcmp(a[0], "sub") ? NPU_SUB :
                         !strcmp(a[0], "mul") ? NPU_MUL : 0;
    if (binary) {
        int q[] = {13, 12, 12};
        int scaled = a[n-1][0] == 'q' ? (binary == NPU_MUL ? 3 : 1) : 0;
        int half = !strcmp(a[n-1], "f16");
        int end = n - scaled - half, split = 1;
        while (split < end && strcmp(a[split], "x")) ++split;
        int na = split - 1, nb = split == end ? na : end - split - 1;
        if (na < 1 || na > 6 || nb < 1 || nb > 6) return 0;
        uint32_t x[6], z[6];
        for (int i = 0; i < na; ++i) x[i] = number(a[split-1-i]);
        for (int i = 0; i < nb; ++i) z[i] = number(a[end-1-i]);
        for (int i = 0; i < scaled; ++i) {
            const char *arg = a[n-1-i];
            if (*arg != 'q' || !position(arg + 1, q + 2-i)) return 0;
        }
        if (half) return npu_half_binary(b, binary, na, x, nb, z);
        return npu_binary(b, binary, na, x, nb, z, q[0], q[1], q[2]);
    }
    if (n >= 5 && (!strcmp(a[0], "reduce") || !strncmp(a[0], "reduce-", 7))) {
        uint32_t inner = 1;
        if (!strncmp(a[n-1], "inner=", 6)) {
            inner = number(a[--n] + 6);
            if (!inner || inner == UINT32_MAX || n < 5) return 0;
        }
        unsigned op = 0;
        while (op <= REDUCE_ARGMIN_LAST && strcmp(a[1], npu_reductions[op])) ++op;
        int split = 2;
        while (split < n && strcmp(a[split], "to")) ++split;
        int nx = split - 2, ny = n - split - 1;
        if (op > REDUCE_ARGMIN_LAST || nx < 1 || nx > 6 || ny < 1 || ny > 6) return 0;
        uint32_t x[6], y[6];
        for (int i = 0; i < nx; ++i) x[i] = number(a[split-1-i]);
        for (int i = 0; i < ny; ++i) y[i] = number(a[n-1-i]);
        if (!strcmp(a[0], "reduce-f32")) return npu_reduce_f32_inner(b, op, nx, x, ny, y, inner);
        if (!strcmp(a[0], "reduce")) return inner == 1 ? npu_reduce(b, op, nx, x, ny, y) : 0;
        return op == REDUCE_SUM ? npu_reduce_sum_inner(b, wire_format(a[0]+7), nx, x, ny, y, inner) : 0;
    }
    if (!strcmp(a[0], "softmax-u8") || !strcmp(a[0], "softmax-i8") ||
        !strcmp(a[0], "softmax") || !strcmp(a[0], "softmax-f32")) {
        int sign = !strcmp(a[0], "softmax-i8"), bytes = sign || !strcmp(a[0], "softmax-u8");
        int fixed = bytes && !strcmp(a[n-1], "q31");
        if (fixed) --n;
        int wide = fixed && sign && !strcmp(a[n-1], "i16");
        int codes = wide || (bytes && !strcmp(a[n-1], sign ? "i8" : "u8"));
        if (codes) --n;
        enum npu_reduction op = ROW_SOFTMAX;
        if (!strcmp(a[0], "softmax-f32") && !strncmp(a[n-1], "round=", 6)) {
            const char *to = a[--n] + 6;
            if (!strcmp(to, "f16")) op = ROW_SOFTMAX_F16;
            else if (!strcmp(to, "bf16")) op = ROW_SOFTMAX_BF16;
            else return 0;
        }
        int row = !strcmp(a[n-1], "row");
        uint32_t cols = 0;
        if (row) --n;
        else if (!strncmp(a[n-1], "cols=", 5)) {
            cols = number(a[--n] + 5);
            if (!cols) return 0;
        }
        int rank = n - 1 - 2 * bytes;
        if (rank < 1 || rank > 6) return 0;
        uint32_t sizes[6];
        for (int i = 0; i < rank; ++i) sizes[i] = number(a[rank-i]);
        if (!strcmp(a[0], "softmax-f32"))
            return row ? 0 : npu_softmax_f32(b, op, rank, sizes, cols ? cols : sizes[0]);
        struct npu_affine q = bytes ? affine(a+n-2, sign) : (struct npu_affine){0};
        if (fixed) return codes ? npu_softmax_q31(b, rank, sizes, q, sign, cols, row, wide) : 0;
        return npu_encode_softmax(b, rank, sizes, bytes ? &q : NULL, sign, cols, row, codes);
    }
    if (n >= 6 && n <= 11 && !strcmp(a[0], "convert") && (*a[n-4] == 'q' || *a[n-4] == 'i' || *a[n-4] == 'u')) {
        int narrow = *a[n-4] == 'q';
        char **byte = a+n-4+narrow;
        const char *fixed = narrow ? a[n-4] : a[n-1];
        int sign = !strcmp(*byte, "i8"), f;
        if ((!sign && strcmp(*byte, "u8")) || *fixed != 'q' || !position(fixed+1, &f)) return 0;
        uint32_t sizes[6];
        for (int i = 0; i < n-5; ++i) sizes[i] = number(a[n-5-i]);
        return npu_convert_bytes(b, n-5, sizes, affine(byte+1, sign), sign, f, narrow);
    }
    int relu = !strcmp(a[0], "relu");
    int formats = n >= 4 && (*a[n-1] == 'q' || !strcmp(a[n-1], "f16"));
    int rank = n - 1 - (formats ? 2 : relu);
    if (rank > 0 && rank <= 6) {
        uint32_t sizes[6];
        for (int i = 0; i < rank; ++i) sizes[i] = number(a[rank-i]);
        int fl[2] = {-1, -1};
        if (formats) {
            for (int i = 0; i < 2; ++i) {
                const char *s = a[n-2+i];
                if (strcmp(s, "f16") && (*s != 'q' || !position(s + 1, fl + i) || fl[i] < 0))
                    return 0;
            }
        }
        if (formats && !strcmp(a[0], "convert")) return npu_convert(b, rank, sizes, fl[0], fl[1]);
        for (unsigned i = 0; i < sizeof matrix / sizeof *matrix; ++i)
            if (!strcmp(a[0], matrix[i].name)) {
                if (formats) return npu_activation(b, matrix[i].op, rank, sizes, fl[0], fl[1]);
                int f = matrix[i].fraction;
                if (relu && !position(a[n-1], &f)) return 0;
                return npu_pointwise(b, matrix[i].op, rank, sizes, f);
            }
        if (formats) return 0;
        for (unsigned i = 0; i < sizeof shaders / sizeof *shaders; ++i)
            if (!strcmp(a[0], shaders[i])) return npu_unary(b, i, rank, sizes);
    }
    int away = n == 6 && (!strcmp(a[0], "avgpool-i8") || !strcmp(a[0], "avgpool-u8"));
    if (away || (n == 8 && (!strcmp(a[0], "mean-u8") || !strcmp(a[0], "mean-i8")))) {
        int sign = a[0][away ? 8 : 5] == 'i';
        unsigned size[] = {number(a[1]), number(a[2]), number(a[3])};
        struct npu_affine x = affine(a+4, sign);
        return npu_mean_bytes(b, size, x, away ? x : affine(a+6, sign), sign, away);
    }
    int average = n == 9 && !strcmp(a[0], "avgpool");
    int i8 = n == 9 && !strcmp(a[0], "maxpool-i8");
    if (average || i8 || (n == 6 && !strcmp(a[0], "maxpool")) || (n == 9 && !strcmp(a[0], "maxpool-u8"))) {
        struct npu_pool2d p = {average ? NPU_AVERAGE_POOL : NPU_MAX_POOL,
                             number(a[1]),number(a[2]),number(a[3]),number(a[4]),
                             number(a[4 + average]),number(a[5 + average]),0,0,{0}};
        if (average) {
            if (!position(a[7], &p.input_fl) || !position(a[8], &p.output_fl)) return 0;
        } else if (n == 9) {
            unsigned same = number(a[6]);
            if (same > 1) return 0;
            p.kind = i8 ? NPU_MAX_POOL_I8 : NPU_MAX_POOL_U8;
            if (same) p.edges = npu_pool_same(p);
            return npu_maxpool_bytes(b, p, affine(a + 7, i8));
        }
        return npu_pool2d(b, p);
    }
    if ((n == 4 || n == 5 || n == 9 || n == 10) && !strcmp(a[0], "pad")) {
        int f = 13;
        struct npu_border border = {1,1,1,1,0};
        int code = 0;
        if ((n >= 5 && !position(a[4], &f)) ||
            (n >= 9 && (!position(a[5], &border.top) || !position(a[6], &border.left) ||
                        !position(a[7], &border.bottom) || !position(a[8], &border.right))) ||
            (n == 10 && (!position(a[9], &code) || code < INT16_MIN || code > INT16_MAX))) return 0;
        border.code = code;
        return npu_pad_edges(b, number(a[1]), number(a[2]), number(a[3]), f, border);
    }
    if (!strcmp(a[0], "layernorm")) {
        int dims = n - 3;
        if (dims < 1 || dims > 6) return 0;
        uint32_t sizes[6];
        for (int i = 0; i < dims; ++i) sizes[i] = number(a[dims-i]);
        unsigned cols = sizes[0];
        if (!cols || cols > NPU_LN_MAX_AXIS) return 0;
        size_t bytes = 2 * cols * sizeof(float);
        float *params = malloc(bytes);
        size_t nbytes = params && exact(stdin, params, bytes) ?
            npu_layernorm(b, dims, sizes, params, params + cols, number(a[n-2]), number(a[n-1])) : 0;
        free(params);
        return nbytes;
    }
    if (n == 8 && (!strcmp(a[0], "resize-u8") || !strcmp(a[0], "resize-i8"))) {
        int sign = !strcmp(a[0], "resize-i8");
        return npu_resize_bytes(b, number(a[1]), number(a[2]), number(a[3]), number(a[4]), number(a[5]),
                                affine(a+6, sign), sign);
    }
    if (n == 8 && (!strcmp(a[0], "bilinear-u8") || !strcmp(a[0], "bilinear-i8"))) {
        int sign = !strcmp(a[0], "bilinear-i8");
        return npu_bilinear_bytes(b, number(a[1]), number(a[2]), number(a[3]), number(a[4]), number(a[5]),
                                  affine(a+6, sign), sign);
    }
    if (n == 6 && !strcmp(a[0], "resize"))
        return npu_resize_to(b, number(a[1]), number(a[2]), number(a[3]), number(a[4]), number(a[5]));
    if (n == 4 && !strcmp(a[0], "resize")) return npu_resize(b, number(a[1]), number(a[2]), number(a[3]));
    if (n != 3) return 0;
    unsigned rows = number(a[1]), cols = number(a[2]);
    if (!strcmp(a[0], "relative-shift")) return npu_relative_shift(b, rows, cols);
    if (!strcmp(a[0], "deep")) return npu_deep(b, rows, cols);
    return 0;
}

static int inspect(const struct nbg_model *m, const struct nbg_assembly_layout *layout);

/* Match the actual OS loader, including checksum and relocation validation.
 * No allocation from the model's requested device pool and no submission. */
static int admit(const struct nbg_model *m, uint64_t *tensor_bytes, int report)
{
    size_t count = nbg_assembly_layout_entries(m);
    if (!count || count > UINT32_MAX) return 0;
    struct nbg_assembly_layout layout = {.capacity=count,.buffers=calloc(count, sizeof *layout.buffers)};
    int valid = layout.buffers && nbg_assembly_layout(m, &layout);
    if (valid && tensor_bytes) {
        uint64_t read = 0, write = layout.buffers[NBG_ALLOC_POOL].allocation_bytes;
        for (unsigned i = 0; i < layout.inputs; ++i)
            read += layout.buffers[NBG_ALLOC_INPUT + i].allocation_bytes;
        for (unsigned i = 0; i < layout.outputs; ++i)
            write += layout.buffers[NBG_ALLOC_INPUT + layout.inputs + i].allocation_bytes;
        if (read > *tensor_bytes) *tensor_bytes = read;
        if (write > *tensor_bytes) *tensor_bytes = write;
    }
    if (valid && report) valid = inspect(m, &layout);
    free(layout.buffers);
    return valid;
}

static int open_graph(const void *data, size_t bytes, struct nbg_model *m,
                      uint64_t *tensor_bytes, int report, unsigned slot)
{
    enum nbg_decode_result rc = nbg_model_open(data, bytes, m);
    if (rc == NBG_DECODE_OK && admit(m, tensor_bytes, report)) return 1;
    if (report || tensor_bytes) {
        fprintf(stderr, "Graph %u: ", slot);
        if (rc != NBG_DECODE_OK)
            fprintf(stderr, "NBG decode failed (%s, %d).\n",
                    rc == NBG_DECODE_INVALID ? "invalid" : "unsupported", (int)rc);
        else if (ferror(stdout)) perror("inspection output");
        else {
            uint32_t op;
            static const char *const reasons[] = {
                [NBG_REFUSED_DIMENSION] = "dimensions at operation",
                [NBG_REFUSED_INPUT_FORMAT] = "format of input",
                [NBG_REFUSED_OUTPUT_FORMAT] = "format of output",
                [NBG_REFUSED_WORD_STORE] = "shader word store at operation",
                [NBG_REFUSED_SECOND_INPUT] = "second input descriptor at operation",
                [NBG_REFUSED_RGB_LAYOUT] = "RGB input layout at operation",
            };
            uint32_t reason = nbg_assembly_refusal(&op);
            if (reason < sizeof reasons / sizeof *reasons && reasons[reason])
                fprintf(stderr, "OS admission refused %s %u.\n", reasons[reason], op);
            else fputs("OS admission failed after decoding.\n", stderr);
        }
    }
    return 0;
}

/* Rewrite the store, never the value. Both addressing modes read the low
 * word of a temporary. Re-encode the original instruction first to exclude
 * predicates, modifiers, packed modes and non-temporary operands. */
static int raw_stores(uint32_t *code, size_t words, unsigned slot, int integer)
{
    int found = 0;
    for (uint32_t *p = code; p < code + words; p += 4) {
        uint32_t a = p[0], b = p[1], c = p[2], d = p[3];
        unsigned op = (a & 63) | ((c >> 16 & 1) << 6);
        /* A packed control table may span the descriptor uniform. */
        if ((d >> 28) == 4) return 0;
        /* Permit direct uniforms only. The only non-image use of the
         * descriptor is its base address in a plane address calculation. */
        if (((c >> 3 & 7) == 2 && (c & 7)) ||
            ((d & 7) == 2 && (c >> 27 & 7)) ||
            ((d >> 28) == 2 && (d >> 25 & 7))) return 0;
        if ((d & 7) == 2 && (c >> 7 & 511) == slot) return 0;
        if ((d >> 28) == 2 && (d >> 4 & 511) == slot &&
            (op != 0x4c || d != (0x20000008u | slot << 4))) return 0;
        if ((c >> 3 & 7) != 2) continue;
        unsigned first = b >> 12 & 511;
        if (first + 1 == slot && (op == 0x34 || op == 0x35 || op == 0x79 || op == 0x7a)) return 0;
        if (first != slot) continue;
        if (op != 0x35 && !(integer && op == 0x7a)) return 0;
        uint32_t expected[4];
        shader_instruction(expected, op, integer, UINT32_MAX, 15);
        expected[0] |= (unsigned)integer << 11;
        expected[1] = 1u << 10;
        shader_source(expected, 0, 2, slot, 0xe4);
        shader_source(expected, 1, 0, c >> 7 & 511, c >> 17 & 255);
        shader_source(expected, 2, 0, d >> 4 & 511, d >> 14 & 255);
        if ((d >> 14 & 3) || memcmp(expected, p, sizeof expected)) return 0;
        p[0] &= ~(1u << 11);
        p[2] &= ~(1u << 30);
        found = 1;
    }
    return found;
}

static int normalize(const struct nbg_model *m, unsigned char *out)
{
    const struct nbg_section *sh = &m->sections[NBG_SH], *sums = &m->sections[NBG_SECTION_CHECKSUM];
    struct nbg_checksum checksum;
    int changed = 0;
    if (m->header.version != NBG_MODEL_DIRECTORY_VERSION || (sh->offset | sums->offset) % 4 ||
        nbg_checksum_verify(m->data, m->bytes, &checksum) != NBG_CHECKSUM_MATCH) return 0;
    memcpy(out, m->data, m->bytes);
    const unsigned char *state_end = m->data, *code_end = m->data;
    for (unsigned i = 0; i < m->header.operation_count; ++i) {
        struct nbg_operation op;
        struct nbg_span s, p;
        /* Disjoint rows prevent an edit from changing another dispatch. */
        if (!nbg_model_operation(m, i, &op) || !nbg_model_table(m, NBG_LOAD_STATES_TABLE, op.state, &s) ||
            s.data < state_end) return 0;
        state_end = s.data + s.bytes;
        if (op.kind != 1) continue;
        /* One program relocation and at most 256 uniform words. */
        if (op.patch_count > 257 || op.index >= sh->bytes / 8) return 0;
        uint32_t row = ((const uint32_t *)(m->data + sh->offset))[2*op.index];
        if (!nbg_model_table(m, NBG_PPU_INSTR_TABLE, row, &p) || p.data < code_end ||
            p.bytes % 16 || (p.data - m->data) % 4 || (s.data - m->data) % 4) return 0;
        code_end = p.data + p.bytes;
        for (unsigned j = 0; j < op.patch_count; ++j) {
            struct nbg_patch r;
            struct nbg_tensor t;
            if (!nbg_model_patch(m, op.first_patch + j, &r)) return 0;
            if (r.source != 2) continue;
            if (!nbg_model_tensor(m, NBG_OUTPUT, r.index, &t) || r.destination < 4 ||
                r.destination % 4 || (uint64_t)r.destination + 40 > s.bytes) return 0;
            uint32_t *u = (uint32_t *)(out + (s.data - m->data) + r.destination);
            uint32_t format = u[3] & ~0x1000u;
            if (format == 0x44404032) continue;
            int integer = t.format == EX_I32;
            if ((!integer && t.format != EX_F32) || t.quantization || r.source_offset ||
                format != (integer ? 0x444040b2u : 0x44404002u) ||
                (u[-1] & ~0xf8u) != 0x0804d800 || u[5] != u[-1] + 4 || u[8] || u[9] ||
                u[1] != (u[2] & 65535)*4 || (uint64_t)u[6]*u[7] != t.logical_bytes ||
                ((u[2] >> 16) > 1) != !!(u[3] & 0x1000)) return 0;
            for (unsigned k = 0; k < op.patch_count; ++k) {
                struct nbg_patch q;
                if (!nbg_model_patch(m, op.first_patch + k, &q) ||
                    (k != j && q.destination - r.destination < 40)) return 0;
            }
            if (!raw_stores((uint32_t *)(out + (p.data - m->data)), p.bytes / 4,
                            (u[-1] & 255) / 4, integer)) return 0;
            changed = 1;
            u[3] = 0x44404032 | (u[3] & 0x1000);
        }
    }
    if (!changed) return 0;
    /* Preserve the original directory order and section coverage. The
     * primary CRC treats each listed section checksum as zero. */
    uint32_t *checks = (uint32_t *)(out + sums->offset), *b = (uint32_t *)out;
    for (unsigned j = 0; j < sums->bytes / 4; j += 2) checks[j+1] = 0;
    uint32_t crc = UINT32_MAX;
    for (unsigned j = 0; j < b[14]; ++j) {
        const uint32_t *entry = b + 15 + 11*j;
        crc = nbg_crc_update(crc, out + entry[1], entry[3]);
    }
    b[3] = ~crc;
    for (unsigned j = 0; j < sums->bytes / 4; j += 2) {
        const struct nbg_section *s = &m->sections[checks[j]-1];
        checks[j+1] = ~nbg_crc_update(UINT32_MAX, out + s->offset, s->bytes);
    }
    struct nbg_model result;
    return open_graph(out, m->bytes, &result, NULL, 0, 0);
}

/* sequence.py sends one little-endian uint32 length before each graph. */
static int inspect_stream(struct nbg_model *m)
{
    unsigned seen = 0;
    for (;;) {
        uint32_t bytes;
        size_t n = fread(&bytes, 1, sizeof bytes, stdin);
        if (!n && seen && feof(stdin) && !ferror(stdin)) return 1;
        if (n != sizeof bytes || !bytes) break;
        void *data = malloc(bytes);
        if (!data || fread(data, 1, bytes, stdin) != bytes) {
            free(data);
            break;
        }
        int ok = (!seen || putchar('\n') != EOF) && open_graph(data, bytes, m, NULL, 1, seen);
        free(data);
        if (!ok) return 0;
        ++seen;
    }
    fprintf(stderr, "Cannot read length-prefixed graph %u.\n", seen);
    return 0;
}

/* Inspect a complete application pack without loading the whole file.
 * Count each stored graph once and report aliases as registrations only. */
static int inspect_pack(FILE *f, long end, const uint8_t *head)
{
    uint64_t count, operations = 0, payloads = 0, engines[9] = {0};
    uint64_t graph_bytes = 0, tensor_bytes = 0;
    uint8_t *index = NULL, *buf = NULL;
    if (end < 16) goto invalid;
    memcpy(&count, head + 8, sizeof count);
    if (!count || count > ((size_t)end - 16) / 16) goto invalid;
    size_t index_bytes = 16 + 16 * count;
    index = malloc(index_bytes);
    if (!index) goto allocation;
    memcpy(index, head, 16);
    /* The OS check reads only index entries and bounds each payload by end. */
    if (fread(index + 16, 1, index_bytes - 16, f) != index_bytes - 16) {
        fputs("Cannot read graph pack index.\n", stderr);
        goto failed;
    }
    if (os_npu_index_check(index, end, count, 0) != OS_NPU_INDEX_OK) goto invalid;
    for (unsigned i = 0; i < count; ++i) {
        uint64_t offset, bytes;
        os_npu_index_entry(index, i, &offset, &bytes);
        if (bytes > graph_bytes) graph_bytes = bytes;
    }
    buf = malloc(graph_bytes);
    if (!buf) goto allocation;
    for (unsigned i = 0; i < count; ++i) {
        uint64_t offset, bytes;
        os_npu_index_entry(index, i, &offset, &bytes);
        if (!bytes) continue;
        struct nbg_model m;
        if (fseek(f, (long)offset, SEEK_SET) || fread(buf, 1, bytes, f) != bytes) {
            fprintf(stderr, "Cannot read graph %u.\n", i);
            goto failed;
        }
        if (!open_graph(buf, bytes, &m, &tensor_bytes, 0, i)) goto failed;
        ++payloads;
        for (unsigned k = 0; k < m.header.operation_count; ++k) {
            struct nbg_operation op;
            if (!nbg_model_operation(&m, k, &op) || (op.kind >= 9 && op.kind != 0xffff)) {
                fprintf(stderr, "Invalid operation %u in graph %u.\n", k, i);
                goto failed;
            }
            if (op.kind == 0xffff) continue; /* INIT */
            ++engines[op.kind];
            ++operations;
        }
    }
    if (fseek(f, 0, SEEK_END) || ftell(f) != end) {
        fputs("Cannot confirm graph pack size after inspection.\n", stderr);
        goto failed;
    }
    free(buf);
    free(index);
    return printf("registrations=%" PRIu64 " payloads=%" PRIu64 " operations=%" PRIu64
                  " nn=%" PRIu64 " transpose=%" PRIu64 " stream=%" PRIu64
                  " activation=%" PRIu64 " shader=%" PRIu64
                  " graph_bytes=%" PRIu64 " tensor_bytes=%" PRIu64 "\n",
                  count,payloads,operations,engines[2],engines[8],engines[6],engines[7],engines[1],
                  graph_bytes,tensor_bytes) > 0 &&
           !fflush(stdout);
allocation:
    perror("Cannot allocate graph pack buffer");
    goto failed;
invalid:
    fputs("Invalid graph pack index.\n", stderr);
failed:
    free(buf);
    free(index);
    return 0;
}

static int inspect(const struct nbg_model *m, const struct nbg_assembly_layout *layout)
{
    const struct nbg_model_header *h = &m->header;
    if (printf("target=%08x inputs=%u outputs=%u operations=%u pool=%u sram=%u\n",
               h->target,h->input_count,h->output_count,h->operation_count,
               h->pool_bytes,h->vip_sram_bytes) < 0) return 0;
    for (unsigned output = 0; output < 2; ++output) {
        unsigned count = output ? h->output_count : h->input_count;
        for (unsigned i = 0; i < count; ++i) {
            struct nbg_tensor t;
            if (!nbg_model_tensor(m, output ? NBG_OUTPUT : NBG_INPUT, i, &t)) return 0;
            printf("%s[%u] format=%u bytes=%u", output ? "output" : "input", i,
                   t.format, t.logical_bytes);
            if (t.quantization == 1) printf(" fraction=%d", t.fixed_position);
            if (t.quantization == 2) {
                float value;
                memcpy(&value, &t.scale_bits, sizeof value);
                printf(" scale=%.9g zero=%d", value, t.zero_point);
            }
            unsigned index = NBG_ALLOC_INPUT + (output ? h->input_count : 0) + i;
            printf(" rank=%u sizes=%u,%u,%u,%u,%u,%u buffer=%u allocation=%u\n",
                   t.dimensions, t.sizes[0], t.sizes[1], t.sizes[2], t.sizes[3],
                   t.sizes[4], t.sizes[5], t.buffer_type, layout->buffers[index].allocation_bytes);
        }
    }
    return !fflush(stdout) && !ferror(stdout);
}

static size_t tensor_bytes(const struct nbg_model *m, enum nbg_section_id section, unsigned count)
{
    size_t total = 0;
    for (unsigned i = 0; i < count; ++i) {
        struct nbg_tensor t;
        if (!nbg_model_tensor(m, section, i, &t) ||
            t.logical_bytes > SIZE_MAX - total) return 0;
        total += t.logical_bytes;
    }
    return total;
}

/* The CLI can spill into host memory. An embedded caller retains
 * its fixed, caller-owned workspace and never allocates here. */
static int run_vision(const struct nbg_model *m, const uint8_t *input, uint8_t *output, int sdk, uint32_t steps)
{
    struct nbg_tensor x, y;
    if (!nbg_model_tensor(m, NBG_INPUT, 0, &x) || !nbg_model_tensor(m, NBG_OUTPUT, 0, &y)) return 0;
    if (steps && m->header.layer_count == 1 && m->header.input_count == 2 && m->header.output_count == 1 &&
        m->header.operation_count == 2) {
        /* Assembly validates the descriptor, patch order, and equal port
         * shapes for a standalone two-input byte add. */
        struct nbg_span nn;
        struct nbg_tensor rhs;
        uint32_t d[48];
        unsigned count = y.logical_bytes;
        if (!nbg_model_tensor(m, NBG_INPUT, 1, &rhs) || !count || count > steps ||
            rhs.logical_bytes != count || x.logical_bytes != count ||
            !nbg_model_section(m, NBG_NN, &nn) || nn.bytes != sizeof d) return 0;
        memcpy(d, nn.data, sizeof d);
        if (d[0] != 0x80100046) return 0;
        npu_add_image(d, input, input + count, output, count);
        return 1;
    }
    uint64_t bytes = (uint64_t)tensor_bytes(m, NBG_INPUT, m->header.input_count) +
                     y.logical_bytes + m->header.pool_bytes + m->header.vip_sram_bytes;
    if (sdk == NPU_SDK_SOFTMAX) bytes += SOFTMAX_COEFF_BYTES;
    if (input && !sdk && bytes < m->bytes) bytes = m->bytes;
    if (bytes > SIZE_MAX - 3) return 0;
    struct npu_buffer b = {scratch.decoded.canonical, sizeof scratch.decoded.canonical};
    if (bytes > b.bytes) {
        b.bytes = (bytes + 3) & ~(size_t)3;
        b.words = malloc(b.bytes);
    }
    int ok = b.words && npu_host_vision(input ? &scratch : NULL, m, input, output, b, sdk, steps);
    if (b.words != scratch.decoded.canonical) free(b.words);
    return ok;
}

/* open_graph validated the source index for each address patch. Keep the
 * same backing region when two stages bind different slices of a pool. */
int binary_region(const struct nbg_model *m, const struct binary_arena *a,
                  const struct nbg_patch *p, struct sh_view *out)
{
    struct nbg_span span;
    switch (p->source) {
    case 1:
        if ((uint32_t)p->index >= m->header.input_count) return 0;
        *out = a->ports[p->index];
        break;
    case 2:
        if ((uint32_t)p->index >= m->header.output_count) return 0;
        *out = a->ports[m->header.input_count + p->index];
        break;
    case 3: *out = a->pool; break;
    case 8: *out = a->sram; break;
    case 5: case 6:
        if (!nbg_model_table(m, p->source == 5 ? NBG_COEFF_TABLE : NBG_DYNA_IO_TABLE,
                             p->index, &span)) return 0;
        *out = (struct sh_view){.data = (uint8_t *)span.data, .bytes = span.bytes};
        break;
    default: return 0;
    }
    return out->data && p->source_offset < out->bytes;
}

static int writable_region(uint32_t source)
{
    return source == 2 || source == 3 || source == 8;
}

static int spans_overlap(uint64_t a0, uint64_t a1, uint64_t b0, uint64_t b1)
{
    return a0 < a1 && b0 < b1 && a0 < b1 && b0 < a1;
}

static uint64_t ring_pos(uint64_t base, uint64_t limit, uint64_t ring, uint64_t off)
{
    uint64_t pos = base + off;
    return ring && pos >= limit ? pos - ring : pos;
}

/* NT transposes a tile of byte strings. A one-cell row also expresses
 * a copy. Replay actual device strides, including gaps between planes
 * and VIP SRAM circular rings (INPUT_END dest 84, OUTPUT_END dest 76). */
static int transfer_tile(const struct nbg_model *m, const struct nbg_operation *op,
                         const struct binary_arena *arena, uint64_t *budget)
{
    struct nbg_span nn;
    struct nbg_patch src = {0}, dst = {0}, src_end = {0}, dst_end = {0};
    if (!nbg_model_section(m, NBG_NN, &nn) ||
        (uint64_t)op->index * 192 + 192 > nn.bytes ||
        op->patch_count < 3 || op->patch_count > 5) return 0;
    for (uint32_t j = 0; j < op->patch_count; ++j) {
        struct nbg_patch p;
        if (!nbg_model_patch(m, op->first_patch + j, &p)) return 0;
        if (!p.kind) continue; /* command address */
        if (p.kind != 1 || !p.source) return 0;
        if (p.destination == 24) {
            if (p.transformed || src.source) return 0;
            src = p;
        } else if (p.destination == 28) {
            if (p.transformed || dst.source) return 0;
            dst = p;
        } else if (p.destination == 84) {
            if (p.transformed != 1 || src_end.source) return 0;
            src_end = p;
        } else if (p.destination == 76) {
            if (p.transformed != 1 || dst_end.source) return 0;
            dst_end = p;
        } else return 0;
    }
    struct sh_view in, out;
    if (!src.source || !dst.source || !writable_region(dst.source) ||
        !binary_region(m, arena, &src, &in) || !binary_region(m, arena, &dst, &out)) return 0;
    uint32_t d[48];
    memcpy(d, nn.data + (size_t)op->index * sizeof d, sizeof d);
    uint32_t w = (d[1] >> 6) & 8191, h = d[1] >> 19, planes = d[4], cell = d[5];
    uint64_t work = (uint64_t)planes * h * w;
    uint64_t src_ring = (uint64_t)(d[20] & 0x03ffffffu) * 64;
    uint64_t dst_ring = (uint64_t)(d[18] & 0x03ffffffu) * 64;
    if (d[0] != (1u << 31) || (d[31] & 3) != 2 || (d[1] & 63) ||
        d[3] != ((w << 19) | (h << 6) | 8) || !w || !h || !planes || !cell ||
        planes > 8191 || (d[11] >> 28) || (d[12] >> 28) ||
        (d[19] & 0x03ffffffu) != (dst_ring ? 0u : 0x03ffffffu) ||
        (d[21] & 0x03ffffffu) != (src_ring ? 0u : 0x03ffffffu) || work > *budget) return 0;
    uint32_t sr = (d[16] & 65535) | ((d[11] & 4095) << 16);
    uint32_t sp = (d[16] >> 16) | ((d[11] >> 12) << 16);
    uint32_t dr = (d[17] & 65535) | ((d[12] & 4095) << 16);
    uint32_t dp = (d[8] >> 16) | ((d[12] >> 12) << 16);
    if ((h > 1 && sr >= (1u << 27)) || (w > 1 && dr >= (1u << 27))) return 0;
    uint64_t a = src.source_offset, b = dst.source_offset;
    uint64_t src_tile = (uint64_t)(h - 1) * sr + (uint64_t)w * cell;
    uint64_t dst_tile = (uint64_t)(w - 1) * dr + (uint64_t)h * cell;
    uint64_t src_span = (uint64_t)(planes - 1) * sp + src_tile;
    uint64_t dst_span = (uint64_t)(planes - 1) * dp + dst_tile;
    uint64_t src_limit, dst_limit;
    if (src_ring) {
        if (src.source != 8 || src_end.source != 8 || src_end.index != src.index ||
            src_end.source_offset > in.bytes || src_ring > src_end.source_offset ||
            a < src_end.source_offset - src_ring || a >= src_end.source_offset ||
            src_span > src_ring) return 0;
        src_limit = src_end.source_offset;
    } else {
        if (src_end.source || a > in.bytes || src_span > in.bytes - a) return 0;
        src_limit = in.bytes;
    }
    if (dst_ring) {
        if (dst.source != 8 || dst_end.source != 8 || dst_end.index != dst.index ||
            dst_end.source_offset > out.bytes || dst_ring > dst_end.source_offset ||
            b < dst_end.source_offset - dst_ring || b >= dst_end.source_offset ||
            dst_span > dst_ring) return 0;
        dst_limit = dst_end.source_offset;
    } else {
        if (dst_end.source || b > out.bytes || dst_span > out.bytes - b) return 0;
        dst_limit = out.bytes;
    }
    /* A linear broadcast may double each plane in place if bytes within
     * each plane stay disjoint. Ring-backed transfers must be disjoint. */
    if (src.source == dst.source && src.index == dst.index) {
        int s_wrap = src_ring && a + src_span > src_limit;
        int d_wrap = dst_ring && b + dst_span > dst_limit;
        uint64_t s0a = a, s0b = s_wrap ? src_limit : a + src_span;
        uint64_t s1a = s_wrap ? src_limit - src_ring : 0, s1b = s_wrap ? a + src_span - src_ring : 0;
        uint64_t d0a = b, d0b = d_wrap ? dst_limit : b + dst_span;
        uint64_t d1a = d_wrap ? dst_limit - dst_ring : 0, d1b = d_wrap ? b + dst_span - dst_ring : 0;
        if (spans_overlap(s0a, s0b, d0a, d0b) || spans_overlap(s0a, s0b, d1a, d1b) ||
            spans_overlap(s1a, s1b, d0a, d0b) || spans_overlap(s1a, s1b, d1a, d1b)) {
            if (src_ring || dst_ring || sp != dp ||
                !((a + src_tile <= b && b + dst_tile <= a + sp) ||
                  (b + dst_tile <= a && a + src_tile <= b + sp))) return 0;
        }
    }
    for (uint64_t p = 0; p < planes; ++p)
        for (uint64_t y = 0; y < h; ++y)
            for (uint64_t x = 0; x < w; ++x) {
                uint64_t so = ring_pos(a, src_limit, src_ring, p*sp + y*sr + x*cell);
                uint64_t doff = ring_pos(b, dst_limit, dst_ring, p*dp + x*dr + y*cell);
                if (so + cell <= src_limit && doff + cell <= dst_limit)
                    memcpy(out.data + doff, in.data + so, cell);
                else
                    for (uint64_t k = 0; k < cell; ++k)
                        out.data[ring_pos(doff, dst_limit, dst_ring, k)] =
                            in.data[ring_pos(so, src_limit, src_ring, k)];
            }
    *budget -= work;
    return 1;
}

static int replay(const struct nbg_model *m, const struct binary_arena *arena, uint32_t steps, int mixed)
{
    struct sp_context sp = {0};
    size_t written = 0;
    for (uint32_t i = 1; i < m->header.operation_count; ++i) {
        uint64_t remaining = steps;
        struct nbg_operation op;
        struct nbg_span code, state, shaders;
        if (!nbg_model_operation(m, i, &op)) return 0;
        if (op.kind == 6) {
            if (!sp_binary_op(m, &op, arena, &sp, steps)) return 0;
            continue;
        }
        if (op.kind == 2) {
            if (mixed) {
                if (!npu_host_accumulate(&scratch, m, &op, arena->ports[0].data,
                                         arena->sram.data, steps)) return 0;
            } else if (!sp_binary_mul(m, &op, arena, steps, i + 1 == m->header.operation_count))
                return 0;
            continue;
        }
        if (op.kind == 8) {
            if (!transfer_tile(m, &op, arena, &remaining)) return 0;
            continue;
        }
        if (op.kind != 1 || !nbg_model_section(m, NBG_SH, &shaders) ||
            (uint64_t)op.index * 8 + 8 > shaders.bytes) return 0;
        uint32_t program, aux;
        memcpy(&program, shaders.data + 8*op.index, 4);
        memcpy(&aux, shaders.data + 8*op.index + 4, 4);
        if (aux || !nbg_model_table(m, NBG_PPU_INSTR_TABLE, program, &code) ||
            !nbg_model_table(m, NBG_LOAD_STATES_TABLE, op.state, &state) ||
            !code.bytes || (code.bytes & 15) || state.bytes < 74 * 4 || (state.bytes & 7) ||
            (uintptr_t)state.data % 4 || (uintptr_t)code.data % 4) return 0;
        /* Derive read/write direction per uniform slot from actual memory
         * instructions rather than patch order. Reject read/write aliasing. */
        uint64_t read_slots = 0, write_slots = 0;
        const uint32_t *ins = (const uint32_t *)code.data;
        for (size_t k = 0; k < code.bytes / 16; ++k) {
            const uint32_t *inst = ins + 4 * k;
            uint32_t oc = (inst[0] & 63) | ((inst[2] >> 16 & 1) << 6);
            uint32_t group = (inst[2] >> 3) & 7;
            uint32_t slot = (inst[1] >> 12) & 511;
            if (oc == 0x35 || oc == 0x7a) {
                if (group != 2 || slot >= 64) return 0;
                write_slots |= UINT64_C(1) << slot;
            } else if (oc == 0x32 || oc == 0x34 || oc == 0x79) {
                if (group != 2 || slot >= 64) return 0;
                read_slots |= UINT64_C(1) << slot;
            }
        }
        if (!write_slots || (read_slots & write_slots)) return 0;
        const uint32_t *words = (const uint32_t *)state.data;
        uint32_t n = (uint32_t)(state.bytes / 4);
        struct sh_view views[64]; /* 256 uniform words, four per slot. */
        uint64_t base = 4096, bound_writes = 0;
        unsigned count = 0;
        for (uint32_t j = 0; j < op.patch_count; ++j) {
            struct nbg_patch p;
            if (!nbg_model_patch(m, op.first_patch + j, &p)) return 0;
            if (!p.source) continue; /* program */
            uint32_t w = p.destination / 4;
            if (p.transformed || !w || w + 3 >= n || count == 64) return 0;
            uint32_t reg = words[w-1] - 0x0804d800;
            if (reg >= 256 || reg % 4) return 0;
            struct sh_view v;
            if (!binary_region(m, arena, &p, &v)) return 0;
            v.data += p.source_offset;
            v.bytes -= p.source_offset;
            /* Pool images may be packed back to back. Require the second
             * descriptor packet and limit the view to plane stride × depth. */
            if (mixed || p.source == 3 || p.source == 8) {
                if (w + 7 >= n || words[w+5] != words[w-1]+4) return 0;
                uint64_t extent = (uint64_t)words[w+6] * words[w+7];
                if (!extent || extent > v.bytes) return 0;
                v.bytes = extent;
            }
            /* Admission matched the shader input to the preceding packed
             * SRAM tile. It may reduce several planes per output channel. */
            if (mixed && p.source == 2) {
                if (p.source_offset != written) return 0;
                written += v.bytes;
            }
            v.slot = reg / 4;
            if (write_slots & (UINT64_C(1) << v.slot)) {
                if (!writable_region(p.source)) return 0;
                v.writable = 1;
                bound_writes |= UINT64_C(1) << v.slot;
            }
            if (base + v.bytes > UINT32_MAX) return 0;
            v.base = (uint32_t)base;
            base += (v.bytes + UINT64_C(4095)) & ~UINT64_C(4095);
            views[count++] = v;
        }
        if (bound_writes != write_slots) return 0;
        if (mixed) {
            /* Slots 0 and 2 read the accumulator and table, slot 4 writes bytes. */
            if (count != 3 || write_slots != (1u << 4) || read_slots != (1u | (1u << 2))) return 0;
        }
        /* Reject aliases between any written view and any other bound view. */
        for (unsigned a = 0; a < count; ++a) {
            if (!views[a].writable) continue;
            uintptr_t begin = (uintptr_t)views[a].data, end = begin + views[a].bytes;
            for (unsigned b = 0; b < count; ++b) {
                uintptr_t pos = (uintptr_t)views[b].data;
                if (b != a && pos < end && begin < pos + views[b].bytes) return 0;
            }
        }
        if (!sh_run((const uint32_t *)code.data, code.bytes / 16,
                    words, n, views, count, &remaining)) return 0;
    }
    if (sp.lookup_cells && sp.lookup_cells != arena->ports[m->header.input_count].bytes) return 0;
    return !mixed || written == arena->ports[1].bytes;
}

/* open_graph has checked the command packets, program length, patch
 * destinations and tensor indices. Bind the actual shader images and
 * bounded pooled scratch spans. No operator names or reconstructed
 * shader instructions are used. */
static int run_binary(const struct nbg_model *m, uint8_t *input, uint8_t *output, uint32_t steps, int mixed)
{
    struct binary_arena arena = {0};
    if (m->header.operation_count < 2) return 0;
    if (mixed && (m->header.layer_count != 1 || m->header.input_count != 1 ||
                  m->header.output_count != 1 || !(m->header.operation_count & 1))) return 0;
    /* Only allocate regions referenced by the graph. The loader has already
     * verified pool sizes, alignment and the VIP SRAM aperture. */
    for (uint32_t i = 1; i < m->header.operation_count; ++i) {
        struct nbg_operation op;
        if (!nbg_model_operation(m, i, &op)) return 0;
        if (mixed && op.kind != ((i & 1) ? 2u : 1u)) return 0;
        for (uint32_t j = 0; j < op.patch_count; ++j) {
            struct nbg_patch p;
            if (!nbg_model_patch(m, op.first_patch + j, &p)) return 0;
            if (p.source == 3) arena.pool.bytes = m->header.pool_bytes;
            if (p.source == 8) arena.sram.bytes = m->header.vip_sram_bytes;
        }
    }
    /* Imported graphs can have more ports than one native Concat. */
    size_t count = (size_t)m->header.input_count + m->header.output_count;
    if (count < m->header.input_count || count > UINT32_MAX) return 0;
    arena.ports = calloc(count, sizeof *arena.ports);
    if (!arena.ports) return 0;
    int ok = 0;
    for (unsigned i = 0; i < count; ++i) {
        struct nbg_tensor t;
        int out = i >= m->header.input_count;
        unsigned idx = out ? i - m->header.input_count : i;
        if (!nbg_model_tensor(m, out ? NBG_OUTPUT : NBG_INPUT, idx, &t)) goto done;
        arena.ports[i] = (struct sh_view){0, 0, out ? output : input, t.logical_bytes, 0};
        if (out) output += t.logical_bytes;
        else input += t.logical_bytes;
    }
    const size_t bytes = arena.pool.bytes + arena.sram.bytes;
    if (bytes < arena.pool.bytes) goto done;
    uint8_t *data = (uint8_t *)&scratch;
    /* The NN decoder uses scratch for unpacked filters during replay. */
    if (mixed || bytes > sizeof scratch) {
        data = calloc(1, bytes);
        if (!data) goto done;
    } else memset(data, 0, bytes);
    arena.pool.data = data;
    arena.sram.data = data + arena.pool.bytes;
    ok = replay(m, &arena, steps, mixed);
    if (data != (uint8_t *)&scratch) free(data);
done:
    free(arena.ports);
    return ok;
}

static int evaluate(const struct nbg_model *m, enum npu_sin_mode mode, uint32_t steps)
{
    size_t in_bytes = tensor_bytes(m, NBG_INPUT, m->header.input_count);
    size_t out_bytes = tensor_bytes(m, NBG_OUTPUT, m->header.output_count);
    if ((!in_bytes && m->header.input_count) || !out_bytes) return 0;
    void *input = in_bytes ? malloc(in_bytes) : NULL;
    void *output = (!in_bytes || input) && exact(stdin, input, in_bytes) ? malloc(out_bytes) : NULL;
    struct nbg_tensor x;
    int ok = 0;
    struct nbg_operation first, last;
    int image = m->header.version == NBG_MODEL_DIRECTORY_VERSION &&
                nbg_model_tensor(m, NBG_INPUT, 0, &x) && (x.format == 2 || x.format == 3);
    int sdk = 0;
    if (image && x.format == 2 && nbg_model_operation(m, 1, &first) && first.kind == 2 &&
        nbg_model_operation(m, m->header.operation_count-1, &last)) {
        struct nbg_span desc;
        if (last.kind == 6) sdk = NPU_SDK_SOFTMAX;
        /* Native convolutions keep their exact reconstruction check.
         * A planar SDK chain has one coefficient bank per layer and
         * no external pool. Its intermediate tensors live in SRAM. */
        else if (last.kind == 2 && x.dimensions == 4 && x.sizes[3] == 1 &&
                 m->header.input_count == 1 && m->header.output_count == 1 &&
                 strcmp(m->header.name, "concat_NCHW") &&
                 !m->sections[NBG_MEMORY_POOL].bytes && strcmp(m->header.name, "conv3x3_NCHW") &&
                 m->header.layer_count == m->header.operation_count - 1 &&
                 m->sections[NBG_COEFF_TABLE].bytes == (uint64_t)m->header.layer_count * 8)
            sdk = NPU_SDK_PLANAR;
        else if (last.kind == 2 && nbg_model_section(m, NBG_NN, &desc) && m->header.nn_bytes == 192) {
            /* The loader already proved the fused residual chain. Only
             * its packed secondary inputs need the SDK logits path. */
            for (size_t i = 0; i + 192 <= desc.bytes; i += 192) {
                uint32_t lanes;
                memcpy(&lanes, desc.data + i + 33 * 4, 4);
                if (lanes & 0x78000000) { sdk = NPU_SDK_LOGITS; break; }
            }
        }
    }
    if (output && steps) {
        memset(output, 0, out_bytes);
        int kind = nbg_model_operation(m, 1, &first) ? (int)first.kind : -1;
        if (image && kind == 2 && !sdk && m->sections[NBG_SH].bytes)
            ok = run_binary(m, input, output, steps, 1);
        else if (image && (kind == 2 || (kind == 8 && m->sections[NBG_COEFF_TABLE].bytes)))
            ok = run_vision(m, input, output, sdk, steps);
        else if (kind == 6 && m->sections[NBG_COEFF_TABLE].bytes &&
                 softmax_binary(m, input, output, steps)) ok = 1;
        else ok = run_binary(m, input, output, steps, 0);
    } else if (output && (sdk || (image && m->sections[NBG_MEMORY_POOL].bytes)))
        ok = run_vision(m, input, output, sdk, 0);
    else if (output) {
        struct npu_buffer b = {scratch.decoded.canonical, sizeof scratch.decoded.canonical};
        if (m->bytes > b.bytes) b = (struct npu_buffer){malloc(m->bytes), m->bytes};
        ok = npu_emulate_buffer(&scratch, b, m->data, m->bytes, input, in_bytes, output, out_bytes, NULL, mode);
        if (b.words != scratch.decoded.canonical) free(b.words);
    }
    if (ok) ok = write_all(output, out_bytes);
    free(input);
    free(output);
    return ok;
}

int main(int argc, char **argv)
{
    struct nbg_model model;
    int convert = argc == 3 && !strcmp(argv[1], "normalize");
    int extract = argc == 3 && !strcmp(argv[1], "extract-conv");
    int binary = argc >= 4 && !strcmp(argv[1], "emulate-binary");
    uint32_t steps = binary ? number(argv[2]) : 0;
    if (binary && (!steps || steps == UINT32_MAX)) return 2;
    int emulate = binary || (argc >= 3 && !strcmp(argv[1], "emulate"));
    int device_sin = emulate && !strcmp(argv[2], "--device-sin");
    int file = 2 + device_sin + binary;
    int range = emulate && argc == file + 3;
    int report = argc == 3 && !strcmp(argv[1], "inspect");
    int ok = 0;
    if (argc > 2 && !strcmp(argv[1], "compile")) {
        int vision = argc == 3 && !strcmp(argv[2], "vision");
        struct npu_buffer b = {vision ? NULL : scratch.standalone, sizeof scratch.standalone};
        size_t bytes = vision ? compile_vision(&b) : compile(&b, argc - 2, argv + 2);
        ok = bytes && open_graph(b.words, bytes, &model, NULL, 0, 0);
        if (ok && vision)
            ok = run_vision(&model, NULL, NULL, 0, 0);
        if (ok) ok = write_all(b.words, bytes);
        if (b.words != scratch.standalone) free(b.words);
    } else if (argc == 2 && !strcmp(argv[1], "inspect")) {
        return !inspect_stream(&model);
    } else if (convert || extract || report || range || (emulate && argc == file + 1)) {
        const char *path = argv[file];
        FILE *f = fopen(path, "rb");
        if (!f) { perror(path); return 1; }
        long end = fseek(f, 0, SEEK_END) ? -1 : ftell(f);
        size_t total = end > 0 && (unsigned long)end <= UINT32_MAX ? (size_t)end : 0;
        uint8_t head[16] = {0};
        size_t peek = report && total >= 4 ? (total < sizeof head ? total : sizeof head) : 0;
        if (peek && !fseek(f, 0, SEEK_SET) && fread(head, 1, peek, f) == peek &&
            !memcmp(head, "NMDL", 4)) {
            ok = inspect_pack(f, end, head);
            fclose(f);
            return !ok;
        }
        size_t start = range ? number(argv[file + 1]) : 0;
        size_t n = range ? number(argv[file + 2]) : total;
        void *data = n && start < total && n <= total - start &&
                     (!range || n < UINT32_MAX) ? malloc(n) : NULL;
        unsigned char *norm = NULL;
        if (data && !fseek(f, start, SEEK_SET) &&
            (range ? fread(data, 1, n, f) == n : exact(f, data, n))) {
            if (convert) {
                norm = malloc(n);
                ok = norm && nbg_model_open(data, n, &model) == NBG_DECODE_OK &&
                     normalize(&model, norm) && write_all(norm, n);
            } else if (open_graph(data, n, &model, NULL, report, 0) ||
                /* Host binary replay may normalize convertible SDK word stores
                 * in memory without relaxing OS admission or device inputs. */
                (binary && (norm = malloc(n)) != NULL &&
                 nbg_model_open(data, n, &model) == NBG_DECODE_OK &&
                 normalize(&model, norm) && open_graph(norm, n, &model, NULL, 0, 0)) ||
                (!report && !binary && npu_emulator_open(data, n, &model) == NBG_DECODE_OK &&
                 npu_extended_model(&model) && npu_published_model(&model))) {
                if (extract) {
                    size_t bytes = npu_legacy_parameters(&scratch, &model);
                    ok = bytes && write_all(scratch.decoded.canonical, bytes);
                } else ok = report || evaluate(&model, device_sin ? NPU_SIN_DEVICE : NPU_SIN_SDK, steps);
            }
        } else if (report) fprintf(stderr, "Cannot read a nonempty graph from %s.\n", path);
        free(norm);
        free(data);
        fclose(f);
        if (report) return !ok;
    } else {
        fputs("npucc compile vision < PLAN\n"
              "npucc compile relu DIMS... F\n"
              "npucc compile glu ROWS COLS [INPUT_F] OUTPUT_F\n"
              "npucc compile reciprocal DIMS... f16|F\n"
              "npucc compile reduce sum|mean|max|min DIMS... to DIMS...\n"
              "npucc compile reduce-f32 sum|mean|max|min|prod|argmax[-last]|argmin[-last] DIMS... to DIMS... [inner=N]\n"
              "npucc compile reduce-{i32,u32,i64,u64} sum DIMS... to DIMS... [inner=N]\n"
              "npucc compile topk TYPE AXIS K LARGEST DIMS...\n"
              "npucc compile compact LENGTH\n"
              "npucc compile cumsum|cumprod TYPE AXIS REVERSE EXCLUSIVE DIMS...\n"
              "npucc compile softmax DIMS... [cols=N|row]\n"
              "npucc compile softmax-f32 DIMS... [cols=N] [round=f16|bf16]\n"
              "npucc compile softmax-u8 DIMS... XS XZ [cols=N|row] [u8 [q31]]\n"
              "npucc compile softmax-i8 DIMS... XS XZ [cols=N|row] [i8 [q31]|i16 q31]\n"
              "npucc compile deep ROWS COLS\n"
              "npucc compile expression[-TYPE|-f32-bool] INPUTS RANK DIMS... [read RANK DIMS... ...] [const SIZE ...] OP A [B [C]] ...\n"
              "npucc compile floor|exp|sin|exp-reference|sin-reference DIMS...\n"
              "npucc compile gather ROWS COLS COUNT < int32-indices\n"
              "npucc compile gather-i32|gather-i64 [f16|f32|i32|u32|i64|u64|f64] AXIS RANK DIMS... [INDEX_DIMS...]\n"
              "npucc compile gather-elements|gather-nd TYPE i32|i64 AXIS|BATCH_DIMS RANK DIMS... INDEX_DIMS...\n"
              "npucc compile scatter-elements|scatter-nd TYPE i32|i64 AXIS|0 RANK DIMS... INDEX_DIMS... none|add|mul|min|max\n"
              "npucc compile gather-axis [f16|f32|i32|u32|i64|u64|f64] AXIS RANK DIMS... [INDEX_DIMS...] < int32-indices\n"
              "npucc compile expand TYPE RANK DIMS... OUT_DIMS...\n"
              "npucc compile relative-shift HEADS FRAMES (FP32)\n"
              "npucc compile constant TYPE DIMS... [affine SCALE ZERO] < data\n"
              "npucc compile concat-data TYPE SCALE ZERO MASK BYTES AXIS RANK DIMS... [DIMS...]\n"
              "npucc compile concat TYPE AXIS RANK DIMS... [DIMS...]\n"
              "npucc compile concat-axis AXIS RANK DIMS... [DIMS...]\n"
              "npucc compile concat-q POSITION AXIS RANK DIMS... [DIMS...]\n"
              "npucc compile concat-u8|concat-i8 SCALE ZERO AXIS RANK DIMS... [DIMS...]\n"
              "npucc compile join-u8|join-i8 YS YZ AXIS RANK XS XZ DIMS... [XS XZ DIMS...]\n"
              "npucc compile transpose TYPE COLS RANK DIMS... OUT_DIMS... [blocks PLANES CELL]\n"
              "npucc compile transpose-u8|transpose-i8 SCALE ZERO COLS RANK DIMS... OUT_DIMS... [blocks PLANES CELL]\n"
              "npucc compile lookup u8|i8 XS XZ u8|i8 YS YZ DIMS... < 256-codes\n"
              "npucc compile sigmoid-u8|sigmoid-i8 SCALE ZERO DIMS...\n"
              "npucc compile windows-u8|windows-i8 W H C OW OH KW KH SX SY LEFT TOP SCALE ZERO VALUE [DX DY]\n"
              "npucc compile slice TYPE AXIS START COUNT STEP DIMS... [affine SCALE ZERO]\n"
              "npucc compile slice-u8|slice-i8 W H C START COUNT SCALE ZERO\n"
              "npucc compile channels-u8|channels-i8 W H C BEFORE AFTER SCALE ZERO VALUE\n"
              "npucc compile concat W H LEFT_CHANNELS RIGHT_CHANNELS\n"
              "npucc compile resize W H CHANNELS [OUT_W OUT_H]\n"
              "npucc compile bilinear-u8|bilinear-i8 W H CHANNELS OUT_W OUT_H SCALE ZERO (2x)\n"
              "npucc compile resize-u8|resize-i8 W H CHANNELS OUT_W OUT_H SCALE ZERO\n"
              "npucc compile maxpool W H CHANNELS K STRIDE\n"
              "npucc compile maxpool-u8|maxpool-i8 W H CHANNELS K STRIDE SAME SCALE ZERO\n"
              "npucc compile avgpool-i8|avgpool-u8 W H CHANNELS SCALE ZERO\n"
              "npucc compile mean-u8|mean-i8 W H CHANNELS XS XZ YS YZ\n"
              "npucc compile avgpool W H CHANNELS KW KH STRIDE IN_FL OUT_FL\n"
              "npucc compile pad W H CHANNELS [F [TOP LEFT BOTTOM RIGHT [CODE]]]\n"
              "npucc compile layernorm DIMS... IN_FL OUT_FL < beta-gamma\n"
              "npucc compile matmul|matmul-relu [B ...] R K C A_FL B_FL Y_FL\n"
              "npucc compile spatial-f32 conv|filter|filter-bias|max|avg|avg-pad N C H W M OH OW KH KW SH SW DH DW TOP LEFT GROUP\n"
              "npucc compile matmul-f32|matmul-i32|matmul-u32 [A ...] R K x [B ...] K C\n"
              "npucc compile linear-f32|linear-i32|linear-u32 [A ...] R K x [B ...] K C < weights\n"
              "npucc compile linear-bias-f32 [A ...] R K x K C < weights-then-bias-f32\n"
              "npucc compile matmul|matmul-relu [A ...] R K x [B ...] K C A_FL B_FL Y_FL\n"
              "Use compile --reference-layout for deployed encoder blocks.\n"
              "npucc compile subsample < parameters\n"
              "npucc compile attention|attention-rounded <21 fractional positions in attention.h order>\n"
              "npucc compile entry X_FL NORM_FL UP_FL SWISH_FL DOWN_FL RESIDUAL_FL ATTN_FL Q_FL K_FL V_FL < parameters\n"
              "npucc compile context X_FL PROJECT_FL RESIDUAL_FL NORM_FL GATE_FL Y_FL < parameters\n"
              "npucc compile feedforward X_FL NORM_FL UP_FL SWISH_FL DOWN_FL RESIDUAL_FL Y_FL < parameters\n"
              "npucc compile temporal X_FL W_FL PRE_FL SILU_FL PW_FL Y_FL < parameters\n"
              "npucc compile linear|linear-q ROWS K N XS YS < weights-bias-scales\n"
              "npucc compile bitcast INPUT_FORMAT OUTPUT_FORMAT DIMS...\n"
              "npucc compile cast INPUT_FORMAT OUTPUT_FORMAT DIMS... [affine SCALE ZERO]\n"
              "npucc compile convert|relu DIMS... IN_FORMAT OUT_FORMAT\n"
              "npucc compile convert DIMS... u8|i8 SCALE ZERO qF (or qF u8|i8 SCALE ZERO)\n"
              "npucc compile sigmoid|tanh|swish DIMS... [IN_FORMAT OUT_FORMAT]\n"
              "npucc compile depthwise-i8|depthwise5-i8 W H C OW OH STRIDE LEFT TOP XS XZ YS YZ [out-u8]\n"
              "npucc compile dot-i8|dot-u8 W H K OUT GROUPS XS XZ YS YZ [out-u8 for dot-i8]\n"
              "npucc compile requant-u8|requant-i8 W H C YS YZ [B] < int32-rows\n"
              "npucc compile mul-{u8|i8}[-q31] W H C AS AZ BS BZ YS YZ [channel]\n"
              "npucc compile add-{u8|i8}[-q31] W H C AS AZ BS BZ YS YZ\n"
              "  For equal tensors, replace W H C with shape DIMS... (outermost first).\n"
              "npucc compile add|sub DIMS... [x DIMS...] [qY|f16]\n"
              "npucc compile mul DIMS... [x DIMS...] [qA qB qY]\n"
              "npucc compile mul-add|mul-add-rhs DIMS... [qX qZ f16 qM qY]\n"
              "npucc compile add-mul-rhs DIMS... [f16 f16 qW qM qY]\n"
              "npucc compile classifier W H IN OUT XS XZ WS WZ YS YZ < weights-and-bias\n"
              "npucc compile classifier-i8 W H IN OUT XS XZ YS YZ < weights-bias-scales\n"
              "npucc compile conv W H IN OUT XS XZ WS WZ YS YZ [K PAD STRIDE [GROUPS [maxpool|maxpool3]]] < weights-and-bias\n"
              "npucc compile conv-acc W H IN OUT XS XZ 1 WZ 1 0 [K PAD STRIDE [GROUPS]] < weights-and-bias\n"
              "npucc compile conv-requant-i8|conv-requant-u8 W H IN DEPTH XS XZ 1 WZ 1 0 K PAD STRIDE C YS YZ [B] < weights-bias-rows\n"
              "  PAD is one value or TOP,LEFT,BOTTOM,RIGHT\n"
              "npucc compile conv-i8 W H IN OUT XS XZ YS YZ [K PAD STRIDE [GROUPS]] < weights-bias-scales\n"
              "npucc compile dual-u8|subsample2 (W H IN OUT XS XZ WS WZ YS YZ) x2 < weights-bias-per-branch\n"
              "npucc compile dual-i8 (W H IN OUT XS XZ YS YZ) x2 < weights-bias-scales-per-branch\n"
              "npucc normalize sdk.nb > graph.nb\n"
              "npucc extract-conv published.nb > banks\n"
              "npucc inspect graph.nb|models.region\nnpucc emulate-binary STEPS FILE [OFFSET BYTES] < inputs > outputs\n"
              "npucc emulate [--device-sin] FILE [OFFSET BYTES] < inputs > outputs\n", stderr);
        return 2;
    }
    if (!ok) fputs("Unsupported graph, invalid parameters or tensor I/O error.\n", stderr);
    return !ok;
}
