#include "attn.h"
#include "matmul.h"
#include "slice.h"

typedef uint32_t u32;
enum {
    HEADS = 4, ROWS = 64, FEATURES = 44, KEYS = 128,
    POSITIONS = KEYS + ROWS - 1, VALUES = FEATURES + 1,
    GROUP = 2 * HEADS * ROWS, LOW = 96 * 1024,
    /* Reuse the query ring for the score sum or shifted scores.
     * After normalization, replace content scores with weighted values. */
    RAW = LOW + GROUP * (POSITIONS - 1),
    CONTENT = RAW + GROUP * POSITIONS,
    END = CONTENT + GROUP * KEYS,
    WEIGHTED = END - GROUP * VALUES
};

static int batch(struct attn_sections *s, u32 layer,
                 u32 input, u32 inner, u32 cols, u32 output, int64_t shift)
{
    if (shift < 0 || shift > 30) return 0;
    for (u32 h = 0; h < HEADS; ++h) {
        if (!npu_matmul_head(s->d, inner, cols, (unsigned)shift, s->direct)) return 0;
        const u32 p[][7] = {
            {0,20,0,0,0,1},
            {1,136,8,UINT32_MAX,LOW + 2 * h * ROWS * inner},
            {1,140,8,UINT32_MAX,LOW + GROUP * inner,1},
            {1,24,1,input,2 * h * inner * cols},
            {1,28,8,UINT32_MAX,output + 2 * h * ROWS * cols},
            {1,76,8,UINT32_MAX,output + GROUP * cols,1}
        };
        attn_emit(s, layer, 0, 2, p, 6, 0, h + 1 < HEADS);
    }
    return 1;
}

int attn_dot_lower(struct attn_sections *s, const struct npu_attention *f)
{
    for (u32 group = 0; group < 2; ++group) {
        u32 layer = 2 * group;
        if (!npu_slice_load(s->d, HEADS, ROWS, FEATURES, LOW)) return 0;
        const u32 p[][7] = {
            {0,20,0,0,0,1},{1,24,1,0,group * GROUP * FEATURES},
            {1,28,8,UINT32_MAX,LOW},{1,76,8,UINT32_MAX,LOW + GROUP * FEATURES,1}
        };
        attn_emit(s, layer, 0, 8, p, 4, 0, 0);
        int64_t shift = (int64_t)f->q + (group ? f->position : f->k)
                        - (group ? f->relative : f->content);
        if (!batch(s, layer + 1, group + 1, FEATURES,
                   group ? POSITIONS : KEYS, group ? RAW : CONTENT, shift)) return 0;
    }

    if (s->direct) return 1;
    if (!npu_slice_shift(s->d, HEADS, ROWS, POSITIONS)) return 0;
    const u32 p[][7] = {
        {0,20,0,0,0,1},{1,24,8,UINT32_MAX,RAW + 2 * (ROWS - 1)},
        {1,84,8,UINT32_MAX,CONTENT,1},{1,28,8,UINT32_MAX,LOW},{1,76,8,UINT32_MAX,RAW,1}
    };
    attn_emit(s, 4, 0, 8, p, 5, 0, 0);
    return 1;
}

int attn_weighted_lower(struct attn_sections *s, const struct npu_attention *f)
{
    return batch(s, 14, 4, KEYS, VALUES, WEIGHTED,
                 (int64_t)f->weight + f->v - f->weighted);
}

static int run(const u32 *d, u32 inner, u32 cols, const unsigned char *left,
               const unsigned char *right, unsigned char *output)
{
    for (u32 h = 0; h < HEADS; ++h)
        if (!npu_matmul_window(d + h * 48, left + 2 * h * ROWS * inner,
                               right + 2 * h * inner * cols, output + 2 * h * ROWS * cols,
                               cols == POSITIONS ? KEYS : 0))
            return 0;
    return 1;
}

int attn_scores_run(const u32 *d, const void *query, const void *key,
                    const void *position, void *content, void *relative, void *scratch)
{
    if (!d || !query || !key || !position || !content || !relative || !scratch) return 0;
    const unsigned char *q = query;
    return npu_slice_run(d, q, scratch) &&
           run(d + 48, FEATURES, KEYS, scratch, key, content) &&
           npu_slice_run(d + 48 * 5, q + GROUP * FEATURES, scratch) &&
           run(d + 48 * 6, FEATURES, POSITIONS, scratch, position, relative);
}

int attn_weighted_run(const u32 *d, const void *weight, const void *v, void *weighted)
{
    return d && weight && v && weighted && run(d, KEYS, VALUES, weight, v, weighted);
}
