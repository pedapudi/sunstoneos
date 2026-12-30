#include "subsample2.h"
#include "nbg_pointwise.h"

uint32_t npu_subsample2_lower(const struct npu_conv c[2], uint32_t descriptors[96],
                              uint8_t *coeff, uint32_t capacity, uint32_t ranges[4], uint32_t *sram)
{
    if (!c || !descriptors || !coeff || !ranges || !sram ||
        c[1].width != (c[0].width + 1) / 2 || c[1].height != (c[0].height + 1) / 2 ||
        c[1].inputs != c[0].outputs || c[0].channel_scale || c[1].channel_scale ||
        c[0].accumulator || c[1].accumulator || c[0].output_zero || c[1].input_zero || c[1].output_zero ||
        c[0].output_scale != c[1].input_scale) return 0;

    uint32_t used = 0;
    for (unsigned i = 0; i < 2; i++) {
        struct npu_conv stage = c[i];
        if ((stage.kernel && stage.kernel != 3) || stage.stride > 1 ||
            stage.pads.top || stage.pads.left || stage.pads.bottom || stage.pads.right ||
            stage.groups > 1 || stage.width < 3 || stage.height < 3) return 0;
        stage.pads = (struct npu_conv_pads){1,1,1,1};
        stage.stride = 2;
        uint32_t *d = descriptors + i * 48, end;
        uint32_t size = npu_conv_lower(&stage, d, coeff + used, capacity - used, &end, NULL);
        if (!size) return 0;
        ranges[2*i] = used;
        ranges[2*i+1] = size;
        used += size;
        d[2] |= 1u << 24; /* ReLU */
    }

    return npu_conv_link(descriptors, c[1].width * c[1].height * c[1].inputs, 0, 512 * 1024, sram);
}

uint32_t npu_conv_link(uint32_t descriptors[96], uint32_t bytes, int high,
                       uint32_t limit, uint32_t *sram)
{
    /* A full image survives until its sole consumer runs. Place the
     * two live images at opposite ends so the next one can change size.
     * The first producer instead caches its external input above the ring. */
    uint32_t *a = descriptors, *b = descriptors + 48;
    /* A refilled external cache can be much smaller than the live tensor. */
    const uint32_t base = 96*1024;
    if (!bytes || limit < base || bytes > limit - base) return 0;
    uint32_t ring = (bytes + 255) & ~255u, producer = a[12] - a[11], consumer = b[12] - b[11];
    uint32_t cache = producer > consumer ? producer : consumer;
    uint32_t input = (a[20] & 0x03ffffff) * 64;
    uint32_t start = base + (high ? input : ring);
    if (!input && a[14]) {
        a[13] += ring;
        a[14] += ring;
        /* For ordinary vision filters, reserve two input tiles during
         * refill if the full external image would crowd out the ring.
         * Keep depthwise and the ReLU subsampler on their full caches. */
        if (a[14] + cache > limit && !(a[22] & (1u << 17)) && !(a[2] & (1u << 24))) {
            uint32_t halo = ((a[0] >> 2) & 15) - 1 + (npu_conv_max_pool(a) == 3);
            uint32_t area = ((a[4] >> 18 & 127) + halo) * ((a[4] >> 25) + halo);
            uint32_t bytes = 2 * ((area + 15) & ~15u) * (a[0] >> 6 & 16383);
            a[14] = a[13] + ((bytes + 255) & ~255u);
        }
        start = a[14];
    }
    /* After the producer finishes, its high input ring is dead. The
     * consumer's filter cache can extend into those addresses. */
    if (start + cache + (high ? ring : input) <= limit) {
        producer = consumer = cache;
    } else if (high || start + producer + input > limit || start + consumer > limit) return 0;
    if (a[12]) {
        a[11] = start;
        a[12] = start + producer;
    }
    if (b[12]) { /* A coefficient-free consumer has no filter cache. */
        b[11] = start;
        b[12] = start + consumer;
    }
    *sram = input ? limit : start + cache;

    a[18] |= ring / 64;
    a[19] &= 1u << 26;
    /* A linked secondary already owns the ring. The primary still refills. */
    if (b[33] <= 1) nbg_link_primary(b, ring);
    return ring;
}
