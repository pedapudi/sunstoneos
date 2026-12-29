/* Read one quantized encoder block from the same tensor span on host and
 * target. All shapes are fixed by the lowering, never by the input bytes.
 * Every slice is a multiple of a word, including the INT8 filters. */
#include "npucc.h"
#include <string.h>

enum { C = NPU_DW_CHANNELS, H = 4*C };
_Static_assert(sizeof(struct npu_depthwise_dict) == 44, "18 lengths and 8 ranks");

struct tensors {
    const unsigned char *data;
    size_t left;
};

static const void *take(struct tensors *t, size_t n)
{
    if (n > t->left) return NULL;
    const void *p = t->data;
    t->data += n;
    t->left -= n;
    return p;
}

static int projection(struct tensors *t, struct npu_linear *l, unsigned inputs, unsigned outputs,
                      unsigned x, int y)
{
    if (x > 16 || y < -16 || y > 16) return 0;
    float scale = y < 0 ? (float)(1u << -y) : 1.0f / (1u << y);
    *l = (struct npu_linear){.rows=128,.inputs=inputs,.outputs=outputs,
                             .input_scale=1.0f / (1u << x),.output_scale=scale};
    l->weights = take(t, inputs * outputs);
    l->bias = take(t, outputs * sizeof *l->bias);
    l->weight_scale = take(t, outputs * sizeof *l->weight_scale);
    return l->weights && l->bias && l->weight_scale;
}

static int dictionary(struct tensors *t, struct npu_depthwise_dict *d)
{
    const void *p = take(t, sizeof *d);
    if (!p) return 0;
    memcpy(d, p, sizeof *d);
    return 1;
}

static size_t encode(struct npu_buffer b, enum npu_encoder_layout layout, const char *name,
                     const int *v, size_t count, const void *data, size_t bytes, const struct npu_cancel *cancel)
{
    if ((unsigned)layout > NPU_ENCODER_REFERENCE) return 0;
    if (!name || (count && !v) || count > 21 || (bytes && (!data || ((uintptr_t)data & 3)))) return 0;
    for (size_t i = 0; i < count; ++i)
        if (v[i] < -126 || v[i] > 126) return 0;
    struct tensors t = {data, bytes};
    if (!count && !strcmp(name, "subsample")) {
        struct npu_subsample_kernel s[3];
        for (unsigned i = 0; i < 3; ++i) {
            if (!dictionary(&t, &s[i].dict)) return 0;
            s[i].weights = take(&t, npu_subsample_weights(i) * sizeof *s[i].weights);
            s[i].bias = take(&t, C * sizeof *s[i].bias);
            if (!s[i].weights || !s[i].bias) return 0;
        }
        return t.left ? 0 : npu_subsample(b, s, cancel);
    }
    if (count == 21 && !bytes && (!strcmp(name, "attention") || !strcmp(name, "attention-rounded"))) {
        const struct npu_attention f = {
            v[0],v[1],v[2],v[3],v[4],v[5],v[6],v[7],v[8],v[9],v[10],
            v[11],v[12],v[13],v[14],v[15],v[16],v[17],v[18],v[19],v[20],
            !strcmp(name, "attention-rounded"), layout
        };
        return npu_attention(b, &f);
    }
    if (count == 6 && !strcmp(name, "temporal")) {
        struct npu_temporal p = {
            .layout=layout,
            .depth = {.input_fl=v[0],.weight_fl=v[1],.pre_fl=v[2],.output_fl=v[3]},
            .point_fl=v[4],.output_fl=v[5]
        };
        if (!dictionary(&t, &p.depth.dict)) return 0;
        p.depth.weights = take(&t, NPU_DW_WEIGHTS * sizeof *p.depth.weights);
        p.depth.bias = take(&t, C * sizeof *p.depth.bias);
        p.weights = take(&t, C*C);
        p.bias = take(&t, C * sizeof *p.bias);
        p.scales = take(&t, C * sizeof *p.scales);
        if (!p.depth.weights || !p.depth.bias || !p.weights || !p.bias || !p.scales || t.left) return 0;
        return npu_temporal(b, &p);
    }
    if (count == 6 && !strcmp(name, "context")) {
        struct npu_context c = {
            .layout=layout,
            .input_fl=v[0],.project_fl=v[1],.residual_fl=v[2],.norm_fl=v[3],.gate_fl=v[4],.output_fl=v[5],
            .affine=take(&t, 2*C*sizeof(float))
        };
        if (!c.affine || v[4] < 0 || !projection(&t, &c.project, C, C, v[0], v[1]) ||
            !projection(&t, &c.gate, C, 2*C, v[3], v[4]) || t.left) return 0;
        return npu_context(b, &c);
    }
    int entry = count == 10 && !strcmp(name, "entry");
    if (!entry && !(count == 7 && !strcmp(name, "feedforward"))) return 0;
    struct npu_feedforward f = {
        .layout=layout,
        .input_fl=v[0],.norm_fl=v[1],.linear1_fl=v[2],.swish_fl=v[3],
        .linear2_fl=v[4],.residual_fl=v[5],.output_fl=v[6],.affine=take(&t, 4*C*sizeof(float))
    };
    if (!f.affine || v[2] < 0 || !projection(&t, &f.up, C, H, v[1], v[2]) ||
        !projection(&t, &f.down, H, C, v[3], v[4])) return 0;
    if (!entry) return t.left ? 0 : npu_feedforward(b, &f);
    struct npu_entry e = {.ff=f, .q_fl=v[7], .k_fl=v[8], .v_fl=v[9]};
    if (!projection(&t, &e.q, C, 2*C, v[6], v[7]) ||
        !projection(&t, &e.v, C, C+4, v[6], v[9]) ||
        !projection(&t, &e.k, C, C, v[6], v[8]) || t.left) return 0;
    return npu_entry(b, &e);
}

size_t npu_encoder_block(struct npu_buffer b, enum npu_encoder_layout layout, const char *name,
                         const int *v, size_t count,
                         const void *data, size_t bytes, const struct npu_cancel *cancel)
{
    if (npu_cancelled(cancel)) return 0;
    size_t n = encode(b, layout, name, v, count, data, bytes, cancel);
    return n && !npu_cancelled(cancel) ? n : 0;
}
