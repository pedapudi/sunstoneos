#include "subsample2.h"

uint32_t npu_subsample2_lower(const struct npu_conv c[2], uint32_t descriptors[96],
                              uint8_t *coeff, uint32_t capacity, uint32_t ranges[4], uint32_t *sram)
{
    if (!c || !descriptors || !coeff || !ranges || !sram ||
        c[1].width != (c[0].width + 1) / 2 || c[1].height != (c[0].height + 1) / 2 ||
        c[1].inputs != c[0].outputs || c[0].channel_scale || c[1].channel_scale ||
        c[0].output_zero || c[1].input_zero || c[1].output_zero ||
        c[0].output_scale != c[1].input_scale) return 0;

    uint32_t used = 0;
    for (unsigned i = 0; i < 2; i++) {
        struct npu_conv stage = c[i];
        if ((stage.kernel && stage.kernel != 3) || stage.pad || stage.stride > 1 ||
            stage.groups > 1 || stage.width < 3 || stage.height < 3) return 0;
        stage.pad = 1;
        stage.stride = 2;
        uint32_t *d = descriptors + i * 48, end;
        uint32_t size = npu_conv_lower(&stage, d, coeff + used, capacity - used, &end);
        if (!size) return 0;
        ranges[2*i] = used;
        ranges[2*i+1] = size;
        used += size;
        d[2] |= 1u << 24; /* ReLU */
    }

    return npu_conv_pair(descriptors, sram);
}

uint32_t npu_conv_pair(uint32_t descriptors[96], uint32_t *sram)
{
    /* The second input's aligned image allocation becomes the ring.
     * Follow it with the first image and space for the larger kernel bank. */
    uint32_t *a = descriptors, *b = descriptors + 48;
    uint32_t ring = b[14] - b[13], cache = a[12] - a[11];
    if (cache < b[12] - b[11]) cache = b[12] - b[11];
    a[13] += ring;
    a[14] += ring;
    a[11] = b[11] = a[14];
    a[12] = b[12] = *sram = a[14] + cache;
    if (*sram > 512 * 1024) return 0;

    a[18] |= ring / 64;
    a[19] &= 1u << 26;
    b[8] &= ~1u;
    b[13] = b[14] = 0;
    b[19] &= ~(1u << 26);
    b[20] |= ring / 64;
    b[21] = 0;
    b[31] = 15 << 11;
    return ring;
}
