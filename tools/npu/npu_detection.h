#ifndef SUNSTONE_NPU_DETECTION_H
#define SUNSTONE_NPU_DETECTION_H

#include <stdint.h>
#include <stddef.h>

/* Application-side fast NMS. The importer supplies the model constants. */
struct npu_detector {
    unsigned count, width, background, limit;
    float threshold, iou, scale;
    int zero;
    const float (*anchors)[4];
    const double (*decode)[4];
    int score_xor; /* 128 for INT8, 0 for UINT8. The zero point uses the resulting bucket order. */
};

struct npu_detection {
    float ymin, xmin, ymax, xmax, score;
    unsigned category;
};

static inline int npu_suppresses(struct npu_detection a, struct npu_detection b, float iou)
{
    float h = (a.ymax < b.ymax ? a.ymax : b.ymax) - (a.ymin > b.ymin ? a.ymin : b.ymin);
    float w = (a.xmax < b.xmax ? a.xmax : b.xmax) - (a.xmin > b.xmin ? a.xmin : b.xmin);
    if (h <= 0 || w <= 0)
        return 0;
    float area = (a.ymax - a.ymin) * (a.xmax - a.xmin) + (b.ymax - b.ymin) * (b.xmax - b.xmin);
    return h * w / (area - h * w) > iou;
}

/* Pass the raw bytes of completed UINT8 or INT8 outputs y [count,4] and y1 [count,width].
 * Supply count + 256 unsigned words of scratch and limit output records.
 * All buffers are disjoint and borrowed only until return. */
static inline unsigned npu_detect(const struct npu_detector *m, const uint8_t *boxes,
                                  const uint8_t *scores, unsigned *work, struct npu_detection *out)
{
    /* Reverse insertion into one list per score keeps ties in anchor order.
     * The anchor count marks the end of each list. */
    unsigned *head = work + m->count;
    for (unsigned q = 0; q < 256; ++q)
        head[q] = m->count;
    for (unsigned i = m->count; i--;) {
        const uint8_t *row = scores + (size_t)i * m->width;
        int best = 0;
        for (unsigned j = m->background; j < m->width; ++j) {
            int q = row[j] ^ m->score_xor;
            if (q > best)
                best = q;
        }
        work[i] = head[best];
        head[best] = i;
    }
    unsigned n = 0;
    for (int q = 255; q >= 0; --q) {
        float score = (q - m->zero) * m->scale;
        if (score < m->threshold)
            break;
        for (unsigned i = head[q]; i != m->count; i = work[i]) {
            const uint8_t *b = boxes + (size_t)i * 4;
            const float *a = m->anchors[i];
            float y = m->decode[b[0]][0] * a[2] + a[0], x = m->decode[b[1]][1] * a[3] + a[1];
            float h = m->decode[b[2]][2] * a[2], w = m->decode[b[3]][3] * a[3];
            struct npu_detection hit = {y - h, x - w, y + h, x + w, score, 0};
            unsigned j = 0;
            while (j < n && !npu_suppresses(out[j], hit, m->iou))
                ++j;
            if (j < n)
                continue;
            const uint8_t *row = scores + (size_t)i * m->width + m->background;
            while (row[hit.category] != (q ^ m->score_xor))
                ++hit.category;
            out[n++] = hit;
            if (n == m->limit)
                return n;
        }
    }
    return n;
}
#endif
