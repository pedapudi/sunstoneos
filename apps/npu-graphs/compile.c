/* Only the qualification image builds this file. Regenerate the reviewed
 * graphs in the application, then compare every byte before registration.
 * The service copies the graph on acceptance, so one buffer suffices. */
#include "npucc.h"
#include "vectors.h"
#include "receipt.h"
#include "sunstone_app.h"
#include <string.h>

extern const struct npu_linear npu_graph_projection;
extern const float npu_graph_ln64[], npu_graph_ln176[];
/* Reserve the 8 x 176 query projection bound (header, coefficients, commands).
 * Wider projection profiles use more space and are absent from both lists. */
static uint32_t words[(2496 + 49472 + 136) / 4];
static const struct npu_buffer binary = {words, sizeof words};

enum conv_kind { CONV8, DUAL_U8, DUAL_I8, SUBSAMPLE2 };
static size_t convolution(enum conv_kind kind)
{
    const unsigned branches = kind == CONV8 ? 1 : 2;
    const int i8 = kind == DUAL_I8, chain = kind == SUBSAMPLE2;
    /* The single convolution in tools/npu-conv-fixture.py is also the first
     * branch of tools/npu-dual-fixture.py. Both kernels in a branch reach
     * the same peak magnitude, so their signed scales coincide. */
    const float offsets[2][2] = {{0.25f, -0.5f}, {chain ? 0.0625f : -0.125f, chain ? -0.03125f : 0.375f}};
    uint8_t weights[2][54];
    int32_t bias[2][2];
    float scales[2][2];
    struct npu_conv c[2];
    for (unsigned i = 0; i < branches; ++i) {
        unsigned size = i ? 6 : 8, channels = i ? 1 : 3;
        int peak = i ? 3 : 2;
        float xs = (i ? 3.5f : 4.0f) / 255;
        float ys = (i ? 2.375f : 5.171875f) / 255;
        if (chain) {
            /* tools/npu-two-stage-fixture.py reuses the weight patterns
             * with a smaller first input and a second stride-two stage. */
            size = 8 >> i;
            channels = i + 1;
            if (i) xs = c[0].output_scale;
            ys = (i ? 0.576171875f : 1.375f) / 255;
        }
        float ws = (peak / 8.0f) / (i8 ? 127 : 127.5f);
        uint8_t wz = i8 ? 0 : 127;
        for (unsigned j = 0; j < 2 * channels * 9; ++j) {
            float w = ((int)j % (2 * peak + 1) - peak) / 8.0f;
            int q = (int)__builtin_roundevenf(w / ws) + wz;
            /* The UINT8 negative endpoint can round to -1. */
            weights[i][j] = !i8 && q < 0 ? 0 : (uint8_t)q;
        }
        for (unsigned j = 0; j < 2; ++j) {
            scales[i][j] = ws;
            bias[i][j] = (int32_t)__builtin_roundevenf(offsets[i][j] / (xs * ws));
        }
        c[i] = (struct npu_conv){size, size, channels, 2, xs, i8 ? 0 : ws, ys,
            chain && i ? 0 : i8 ? 255 : 127, wz, chain ? 0 : (i ? 99 : 108) - 128 * i8,
            weights[i], bias[i], i8 ? scales[i] : NULL, 0, {0}, 0, 0, 0, 0};
    }
    if (chain) return npu_subsample2(binary, c);
    return branches == 1 ? npu_convolution(binary, c) : npu_dual(binary, c);
}

const void *compile_checked(const struct npu_graph_runtime *g, struct npu_graph_receipt *receipt, unsigned index)
{
    static const struct { const char *name; enum npu_op op; unsigned fraction; } cases[] = {
        {"graph-relu", NPU_RELU, 13}, {"graph-add", NPU_ADD, 12},
        {"graph-sub", NPU_SUB, 12}, {"graph-mul", NPU_MUL, 12},
        {"graph-chainA", NPU_MUL_ADD, 12}, {"graph-chainB", NPU_MUL_ADD_RHS, 12},
        {"graph-chainC", NPU_ADD_MUL_RHS, 11},
        {"graph-sig", NPU_SIGMOID, 15}, {"graph-tanh", NPU_TANH, 0},
        {"graph-swish", NPU_SWISH, 13}
    };
    const char *name = g->vector.name;
    size_t n = 0;
    /* Include dispatch and source quantization. Stop before comparison,
     * registration and execution, even when compilation fails. */
    const uint64_t start = ss_counter_ticks();
    if (!strcmp(name, "conv8")) n = convolution(CONV8);
    else if (!strcmp(name, "dual-u8")) n = convolution(DUAL_U8);
    else if (!strcmp(name, "dual-i8")) n = convolution(DUAL_I8);
    else if (!strcmp(name, "subsample2")) n = convolution(SUBSAMPLE2);
    else if (!strcmp(name, "graph-concat")) n = npu_concat(binary, 16, 8, 2, 3);
    else if (!strcmp(name, "graph-mm")) n = npu_matmul(binary, 3, (uint32_t[]){44,16,4}, 3, (uint32_t[]){16,44,4}, 13, 12, 10, 0);
    else if (!strcmp(name, "graph-deep")) n = npu_deep(binary, 16, 176);
    else if (!strcmp(name, "graph-glu")) n = npu_glu(binary, 16, 176, 13, 13);
    else if (!strcmp(name, "graph-ln64")) n = npu_layernorm(binary, 2, (uint32_t[]){64,16}, npu_graph_ln64, npu_graph_ln64 + 64, 13, 13);
    else if (!strcmp(name, "graph-ln176")) n = npu_layernorm(binary, 2, (uint32_t[]){176,16}, npu_graph_ln176, npu_graph_ln176 + 176, 13, 13);
    else if (!strcmp(name, "graph-sm32")) n = npu_softmax(binary, 2, (uint32_t[]){32,16});
    else if (!strcmp(name, "graph-sm64")) n = npu_softmax(binary, 2, (uint32_t[]){64,16});
    else if (!strcmp(name, "graph-sh-floor")) n = npu_unary(binary, SHADER_FLOOR, 2, (uint32_t[]){64,16});
    else if (!strcmp(name, "graph-sh-exp")) n = npu_unary(binary, SHADER_REFERENCE_EXP, 2, (uint32_t[]){64,16});
    else if (!strcmp(name, "graph-sh-sin")) n = npu_unary(binary, SHADER_REFERENCE_SIN, 2, (uint32_t[]){64,16});
    else if (!strcmp(name, "graph-sh-resize")) n = npu_resize(binary, 8, 8, 4);
    else if (!strcmp(name, "graph-sh-pad")) n = npu_pad(binary, 8, 8, 4, 13);
    else if (!strcmp(name, "graph-sh-gather")) {
        const int32_t indices[] = {3, 1, 7, 5};
        n = npu_gather(binary, 32, 64, 4, indices);
    } else if (!strcmp(name, "linear-i16-per-row")) n = npu_projection(binary, &npu_graph_projection);
    else for (unsigned i = 0; i < sizeof cases / sizeof *cases; ++i) {
        if (strcmp(name, cases[i].name)) continue;
        n = npu_pointwise(binary, cases[i].op, 2, (uint32_t[]){176,16}, cases[i].fraction);
        break;
    }
    receipt->compile[index].ticks = ss_counter_ticks() - start;
    receipt->compile[index].bytes = n;
    receipt->reserved[6] = sizeof words;
    return n && n == g->model_bytes && !memcmp(words, g->model, n) ? words : NULL;
}
