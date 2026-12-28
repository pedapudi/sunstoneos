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
    int chain = !strcmp(a[0], "subsample2");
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
    if (chain) return npu_subsample2(b, c);
    return branches == 1 ? npu_convolution(b, c) : npu_dual(b, c);
}

static int fraction(const char *s)
{
    int negative = *s == '-';
    unsigned v = number(s + negative);
    if (v > 126) return INT32_MAX;
    return negative ? -(int)v : (int)v;
}

/* The CLI stages parameters separately from the generated graph.
 * The largest block needs two feed-forward matrices and three heads. */
struct parameters {
    int8_t weights[2 * NPU_LINEAR_WEIGHTS + 176 * (352 + 180 + 176)];
    int32_t bias[704 + 176 + 352 + 180 + 176];
    float scales[704 + 176 + 352 + 180 + 176];
    unsigned channel, weight;
};

static int read_projection(struct parameters *p, struct npu_linear *l,
                           unsigned inputs, unsigned outputs, unsigned x, int y)
{
    unsigned n = inputs * outputs, start = p->channel;
    if (x > 16 || y < -16 || y > 16 ||
        n > sizeof p->weights - p->weight || outputs > sizeof p->bias / sizeof *p->bias - start ||
        fread(p->weights + p->weight, 1, n, stdin) != n ||
        fread(p->bias + start, sizeof *p->bias, outputs, stdin) != outputs ||
        fread(p->scales + start, sizeof *p->scales, outputs, stdin) != outputs) return 0;
    float scale = y < 0 ? (float)(1u << -y) : 1.0f / (1u << y);
    *l = (struct npu_linear){128, inputs, outputs, 1.0f / (1u << x), scale,
                             p->weights + p->weight, p->bias + start, p->scales + start};
    p->channel += outputs;
    p->weight += n;
    return 1;
}

