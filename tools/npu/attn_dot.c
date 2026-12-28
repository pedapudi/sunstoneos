#include "attn_dot.h"
#include "matmul.h"
#include "slice.h"
#include <string.h>

typedef uint32_t u32;
enum {
    HEADS = 4, ROWS = 64, FEATURES = 44, KEYS = 128,
    POSITIONS = KEYS + ROWS - 1, VALUES = FEATURES + 1,
    GROUP = 2 * HEADS * ROWS, LOW = 96 * 1024,
    /* Reuse the query ring for the shifted scores. After normalization,
     * overwrite the content scores with the weighted values. */
    RAW = LOW + GROUP * (POSITIONS - 1),
    CONTENT = RAW + GROUP * POSITIONS,
    END = CONTENT + GROUP * KEYS,
    WEIGHTED = END - GROUP * VALUES
};

static void step(struct attn_sections *s, u32 i, u32 layer, u32 *patch, u32 *offset,
                 const u32 data[][7], u32 count, u32 more)
{
    u32 gemm = count == 6;
    const u32 op[] = {gemm ? 2u : 8u, i, layer, i + 1, *patch, count, 0, layer + (i >= 31 ? 3 : 0)};
    memcpy(s->operations + 8 * (i + 1), op, sizeof op);
    memcpy(s->patches + 7 * *patch, data, count * 7 * sizeof(u32));
    *patch += count;

    /* Chain the first three heads and close the batch on the fourth. */
    u32 flags = 0x04b3e040 | gemm << 12;
    const u32 run[] = {0x08010e4c,flags,0x08010e5a,0x00451440,0x08010428,more,0x08010429,0};
    u32 bytes = more ? 24 : 32;
    memcpy(s->states + *offset / 4, run, bytes);
    s->ranges[2 * (i + 1)] = *offset;
    s->ranges[2 * (i + 1) + 1] = bytes;
    *offset += bytes;
}

static int batch(struct attn_sections *s, u32 first, u32 layer, u32 *patch, u32 *offset,
                 u32 input, u32 inner, u32 cols, u32 output, int64_t shift)
{
    if (shift < 0 || shift > 30) return 0;
    for (u32 h = 0; h < HEADS; ++h) {
        u32 i = first + h;
        if (!npu_matmul_head(s->d + i * 48, inner, cols, (unsigned)shift)) return 0;
        const u32 p[][7] = {
            {0,20,0,0,0,1},
            {1,136,8,UINT32_MAX,LOW + 2 * h * ROWS * inner},
            {1,140,8,UINT32_MAX,LOW + GROUP * inner,1},
            {1,24,1,input,2 * h * inner * cols},
            {1,28,8,UINT32_MAX,output + 2 * h * ROWS * cols},
            {1,76,8,UINT32_MAX,output + GROUP * cols,1}
        };
        step(s, i, layer, patch, offset, p, 6, h + 1 < HEADS);
    }
    return 1;
}

int attn_dot_lower(struct attn_sections *s, const struct npu_attention *f)
{
    if (!s || !f || !s->d || !s->operations || !s->patches || !s->ranges || !s->states)
        return 0;
    u32 patch = 1, offset = 40;
    for (u32 group = 0; group < 2; ++group) {
        u32 i = group * (1 + HEADS), layer = 2 * group;
        if (!npu_slice_load(s->d + 48 * i, HEADS, ROWS, FEATURES, LOW)) return 0;
        const u32 p[][7] = {
            {0,20,0,0,0,1},{1,24,1,0,group * GROUP * FEATURES},
            {1,28,8,UINT32_MAX,LOW},{1,76,8,UINT32_MAX,LOW + GROUP * FEATURES,1}
        };
        step(s, i, layer, &patch, &offset, p, 4, 0);
        int64_t shift = (int64_t)f->q + (group ? f->position : f->k)
                        - (group ? f->relative : f->content);
        if (!batch(s, i + 1, layer + 1, &patch, &offset, group + 1, FEATURES,
                   group ? POSITIONS : KEYS, group ? RAW : CONTENT, shift)) return 0;
    }

    if (!npu_slice_shift(s->d + 48 * 10, HEADS, ROWS, POSITIONS)) return 0;
    const u32 p[][7] = {
        {0,20,0,0,0,1},{1,24,8,UINT32_MAX,RAW + 2 * (ROWS - 1)},
        {1,84,8,UINT32_MAX,CONTENT,1},{1,28,8,UINT32_MAX,LOW},{1,76,8,UINT32_MAX,RAW,1}
    };
    step(s, 10, 4, &patch, &offset, p, 5, 0);

    /* Resume after the score and normalization operators. */
    patch = 146;
    offset = 2304;
    return batch(s, 31, 14, &patch, &offset, 4, KEYS, VALUES, WEIGHTED,
                 (int64_t)f->weight + f->v - f->weighted);
}

static int run(const u32 *d, u32 inner, u32 cols, const unsigned char *left,
               const unsigned char *right, unsigned char *output)
{
    for (u32 h = 0; h < HEADS; ++h)
        if (!npu_matmul_run(d + h * 48, left + 2 * h * ROWS * inner,
                            right + 2 * h * inner * cols, output + 2 * h * ROWS * cols))
            return 0;
    return 1;
}

int attn_scores_run(const u32 *d, const void *query, const void *key,
                    const void *position, void *content, void *relative, void *scratch)
{
    if (!d || !query || !key || !position || !content || !relative || !scratch) return 0;
    const unsigned char *q = query;
    return npu_slice_run(d, q, relative) &&
           run(d + 48, FEATURES, KEYS, relative, key, content) &&
           npu_slice_run(d + 48 * 5, q + GROUP * FEATURES, relative) &&
           run(d + 48 * 6, FEATURES, POSITIONS, relative, position, scratch) &&
           npu_slice_run(d + 48 * 10, (unsigned char *)scratch + 2 * (ROWS - 1), relative);
}

int attn_weighted_run(const u32 *d, const void *weight, const void *v, void *weighted)
{
    return d && weight && v && weighted && run(d + 48 * 31, KEYS, VALUES, weight, v, weighted);
}
