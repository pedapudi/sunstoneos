#include "subsample2.h"

#include <string.h>

uint32_t npu_subsample2_lower(const struct npu_conv c[2], uint32_t descriptors[96],
                              uint8_t *coeff, uint32_t capacity, uint32_t ranges[4], uint32_t *sram)
{
    if (!c || !descriptors || !coeff || !ranges || !sram ||
        c[1].width != (c[0].width + 1) / 2 || c[1].height != (c[0].height + 1) / 2 ||
        c[1].inputs != c[0].outputs || c[0].channel_scale || c[1].channel_scale ||
        c[0].output_zero || c[1].input_zero || c[1].output_zero ||
        c[0].output_scale != c[1].input_scale) return 0;

    uint32_t used = 0, ring = 0;
    for (unsigned i = 0; i < 2; i++) {
        struct npu_conv_code code;
        if (!npu_conv_lower(c + i, &code) || code.coeff_bytes > capacity - used) return 0;
        uint32_t *d = descriptors + i * 48;
        memcpy(d, code.descriptor, sizeof code.descriptor);
        memcpy(coeff + used, code.coeff, code.coeff_bytes);
        ranges[2*i] = used;
        ranges[2*i+1] = code.coeff_bytes;
        used += code.coeff_bytes;

        /* A one-cell halo and first-pixel pooling select every second
         * result. Round the pre-pooling extent up to complete pairs. */
        unsigned w = (c[i].width + 1) / 2, h = (c[i].height + 1) / 2;
        if (2*w >= 8192 || 2*h >= 8192) return 0;
        d[2] |= 1u << 24 | 7 << 3 | 7; /* ReLU and signed offsets (-1,-1) */
        d[3] = 2*h << 19 | 2*w << 6 | 8;
        d[4] = npu_conv_tile(2*w, 2*h) | 3 << 16 | 1 << 14 | c[i].outputs;
        d[8] = w * h << 16 | 3 << 12 | (i ? 4 : 5);
        d[17] = (d[17] & 0xff000000) | w;
        d[18] |= 3u << 29;
        d[20] = 1u << 30;
        d[26] = (d[26] & 0xffff) | ((w * h) & 0xffff0000);

        /* Keep the whole intermediate below the image cache. Both
         * stages use the same kernel cache. Only the input is cached. */
        if (!i) {
            ring = (w * h * c[i].outputs + 255) & ~255u;
            if (code.sram_bytes + ring > 512 * 1024) return 0;
            for (unsigned j = 11; j <= 14; j++) d[j] += ring;
            *sram = d[12];
            d[18] |= ring / 64;
            d[19] &= 1u << 26;
        } else {
            d[11] = descriptors[11];
            d[12] = descriptors[12];
            d[13] = d[14] = 0;
            d[19] = 0x03ffffff | ((w*h*c[i].outputs % 64 == 0) << 27);
            d[20] |= ring / 64;
            d[21] = 0;
            d[31] = 15 << 11;
        }
    }
    return ring;
}
