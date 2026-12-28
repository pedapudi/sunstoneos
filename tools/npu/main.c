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
    return v < 8192 ? (unsigned)v : UINT32_MAX;
}

static float scale(const char *s)
{
    char *end;
    float value = strtof(s, &end);
    return *end ? 0 : value;
}

static size_t compile(struct npu_buffer b, int n, char **a)
{
    static const char *const names[] = {
        [NPU_RELU]="relu", [NPU_ADD]="add", [NPU_SUB]="sub", [NPU_MUL]="mul",
        [NPU_MUL_ADD]="mul-add", [NPU_MUL_ADD_RHS]="mul-add-rhs", [NPU_ADD_MUL_RHS]="add-mul-rhs",
        [NPU_SIGMOID]="sigmoid", [NPU_TANH]="tanh", [NPU_SWISH]="swish"
    };
    for (unsigned i = 0; i < sizeof names / sizeof *names; ++i) {
        if (!names[i] || n != (i == NPU_RELU ? 4 : 3) || strcmp(a[0], names[i])) continue;
        unsigned fraction = i == NPU_RELU ? number(a[3]) : i == NPU_ADD_MUL_RHS ? 11 :
                            i == NPU_TANH ? 0 : i == NPU_SIGMOID ? 15 : i == NPU_SWISH ? 13 : 12;
        return npu_matrix(b, i, number(a[1]), number(a[2]), fraction);
    }
    if (n == 6 && !strcmp(a[0], "linear")) {
        enum { F = NPU_LINEAR_FEATURES };
        static int8_t weights[F * F];
        int32_t bias[F];
        float scales[F];
        struct npu_linear l = {number(a[1]), number(a[2]), number(a[3]), scale(a[4]), scale(a[5]),
                               weights, bias, scales};
        if (l.rows != NPU_LINEAR_ROWS || l.inputs != F || l.outputs != F ||
            fread(weights, sizeof weights, 1, stdin) != 1 || fread(bias, sizeof bias, 1, stdin) != 1 ||
            !exact(stdin, scales, sizeof scales)) return 0;
        return npu_projection(b, &l);
    }
    if (n != 11 || strcmp(a[0], "conv")) return 0;
    unsigned inputs = number(a[3]), outputs = number(a[4]);
    unsigned x = number(a[6]), w = number(a[8]), y = number(a[10]);
    uint8_t weights[288];
    int32_t bias[8];
    if (!inputs || inputs > 4 || !outputs || outputs > 8 || (x | w | y) > 255 ||
        fread(weights, inputs * outputs * 9, 1, stdin) != 1 ||
        !exact(stdin, bias, outputs * 4)) return 0;
    struct npu_conv c = {number(a[1]), number(a[2]), inputs, outputs,
                         scale(a[5]), scale(a[7]), scale(a[9]), x, w, y, weights, bias};
    return npu_convolution(b, &c);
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

static int evaluate(const struct nbg_model *m)
{
    struct nbg_tensor t;
    if (m->bytes > NPU_PROJECTION_BYTES || m->header.input_count > 3 ||
        m->header.output_count != 1 || !nbg_model_tensor(m, NBG_OUTPUT, 0, &t) ||
        t.logical_bytes > 2u * 8191 * 8191) return 0;
    size_t out_bytes = t.logical_bytes, in_bytes = 0;
    for (unsigned i = 0; i < m->header.input_count; ++i) {
        if (!nbg_model_tensor(m, NBG_INPUT, i, &t) || t.logical_bytes > 2u * 8191 * 8191) return 0;
        in_bytes += t.logical_bytes;
    }
    void *input = malloc(in_bytes), *output = malloc(out_bytes);
    static struct npu_workspace scratch;
    int ok = input && output && exact(stdin, input, in_bytes) &&
             npu_emulate(&scratch, m->data, m->bytes, input, in_bytes, output, out_bytes) &&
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
        static uint32_t b[NPU_PROJECTION_BYTES / 4];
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
              "npucc compile linear ROWS K N XS YS < weights-bias-scales\n"
              "npucc compile sigmoid|tanh|swish|add|sub|mul|mul-add|mul-add-rhs|add-mul-rhs ROWS COLS\n"
              "npucc compile conv W H IN OUT XS XZ WS WZ YS YZ < weights-and-bias\n"
              "npucc inspect graph.nb|models.region\nnpucc emulate graph.nb < inputs > output\n", stderr);
        return 2;
    }
    if (!ok) fputs("Unsupported graph, invalid parameters or tensor I/O error.\n", stderr);
    return !ok;
}
