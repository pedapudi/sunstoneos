/* Only the qualification image builds this file. Regenerate the reviewed
 * graphs in the application, then compare every byte before registration.
 * The service copies the graph on acceptance, so one buffer suffices. */
#include "npucc.h"
#include "vectors.h"
#include <string.h>

static struct npu_binary binary;

static size_t conv8(void)
{
    /* The dyadic weights and biases in tools/npu-conv-fixture.py have
     * no half-code ties after division by the rounded binary32 scale. */
    const float xs = 4.0f/255, ws = 0.5f/255;
    uint8_t weights[54];
    for (unsigned i = 0; i < sizeof weights; ++i) {
        float q = ((int)(i % 5) - 2) / 8.0f / ws;
        weights[i] = 127 + (int)(q + (q < 0 ? -0.5f : 0.5f));
    }
    const int32_t bias[] = {(int)(0.25f/(xs*ws) + 0.5f), (int)(-0.5f/(xs*ws) - 0.5f)};
    const struct npu_conv c = {8,8,3,2,xs,ws,5.171875f/255,127,127,108,weights,bias};
    return npu_convolution(&binary, &c);
}

const void *compile_checked(const struct npu_graph_runtime *g)
{
    static const struct { const char *name; enum npu_op op; unsigned fraction; } cases[] = {
        {"graph-relu", NPU_RELU, 13}, {"graph-add", NPU_ADD, 12},
        {"graph-sub", NPU_SUB, 12}, {"graph-mul", NPU_MUL, 12},
        {"graph-chainA", NPU_MUL_ADD, 12}, {"graph-chainB", NPU_MUL_ADD_RHS, 12},
        {"graph-chainC", NPU_ADD_MUL_RHS, 11}
    };
    const char *name = g->vector.name;
    size_t n = 0;
    if (!strcmp(name, "conv8")) n = conv8();
    else for (unsigned i = 0; i < sizeof cases / sizeof *cases; ++i) {
        if (strcmp(name, cases[i].name)) continue;
        n = npu_matrix(&binary, cases[i].op, 16, 176, cases[i].fraction);
        break;
    }
    return n && n == g->model_bytes && !memcmp(&binary, g->model, n) ? &binary : NULL;
}
