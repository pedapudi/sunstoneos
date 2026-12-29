#include "subsample2.h"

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
        struct npu_conv stage = c[i];
        if ((stage.kernel && stage.kernel != 3) || stage.pad || stage.stride > 1 ||
            stage.groups > 1 || stage.inputs > 4 || stage.outputs > 8 || stage.width < 3 || stage.height < 3) return 0;
        stage.pad = 1;
        stage.stride = 2;
        uint32_t *d = descriptors + i * 48, end;
        uint32_t size = npu_conv_lower(&stage, d, coeff + used, capacity - used, &end);
        if (!size) return 0;
        ranges[2*i] = used;
        ranges[2*i+1] = size;
        used += size;
        unsigned w = (stage.width + 1) / 2, h = (stage.height + 1) / 2;
        d[2] |= 1u << 24; /* ReLU */

        /* Keep the whole intermediate below the image cache. Both
         * stages use the same kernel cache. Only the input is cached. */
        if (!i) {
            ring = (w * h * c[i].outputs + 255) & ~255u;
            if (end + ring > 512 * 1024) return 0;
            for (unsigned j = 11; j <= 14; j++) d[j] += ring;
            *sram = d[12];
            d[18] |= ring / 64;
            d[19] &= 1u << 26;
        } else {
            d[8] &= ~1u;
            d[11] = descriptors[11];
            d[12] = descriptors[12];
            d[13] = d[14] = 0;
            d[19] = 0x03ffffff | ((w*h % 64 == 0) << 27);
            d[20] |= ring / 64;
            d[21] = 0;
            d[31] = 15 << 11;
        }
    }
    return ring;
}
