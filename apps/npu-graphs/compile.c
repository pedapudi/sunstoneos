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
    const char *name = g->vector.name;
    size_t n = 0;
    if (!strcmp(name, "conv8")) n = conv8();
    else {
        static const char *const ops[] = {"graph-relu","graph-add","graph-sub","graph-mul"};
        for (unsigned i = 0; i < sizeof ops / sizeof *ops; ++i)
            if (!strcmp(name, ops[i])) n = npu_matrix(&binary, i, 16, 176, i ? 12 : 13);
    }
    return n && n == g->model_bytes && !memcmp(&binary, g->model, n) ? &binary : NULL;
}
