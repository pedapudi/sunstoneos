#include "npucc.h"
#include "nbg_assembly.h"
#include "npu-graph-index.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int exact(FILE *f, void *data, size_t bytes)
{
    return fread(data, 1, bytes, f) == bytes && fgetc(f) == EOF && !ferror(f);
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

static size_t convolution(struct npu_buffer b, char **a, int branches, int i8)
{
    int stride = i8 ? 8 : 10;
    struct npu_conv c[2];
    uint8_t weights[2][288];
    int32_t bias[2][8];
    float scales[2][8];
    for (int i = 0; i < branches; ++i, a += stride) {
        unsigned inputs = number(a[3]), outputs = number(a[4]);
        unsigned x = zero_point(a[6], i8), w = i8 ? 0 : number(a[8]), y = zero_point(a[stride], i8);
        if (!inputs || inputs > 4 || !outputs || outputs > 8 || (x | w | y) > 255 ||
            fread(weights[i], 9, inputs * outputs, stdin) != inputs * outputs ||
            fread(bias[i], sizeof *bias[i], outputs, stdin) != outputs ||
            (i8 && fread(scales[i], sizeof *scales[i], outputs, stdin) != outputs)) return 0;
        c[i] = (struct npu_conv){number(a[1]), number(a[2]), inputs, outputs,
                                 scale(a[5]), i8 ? 0 : scale(a[7]), scale(a[stride - 1]),
                                 x, w, y, weights[i], bias[i], i8 ? scales[i] : NULL};
    }
    if (fgetc(stdin) != EOF || ferror(stdin)) return 0;
    return branches == 1 ? npu_convolution(b, c) : npu_dual(b, c);
}

static int fraction(const char *s)
{
    int negative = *s == '-';
    unsigned v = number(s + negative);
    if (v > 126) return INT32_MAX;
    return negative ? -(int)v : (int)v;
}

static size_t feedforward(struct npu_buffer b, char **a)
{
    enum { N = 128, C = 176, H = 4 * C };
    static int8_t weights[2][H * C];
    int32_t bias[H + C];
    float scales[H + C], affine[4 * C];
    struct npu_feedforward f = {
        .input_fl=fraction(a[1]), .norm_fl=number(a[2]), .linear1_fl=number(a[3]),
        .swish_fl=number(a[4]), .linear2_fl=fraction(a[5]), .residual_fl=fraction(a[6]),
        .output_fl=number(a[7]), .affine=affine
    };
    if (f.norm_fl > 15 || f.linear1_fl > 15 || f.swish_fl > 15 ||
        f.linear2_fl < -15 || f.linear2_fl > 15 ||
        fread(affine, sizeof affine, 1, stdin) != 1) return 0;
    for (int i = 0; i < 2; ++i) {
        unsigned start = i ? H : 0, count = i ? C : H;
        if (fread(weights[i], sizeof weights[i], 1, stdin) != 1 ||
            fread(bias + start, sizeof *bias, count, stdin) != count ||
            fread(scales + start, sizeof *scales, count, stdin) != count) return 0;
    }
    if (fgetc(stdin) != EOF || ferror(stdin)) return 0;
    float y = f.linear2_fl < 0 ? (float)(1u << -f.linear2_fl) : 1.0f / (1u << f.linear2_fl);
    f.up = (struct npu_linear){N,C,H,1.0f / (1u << f.norm_fl),1.0f / (1u << f.linear1_fl),
                               weights[0],bias,scales};
    f.down = (struct npu_linear){N,H,C,1.0f / (1u << f.swish_fl),y,weights[1],bias+H,scales+H};
    return npu_feedforward(b, &f);
}

static size_t temporal(struct npu_buffer b, char **a)
{
    enum { C = NPU_DW_CHANNELS };
    static int16_t kernel[NPU_DW_WEIGHTS];
    static int8_t weights[C * C];
    int32_t offsets[2 * C];
    float scales[C];
    struct npu_temporal t = {
        .depth = {.weights=kernel,.bias=offsets,.input_fl=number(a[1]),.weight_fl=number(a[2]),
                  .pre_fl=number(a[3]),.output_fl=number(a[4])},
        .weights=weights,.bias=offsets+C,.scales=scales,.point_fl=number(a[5]),
        .output_fl=fraction(a[6])
    };
    struct npu_depthwise_dict *dict = &t.depth.dict;
    if (fread(dict->runs, sizeof dict->runs, 1, stdin) != 1 ||
        fread(dict->lengths, sizeof dict->lengths, 1, stdin) != 1 ||
        fread(kernel, sizeof kernel, 1, stdin) != 1 ||
        fread(offsets, sizeof *offsets, C, stdin) != C ||
        fread(weights, sizeof weights, 1, stdin) != 1 ||
        fread(offsets + C, sizeof *offsets, C, stdin) != C ||
        !exact(stdin, scales, sizeof scales)) return 0;
    return npu_temporal(b, &t);
}

static size_t compile(struct npu_buffer b, int n, char **a)
{
    if (n == 8 && !strcmp(a[0], "feedforward")) return feedforward(b, a);
    if (n == 7 && !strcmp(a[0], "temporal")) return temporal(b, a);
    if (n == 8 && !strcmp(a[0], "matmul"))
        return npu_matmul(b, number(a[1]), number(a[2]), number(a[3]), number(a[4]),
                          number(a[5]), number(a[6]), number(a[7]));
    if (n == 6 && !strcmp(a[0], "linear")) {
        static int8_t weights[NPU_LINEAR_WEIGHTS];
        int32_t bias[NPU_LINEAR_FEATURES];
        float scales[NPU_LINEAR_FEATURES];
        struct npu_linear l = {number(a[1]), number(a[2]), number(a[3]), scale(a[4]), scale(a[5]),
                               weights, bias, scales};
        if (l.rows != NPU_LINEAR_ROWS || !l.outputs || l.outputs > NPU_LINEAR_FEATURES ||
            !l.inputs || l.inputs > NPU_LINEAR_FEATURES || l.inputs > NPU_LINEAR_WEIGHTS / l.outputs ||
            fread(weights, l.inputs, l.outputs, stdin) != l.outputs ||
            fread(bias, sizeof *bias, l.outputs, stdin) != l.outputs ||
            !exact(stdin, scales, l.outputs * sizeof *scales)) return 0;
        return npu_projection(b, &l);
    }
    if (n == 9 && !strcmp(a[0], "conv-i8")) return convolution(b, a, 1, 1);
    if (n == 11 && !strcmp(a[0], "conv")) return convolution(b, a, 1, 0);
    if (n == 21 && !strcmp(a[0], "dual-u8")) return convolution(b, a, 2, 0);
    if (n == 17 && !strcmp(a[0], "dual-i8")) return convolution(b, a, 2, 1);
    if (n != 3 && n != 4 && !(n == 5 && !strcmp(a[0], "layernorm"))) return 0;

    unsigned rows = number(a[1]), cols = number(a[2]);
    if (n == 4) {
        if (!strcmp(a[0], "pad")) return npu_pad(b, rows, cols, number(a[3]));
        if (!strcmp(a[0], "resize")) return npu_resize(b, rows, cols, number(a[3]));
        if (!strcmp(a[0], "gather")) {
            unsigned count = number(a[3]);
            if (!count || count > UINT16_MAX) return 0;
            size_t bytes = count * sizeof(int32_t);
            int32_t *indices = malloc(bytes);
            size_t nbytes = indices && exact(stdin, indices, bytes) ? npu_gather(b, rows, cols, count, indices) : 0;
            free(indices);
            return nbytes;
        }
        if (!strcmp(a[0], "reciprocal")) return npu_reciprocal(b, rows, cols, number(a[3]));
        if (!strcmp(a[0], "glu")) return npu_glu(b, rows, cols, number(a[3]));
        if (!strcmp(a[0], "relu")) return npu_matrix(b, NPU_RELU, rows, cols, number(a[3]));
        return 0;
    }
    if (!strcmp(a[0], "softmax")) return npu_softmax(b, rows, cols);
    if (!strcmp(a[0], "deep")) return npu_deep(b, rows, cols);
    if (!strcmp(a[0], "floor")) return npu_unary(b, SHADER_FLOOR, rows, cols);
    if (!strcmp(a[0], "exp")) return npu_unary(b, SHADER_EXP, rows, cols);
    if (!strcmp(a[0], "sin")) return npu_unary(b, SHADER_SIN, rows, cols);
    if (!strcmp(a[0], "layernorm")) {
        float beta[176], gamma[176];
        if ((cols != 64 && cols != 176) || fread(beta, sizeof *beta, cols, stdin) != cols ||
            !exact(stdin, gamma, cols * sizeof *gamma)) return 0;
        return npu_layernorm(b, rows, cols, beta, gamma, n == 5 ? number(a[3]) : 13, n == 5 ? number(a[4]) : 13);
    }
    static const struct { const char *name; enum npu_op op; unsigned fraction; } matrix[] = {
        {"add", NPU_ADD, 12}, {"sub", NPU_SUB, 12}, {"mul", NPU_MUL, 12},
        {"mul-add", NPU_MUL_ADD, 12}, {"mul-add-rhs", NPU_MUL_ADD_RHS, 12},
        {"add-mul-rhs", NPU_ADD_MUL_RHS, 11}, {"sigmoid", NPU_SIGMOID, 15},
        {"tanh", NPU_TANH, 0}, {"swish", NPU_SWISH, 13}
    };
    for (unsigned i = 0; i < sizeof matrix / sizeof *matrix; ++i)
        if (!strcmp(a[0], matrix[i].name)) return npu_matrix(b, matrix[i].op, rows, cols, matrix[i].fraction);
    return 0;
}

/* Match the actual OS loader, including checksum and relocation validation.
 * No allocation from the model's requested device pool and no submission. */
static int admit(const void *data, size_t bytes, struct nbg_model *m)
{
    if (nbg_model_open(data, bytes, m) != NBG_DECODE_OK) return 0;
    size_t count = nbg_assembly_layout_entries(m);
    if (!count || count > UINT32_MAX) return 0;
    struct nbg_assembly_layout layout = {.capacity=count,.buffers=calloc(count, sizeof *layout.buffers)};
    int valid = layout.buffers && nbg_assembly_layout(m, &layout);
    free(layout.buffers);
    return valid;
}

/* Inspect a complete application pack without unpacking files. Count each
 * stored graph once and report aliases as registrations only. */
static int inspect_pack(const uint8_t *data, size_t n)
{
    uint64_t count, operations = 0, payloads = 0, engines[9] = {0};
    if (n < 16) return 0;
    memcpy(&count, data + 8, sizeof count);
    if (count > UINT32_MAX || os_npu_index_check(data, n, count, 0) != OS_NPU_INDEX_OK)
        return 0;
    for (unsigned i = 0; i < count; ++i) {
        uint64_t offset, bytes;
        os_npu_index_entry(data, i, &offset, &bytes);
        if (!bytes) continue;
        struct nbg_model m;
        if (!admit(data + offset, bytes, &m)) {
            fprintf(stderr, "Loader refused graph %u.\n", i);
            return 0;
        }
        ++payloads;
        for (unsigned k = 0; k < m.header.operation_count; ++k) {
            struct nbg_operation op;
            if (!nbg_model_operation(&m, k, &op)) return 0;
            if (op.kind == 0xffff) continue; /* INIT */
            if (op.kind >= 9) return 0;
            ++engines[op.kind];
            ++operations;
        }
    }
    return printf("registrations=%" PRIu64 " payloads=%" PRIu64 " operations=%" PRIu64
                  " nn=%" PRIu64 " transpose=%" PRIu64 " stream=%" PRIu64
                  " activation=%" PRIu64 " shader=%" PRIu64 "\n",
                  count,payloads,operations,engines[2],engines[8],engines[6],engines[7],engines[1]) > 0 &&
           !fflush(stdout);
}

static int inspect(const struct nbg_model *m)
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
            putchar('\n');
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

static int evaluate(const struct nbg_model *m)
{
    if (m->bytes > NPU_GRAPH_BYTES || m->header.input_count > 3 || m->header.output_count > 2) return 0;
    size_t in_bytes = tensor_bytes(m, NBG_INPUT, m->header.input_count);
    size_t out_bytes = tensor_bytes(m, NBG_OUTPUT, m->header.output_count);
    if (!in_bytes || !out_bytes) return 0;
    void *input = malloc(in_bytes);
    void *output = input && exact(stdin, input, in_bytes) ? malloc(out_bytes) : NULL;
    static struct npu_workspace scratch;
    int ok = output && npu_emulate(&scratch, m->data, m->bytes, input, in_bytes, output, out_bytes) &&
             write_all(output, out_bytes);
    free(input);
    free(output);
    return ok;
}

int main(int argc, char **argv)
{
    struct nbg_model model;
    int ok = 0;
    if (argc > 2 && !strcmp(argv[1], "compile")) {
        static uint32_t b[NPU_GRAPH_BYTES / 4];
        size_t bytes = compile((struct npu_buffer){b, sizeof b}, argc - 2, argv + 2);
        ok = bytes && admit(b, bytes, &model) && write_all(b, bytes);
    } else if (argc == 3 && (!strcmp(argv[1], "emulate") || !strcmp(argv[1], "inspect"))) {
        FILE *f = fopen(argv[2], "rb");
        if (!f) { perror(argv[2]); return 1; }
        long n = fseek(f, 0, SEEK_END) ? -1 : ftell(f);
        void *data = n > 0 && (unsigned long)n <= UINT32_MAX ? malloc(n) : NULL;
        if (data && !fseek(f, 0, SEEK_SET) && exact(f, data, n)) {
            if (!strcmp(argv[1], "inspect") && n >= 4 && !memcmp(data, "NMDL", 4))
                ok = inspect_pack(data, n);
            else if (admit(data, n, &model))
                ok = !strcmp(argv[1], "inspect") ? inspect(&model) : evaluate(&model);
        }
        free(data);
        fclose(f);
    } else {
        fputs("npucc compile relu ROWS COLS 12|13\n"
              "npucc compile glu|reciprocal ROWS COLS F\n"
              "npucc compile softmax|deep|floor|exp|sin ROWS COLS\n"
              "npucc compile gather ROWS COLS COUNT < int32-indices\n"
              "npucc compile resize|pad W H CHANNELS\n"
              "npucc compile layernorm ROWS COLS [IN_FL OUT_FL] < beta-gamma\n"
              "npucc compile matmul B R K C A_FL B_FL Y_FL\n"
              "npucc compile feedforward X_FL NORM_FL UP_FL SWISH_FL DOWN_FL RESIDUAL_FL Y_FL < parameters\n"
              "npucc compile temporal X_FL W_FL PRE_FL SILU_FL PW_FL Y_FL < parameters\n"
              "npucc compile linear ROWS K N XS YS < weights-bias-scales\n"
              "npucc compile sigmoid|tanh|swish|add|sub|mul|mul-add|mul-add-rhs|add-mul-rhs ROWS COLS\n"
              "npucc compile conv W H IN OUT XS XZ WS WZ YS YZ < weights-and-bias\n"
              "npucc compile conv-i8 W H IN OUT XS XZ YS YZ < weights-bias-scales\n"
              "npucc compile dual-u8 (W H IN OUT XS XZ WS WZ YS YZ) x2 < weights-bias-per-branch\n"
              "npucc compile dual-i8 (W H IN OUT XS XZ YS YZ) x2 < weights-bias-scales-per-branch\n"
              "npucc inspect graph.nb|models.region\nnpucc emulate graph.nb < inputs > outputs\n", stderr);
        return 2;
    }
    if (!ok) fputs("Unsupported graph, invalid parameters or tensor I/O error.\n", stderr);
    return !ok;
}
