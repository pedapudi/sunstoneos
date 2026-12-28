#include "subsample2.h"

#include <string.h>

static int geometry(const struct npu_conv *c)
{
    return c && c[0].width == 8 && c[0].height == 8 && c[0].inputs == 1 &&
           c[1].width == 4 && c[1].height == 4 && c[1].inputs == 2 &&
           c[0].outputs == 2 && c[1].outputs == 2 && !c[0].channel_scale && !c[1].channel_scale &&
           !c[0].output_zero && !c[1].input_zero && !c[1].output_zero &&
           c[0].output_scale == c[1].input_scale;
}

int npu_subsample2_lower(const struct npu_conv c[2], uint32_t descriptors[96],
                         uint8_t coeff[512], uint32_t *sram)
{
    if (!geometry(c) || !descriptors || !coeff || !sram) return 0;
    for (unsigned i = 0; i < 2; i++) {
        struct npu_conv_code code;
        if (!npu_conv_lower(c + i, &code)) return 0;
        uint32_t *d = descriptors + i * 48;
        memcpy(d, code.descriptor, sizeof code.descriptor);
        memcpy(coeff + i * 256, code.coeff, 256);

        /* A one-cell halo restores the input extent before decimation.
         * Row and plane strides describe the reduced output. */
        unsigned n = c[i].width, half = n / 2;
        d[2] |= 1u << 24 | 7 << 3 | 7; /* ReLU and signed offsets (-1,-1) */
        d[3] = n << 19 | n << 6 | 8;
        d[4] = n << 25 | n << 18 | 3 << 16 | 1 << 14 | c[i].outputs;
        d[8] = half * half << 16 | 3 << 12 | (i ? 4 : 5);
        d[17] = (d[17] & 0xff000000) | half;
        d[18] |= 3u << 29;
        d[20] = 1u << 30;

        /* Reserve one SRAM burst for the intermediate ring below the
         * image and kernel caches. The consumer reads the ring directly. */
        d[11] += SUBSAMPLE2_RING;
        d[12] += SUBSAMPLE2_RING;
        if (!i) {
            d[13] += SUBSAMPLE2_RING;
            d[14] += SUBSAMPLE2_RING;
            d[18] |= SUBSAMPLE2_RING / 64;
            d[19] = 1u << 26; /* Input fills a cache line. */
        } else {
            d[13] = d[14] = 0;
            d[20] |= SUBSAMPLE2_RING / 64;
            d[21] = 0;
            d[31] = 15 << 11;
        }
        *sram = d[12];
    }
    return 1;
}

/* Pad with the code for real zero. UINT8 saturation at zero implements
 * ReLU, so decimation can follow the ordinary valid convolution. */
int npu_subsample2_run(const struct npu_conv c[2], const uint8_t input[64], uint8_t output[8])
{
    if (!geometry(c) || !input || !output) return 0;
    uint8_t hidden[32], padded[100], full[128];
    for (unsigned i = 0; i < 2; i++) {
        struct npu_conv stage = c[i];
        unsigned n = stage.width;
        stage.width = stage.height = n + 2;
        memset(padded, stage.input_zero, sizeof padded);
        for (unsigned ch = 0; ch < stage.inputs; ch++)
            for (unsigned y = 0; y < n; y++) {
                unsigned row = ch * stage.height + y + 1;
                memcpy(padded + row * stage.width + 1, input + (ch * n + y) * n, n);
            }
        if (!npu_conv_run(&stage, padded, full)) return 0;
        uint8_t *dest = i ? output : hidden;
        for (unsigned y = 0; y < n * stage.outputs; y += 2)
            for (unsigned x = 0; x < n; x += 2) *dest++ = full[y * n + x];
        input = hidden;
    }
    return 1;
}
