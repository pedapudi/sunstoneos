#ifndef SUNSTONE_NBG_IMAGE_H
#define SUNSTONE_NBG_IMAGE_H

#include <stdint.h>

/* A 2x2 or 3x3 maximum over a planar byte identity stream.
 * The kernel size is encoded in bit 29. No weights are fetched. */
static inline int nbg_image_maximum(uint32_t mode, uint32_t data, uint32_t options)
{
    return (mode & ~(1u << 29)) == 0x88100046 && (data & (1u << 26)) && (options & (1u << 15));
}

/* Ordinary and depthwise affine byte filter controls shared by the
 * SDK image evaluator and the loader's fused projection profile. */
static inline int nbg_image_byte_controls(const uint32_t *d, int fused, int planar, int scaled, int reduction)
{
    unsigned k = d[0] >> 2 & 15;
    unsigned border = ((d[2] & 7) != 0) | (((d[2] & 56) != 0) << 1);
    /* This profile extends the seven low tile-width bits with w28[31]. */
    unsigned tx = (d[4] >> 18 & 127) | ((d[28] >> 31) << 7), ty = d[4] >> 25;
    if (!tx || tx > (d[3] >> 6 & 8191) || !ty || ty > d[3] >> 19 ||
        !k || (!reduction && ((!planar && (k > 7 || !(k & 1))) || k != (d[8] >> 12 & 15))) ||
        (-d[2] & 7) > k/2 || (-(d[2] >> 3) & 7) > k/2 ||
        (d[4] >> 16 & 3) != border || (d[17] & 0x00ff0000) || d[18] >> 29 != border ||
        (d[18] >> 26 & 7) != 4u + scaled || d[19] >> 28 || (d[20] & 0xbc000000u) != (unsigned)fused << 27 ||
        d[22] >> 26 || (d[27] & ~(fused ? 0x0c200000u : 0x00200000u)) != (d[28] ? 0x03815000u : 0x15000u) ||
        (d[28] && d[28] != 0x1c && d[28] != 0x8000001c) || (d[31] & ~0x7800u) ||
        d[5] || d[6] || d[7] || d[9] || d[10]) return 0;
    if (!fused && (d[21] >> 26 || d[23] || d[35] != 0x07ffffff)) return 0;
    for (unsigned i = 32; i < 48; ++i)
        if (d[i] && i != 35 && !(fused && (i == 32 || i == 33 || i == 36 || i == 40))) return 0;
    /* Packed RGB input and grouped channels in the external pool. */
    return (d[24] == 2 || d[24] == 8 || d[24] == 15 || !(d[24] & 255)) &&
           (!(d[25] & 255) || (d[25] & 255) == 8 || (d[25] & 255) == 15);
}

static inline int nbg_image_filter_controls(const uint32_t *d, int fused, int planar)
{
    return nbg_image_byte_controls(d, fused, planar, 0, 0);
}

static inline int nbg_image_filter(const uint32_t *d, int fused)
{
    return nbg_image_filter_controls(d, fused, 0);
}

#endif