static size_t block(struct npu_buffer b, char **a, int context, int entry)
{
    enum { C = 176, H = 4 * C };
    static struct parameters p;
    float affine[4 * C];
    if (fread(affine, sizeof(float) * C, context ? 2 : 4, stdin) != (context ? 2u : 4u)) return 0;
    if (context) {
        struct npu_context c = {
            .input_fl=number(a[1]), .project_fl=number(a[2]), .residual_fl=fraction(a[3]),
            .norm_fl=number(a[4]), .gate_fl=number(a[5]), .output_fl=number(a[6]), .affine=affine
        };
        if (!read_projection(&p, &c.project, C, C, c.input_fl, c.project_fl) ||
            !read_projection(&p, &c.gate, C, 2*C, c.norm_fl, c.gate_fl) ||
            fgetc(stdin) != EOF || ferror(stdin)) return 0;
        return npu_context(b, &c);
    }
    struct npu_feedforward f = {
        .input_fl=fraction(a[1]), .norm_fl=number(a[2]), .linear1_fl=number(a[3]),
        .swish_fl=number(a[4]), .linear2_fl=fraction(a[5]), .residual_fl=fraction(a[6]),
        .output_fl=number(a[7]), .affine=affine
    };
    if (!read_projection(&p, &f.up, C, H, f.norm_fl, f.linear1_fl) ||
        !read_projection(&p, &f.down, H, C, f.swish_fl, f.linear2_fl)) return 0;
    if (!entry) return fgetc(stdin) == EOF && !ferror(stdin) ? npu_feedforward(b, &f) : 0;
    struct npu_entry e = {.ff=f, .q_fl=number(a[8]), .k_fl=number(a[9]), .v_fl=number(a[10])};
    if (!read_projection(&p, &e.q, C, 2*C, f.output_fl, e.q_fl) ||
        !read_projection(&p, &e.v, C, C+4, f.output_fl, e.v_fl) ||
        !read_projection(&p, &e.k, C, C, f.output_fl, e.k_fl) ||
        fgetc(stdin) != EOF || ferror(stdin)) return 0;
    return npu_entry(b, &e);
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

static size_t subsample(struct npu_buffer b)
{
    static int16_t weights[NPU_SUB_WEIGHTS];
    int32_t bias[3][176];
    struct npu_subsample_kernel stages[3];
    int16_t *w = weights;
    for (unsigned i = 0; i < 3; ++i) {
        struct npu_depthwise_dict *dict = &stages[i].dict;
        size_t count = npu_subsample_weights(i);
        stages[i].weights = w;
        stages[i].bias = bias[i];
        if (fread(dict->runs, sizeof dict->runs, 1, stdin) != 1 ||
            fread(dict->lengths, sizeof dict->lengths, 1, stdin) != 1 ||
            fread(w, sizeof *w, count, stdin) != count ||
            fread(bias[i], sizeof bias[i], 1, stdin) != 1) return 0;
        w += count;
    }
    return fgetc(stdin) == EOF && !ferror(stdin) ? npu_subsample(b, stages) : 0;
}

static size_t compile(struct npu_buffer b, int n, char **a)
{
    if (n == 1 && !strcmp(a[0], "subsample")) return subsample(b);
    if (n == 22 && (!strcmp(a[0], "attention") || !strcmp(a[0], "attention-rounded"))) {
        int v[21];
        for (unsigned i = 0; i < 21; ++i) {
            v[i] = fraction(a[1+i]);
            if (v[i] == INT32_MAX) return 0;
        }
        const struct npu_attention f = {
            v[0],v[1],v[2],v[3],v[4],v[5],v[6],v[7],v[8],v[9],v[10],
            v[11],v[12],v[13],v[14],v[15],v[16],v[17],v[18],v[19],v[20],
            !strcmp(a[0], "attention-rounded")
        };
        return npu_attention(b, &f);
    }
    if (n == 8 && !strcmp(a[0], "feedforward")) return block(b, a, 0, 0);
    if (n == 11 && !strcmp(a[0], "entry")) return block(b, a, 0, 1);
    if (n == 7 && !strcmp(a[0], "context")) return block(b, a, 1, 0);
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
    if (n == 21 && (!strcmp(a[0], "dual-u8") || !strcmp(a[0], "subsample2"))) return convolution(b, a, 2, 0);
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
    if (!strcmp(a[0], "relative-shift")) return npu_relative_shift(b, rows, cols);
    if (!strcmp(a[0], "softmax")) return npu_softmax(b, rows, cols);
    if (!strcmp(a[0], "deep")) return npu_deep(b, rows, cols);
    if (!strcmp(a[0], "floor")) return npu_unary(b, SHADER_FLOOR, rows, cols);
    if (!strcmp(a[0], "exp")) return npu_unary(b, SHADER_EXP, rows, cols);
    if (!strcmp(a[0], "sin")) return npu_unary(b, SHADER_SIN, rows, cols);
    if (!strcmp(a[0], "sin-rne")) return npu_unary(b, SHADER_SIN_RNE, rows, cols);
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
static int admit(const struct nbg_model *m, uint64_t *tensor_bytes)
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
    free(layout.buffers);
    return valid;
}

/* The OS refuses FP32 ports. For a standalone host graph only, accept
 * the complete canonical relative shift, including its shader and patches. */
static int standalone(const void *data, size_t bytes, struct nbg_model *m)
{
    struct nbg_tensor x;
    if (nbg_model_open(data, bytes, m) != NBG_DECODE_OK ||
        !nbg_model_tensor(m, NBG_INPUT, 0, &x)) return 0;
    if (x.format != 0) return admit(m, NULL);
    uint32_t canonical[NPU_SMALL_BYTES / 4];
    size_t n = npu_relative_shift((struct npu_buffer){canonical, sizeof canonical}, x.sizes[2], x.sizes[1]);
    return n == bytes && !memcmp(data, canonical, bytes);
}

/* Inspect a complete application pack without unpacking files. Count each
 * stored graph once and report aliases as registrations only. */
static int inspect_pack(const uint8_t *data, size_t n)
{
    uint64_t count, operations = 0, payloads = 0, engines[9] = {0};
    uint64_t graph_bytes = 0, tensor_bytes = 0;
    if (n < 16) return 0;
    memcpy(&count, data + 8, sizeof count);
    if (count > UINT32_MAX || os_npu_index_check(data, n, count, 0) != OS_NPU_INDEX_OK)
        return 0;
    for (unsigned i = 0; i < count; ++i) {
        uint64_t offset, bytes;
        os_npu_index_entry(data, i, &offset, &bytes);
        if (!bytes) continue;
        struct nbg_model m;
        if (nbg_model_open(data + offset, bytes, &m) != NBG_DECODE_OK || !admit(&m, &tensor_bytes)) {
            fprintf(stderr, "Loader refused graph %u.\n", i);
            return 0;
        }
        if (bytes > graph_bytes) graph_bytes = bytes;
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
                  " activation=%" PRIu64 " shader=%" PRIu64
                  " graph_bytes=%" PRIu64 " tensor_bytes=%" PRIu64 "\n",
                  count,payloads,operations,engines[2],engines[8],engines[6],engines[7],engines[1],
                  graph_bytes,tensor_bytes) > 0 &&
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
            if (!t.format) printf(" host-only");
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
    if (m->bytes > NPU_GRAPH_BYTES || m->header.input_count > 8 || m->header.output_count > 4) return 0;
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
        ok = bytes && standalone(b, bytes, &model) && write_all(b, bytes);
    } else if (argc == 3 && (!strcmp(argv[1], "emulate") || !strcmp(argv[1], "inspect"))) {
        FILE *f = fopen(argv[2], "rb");
        if (!f) { perror(argv[2]); return 1; }
        long n = fseek(f, 0, SEEK_END) ? -1 : ftell(f);
        void *data = n > 0 && (unsigned long)n <= UINT32_MAX ? malloc(n) : NULL;
        if (data && !fseek(f, 0, SEEK_SET) && exact(f, data, n)) {
            if (!strcmp(argv[1], "inspect") && n >= 4 && !memcmp(data, "NMDL", 4))
                ok = inspect_pack(data, n);
            else if (standalone(data, n, &model))
                ok = !strcmp(argv[1], "inspect") ? inspect(&model) : evaluate(&model);
        }
        free(data);
        fclose(f);
    } else {
        fputs("npucc compile relu ROWS COLS 12|13\n"
              "npucc compile glu|reciprocal ROWS COLS F\n"
              "npucc compile softmax|deep|floor|exp|sin|sin-rne ROWS COLS\n"
              "npucc compile gather ROWS COLS COUNT < int32-indices\n"
              "npucc compile relative-shift 4 128 (host only, FP32)\n"
              "npucc compile resize|pad W H CHANNELS\n"
              "npucc compile layernorm ROWS COLS [IN_FL OUT_FL] < beta-gamma\n"
              "npucc compile matmul B R K C A_FL B_FL Y_FL\n"
              "npucc compile subsample < parameters\n"
              "npucc compile attention|attention-rounded <21 fractional positions in attention.h order>\n"
              "npucc compile entry X_FL NORM_FL UP_FL SWISH_FL DOWN_FL RESIDUAL_FL ATTN_FL Q_FL K_FL V_FL < parameters\n"
              "npucc compile context X_FL PROJECT_FL RESIDUAL_FL NORM_FL GATE_FL Y_FL < parameters\n"
              "npucc compile feedforward X_FL NORM_FL UP_FL SWISH_FL DOWN_FL RESIDUAL_FL Y_FL < parameters\n"
              "npucc compile temporal X_FL W_FL PRE_FL SILU_FL PW_FL Y_FL < parameters\n"
              "npucc compile linear ROWS K N XS YS < weights-bias-scales\n"
              "npucc compile sigmoid|tanh|swish|add|sub|mul|mul-add|mul-add-rhs|add-mul-rhs ROWS COLS\n"
              "npucc compile conv W H IN OUT XS XZ WS WZ YS YZ < weights-and-bias\n"
              "npucc compile conv-i8 W H IN OUT XS XZ YS YZ < weights-bias-scales\n"
              "npucc compile dual-u8|subsample2 (W H IN OUT XS XZ WS WZ YS YZ) x2 < weights-bias-per-branch\n"
              "npucc compile dual-i8 (W H IN OUT XS XZ YS YZ) x2 < weights-bias-scales-per-branch\n"
              "npucc inspect graph.nb|models.region\nnpucc emulate graph.nb < inputs > outputs\n", stderr);
        return 2;
    }
    if (!ok) fputs("Unsupported graph, invalid parameters or tensor I/O error.\n", stderr);
    return !ok;
}
