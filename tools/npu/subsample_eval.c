#include "subsample_eval.h"
#include "coeff.h"
#include <string.h>

enum { C = 176, ROW = C * 40, PATCH = C * 9, FRAME = C * 20 };

static int16_t dot(const struct npu_subsample_kernel *k, unsigned channel, const int16_t *x,
                   unsigned count, unsigned shift, int minimum)
{
    const int16_t *w = k->weights + channel * count;
    int64_t acc = k->bias[channel];
    for (unsigned i = 0; i < count; ++i) acc += x[i] * w[i];
    /* Up to 3520 products fit in 43 signed bits. With shifts at most
     * 14, values outside INT32 already saturate. Clip before multiplying
     * by the 24-bit significand in npu_rescale. */
    if (acc > INT32_MAX) return INT16_MAX;
    if (acc < INT32_MIN) return minimum;
    int64_t y = npu_rescale(acc, (127 - shift) << 23);
    return y < minimum ? minimum : y > INT16_MAX ? INT16_MAX : (int16_t)y;
}

static int16_t code(const uint8_t *p, unsigned i)
{
    int16_t x;
    memcpy(&x, p + 2 * i, 2);
    return x;
}

/* The padded feature grid splits into four channels by row and
 * column parity. The mask plane supplies the fifth channel. */
static void fold(const struct npu_subsample_kernel *k, const uint8_t *input, unsigned row, int16_t *out)
{
    const uint8_t *mask = input + 2 * 515 * 80;
    for (unsigned col = 0; col < 40; ++col) {
        int16_t x[20];
        for (unsigned i = 0; i < 4; ++i) {
            unsigned r = row + i / 2, c = col + i % 2;
            for (unsigned p = 0; p < 4; ++p) {
                unsigned y = 2 * r + p / 2, z = 2 * c + p % 2;
                x[4 * p + i] = y < 515 && z && z <= 80 ? code(input, y * 80 + z - 1) : 0;
            }
            x[16 + i] = code(mask, r * 41 + c);
        }
        for (unsigned o = 0; o < C; ++o) out[col * C + o] = dot(k, o, x, 20, 14, 0);
    }
}

int npu_subsample_evaluate(const struct npu_subsample_kernel stages[3],
                           const void *input, void *output, int16_t *scratch, const struct npu_cancel *cancel)
{
    if (!stages || !input || !output || !scratch) return 0;
    for (unsigned i = 0; i < 3; ++i)
        if (!stages[i].weights || !stages[i].bias) return 0;

    int16_t *patch = scratch + 3 * ROW, *frame = patch + PATCH;
    /* Q12 features through Q13, Q9 and Q7 kernels produce Q11, Q7
     * and Q0. Only the first two stages apply ReLU. */
    fold(stages, input, 0, scratch);
    for (unsigned t = 0; t < 128; ++t) {
        if (npu_cancelled(cancel)) return 0;
        /* Stride two shares one folded row between consecutive frames. */
        if (t) memcpy(scratch, scratch + 2 * ROW, ROW * sizeof *scratch);
        fold(stages, input, 2 * t + 1, scratch + ROW);
        fold(stages, input, 2 * t + 2, scratch + 2 * ROW);
        for (unsigned col = 0; col < 20; ++col) {
            for (unsigned i = 0; i < 9; ++i) {
                unsigned x = 2 * col + i % 3;
                for (unsigned c = 0; c < C; ++c)
                    patch[c * 9 + i] = x ? scratch[(i / 3) * ROW + (x - 1) * C + c] : 0;
            }
            for (unsigned o = 0; o < C; ++o)
                frame[o * 20 + col] = dot(stages + NPU_SUB_CONV, o, patch, PATCH, 13, 0);
        }
        for (unsigned o = 0; o < C; ++o) {
            int16_t y = dot(stages + NPU_SUB_PROJ, o, frame, FRAME, 14, INT16_MIN);
            /* The final identity convolution rounds the stored Q0 code to Q-1. */
            y = (int16_t)npu_rescale(y, 126u << 23);
            memcpy((uint8_t *)output + 2 * (t * C + o), &y, 2);
        }
    }
    return 1;
}
