#include "npucc.h"
#include "nbg_assembly.h"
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

static size_t compile(struct npu_binary *b, int n, char **a)
{
    static const char *const names[] = {"relu","add","sub","mul"};
    for (unsigned i = 0; i < 4; ++i)
        if (n == (i ? 3 : 4) && !strcmp(a[0], names[i]))
            return npu_matrix(b, i, number(a[1]), number(a[2]), i ? 12 : number(a[3]));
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

static int evaluate(const struct nbg_model *m)
{
    struct nbg_tensor t;
    if (m->bytes > sizeof(struct npu_binary) || m->header.input_count > 2 ||
        m->header.output_count != 1 || !nbg_model_tensor(m, NBG_OUTPUT, 0, &t) ||
        t.logical_bytes > 2u * 8191 * 8191) return 0;
    size_t out_bytes = t.logical_bytes, in_bytes = 0;
    for (unsigned i = 0; i < m->header.input_count; ++i) {
        if (!nbg_model_tensor(m, NBG_INPUT, i, &t) || t.logical_bytes > 2u * 8191 * 8191) return 0;
        in_bytes += t.logical_bytes;
    }
    void *input = malloc(in_bytes), *output = malloc(out_bytes);
    int ok = input && output && exact(stdin, input, in_bytes) &&
             npu_emulate(m->data, m->bytes, input, in_bytes, output, out_bytes) &&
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
        struct npu_binary b;
        size_t bytes = compile(&b, argc - 2, argv + 2);
        ok = bytes && admit(&b, bytes, &model) && write_all(&b, bytes);
    } else if (argc == 3 && (!strcmp(argv[1], "emulate") || !strcmp(argv[1], "inspect"))) {
        FILE *f = fopen(argv[2], "rb");
        if (!f) { perror(argv[2]); return 1; }
        long n = fseek(f, 0, SEEK_END) ? -1 : ftell(f);
        void *data = n > 0 && (unsigned long)n <= UINT32_MAX ? malloc(n) : NULL;
        if (data && !fseek(f, 0, SEEK_SET) && exact(f, data, n) && admit(data, n, &model)) {
            const struct nbg_model_header *h = &model.header;
            if (!strcmp(argv[1], "inspect"))
                ok = printf("target=%08x inputs=%u outputs=%u operations=%u pool=%u sram=%u\n",
                            h->target,h->input_count,h->output_count,h->operation_count,
                            h->pool_bytes,h->vip_sram_bytes) > 0 && !fflush(stdout);
            else ok = evaluate(&model);
        }
        free(data);
        fclose(f);
    } else {
        fputs("npucc compile relu ROWS COLS 12|13\n"
              "npucc compile add|sub|mul ROWS COLS\n"
              "npucc compile conv W H IN OUT XS XZ WS WZ YS YZ < weights-and-bias\n"
              "npucc inspect graph.nb\nnpucc emulate graph.nb < inputs > output\n", stderr);
        return 2;
    }
    if (!ok) fputs("Unsupported graph, invalid parameters or tensor I/O error.\n", stderr);
    return !ok;
}
