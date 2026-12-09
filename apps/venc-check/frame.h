#ifndef VENC_CHECK_FRAME_H
#define VENC_CHECK_FRAME_H
/* The synthetic 640 by 480 NV12 picture that venc-check generates on the board, and that apps/venc-check/host.py generates
 * again, from the same integer formulas, to compare the decoded JPEG with. It has smooth ramps, 32-pixel steps and a
 * radial texture, so that it exercises every quantiser band. Y is the luminance plane (stride 640), then the interleaved
 * Cb,Cr plane at half the height. All arithmetic is unsigned integer, so no rounding differs between the two. */
#include <stdint.h>
#define VENC_CHECK_WIDTH 640u
#define VENC_CHECK_HEIGHT 480u
#define VENC_CHECK_FRAME_BYTES (VENC_CHECK_WIDTH * VENC_CHECK_HEIGHT * 3u / 2u)
static inline uint8_t venc_check_y(uint32_t x, uint32_t y)
{
    return (uint8_t)(24u + (x >> 3) + (y >> 4) + 32u * (((x >> 5) ^ (y >> 5)) & 1u) + (((x * x + y * y) >> 12) & 15u));
}
static inline uint8_t venc_check_cb(uint32_t cx, uint32_t cy)
{
    (void)cy;
    return (uint8_t)(64u + (cx >> 1));
}
static inline uint8_t venc_check_cr(uint32_t cx, uint32_t cy)
{
    return (uint8_t)(96u + (cy >> 1) + 32u * (((cx >> 4) ^ (cy >> 4)) & 1u));
}
/* The textured variant: the same picture plus noise from a hash of the sample's position (about 16 levels in luma, 8 in chroma),
 * so that every coefficient position of every block carries energy and the quantiser's rounding at each is exercised. */
static inline uint32_t venc_check_hash(uint32_t x, uint32_t y)
{
    uint32_t h = x * 2654435761u ^ y * 2246822519u;
    h ^= h >> 13;
    h *= 3266489917u;
    h ^= h >> 16;
    return h;
}
static inline void venc_check_fill_textured(uint8_t *frame)
{
    for (uint32_t y = 0; y < VENC_CHECK_HEIGHT; ++y)
        for (uint32_t x = 0; x < VENC_CHECK_WIDTH; ++x)
            frame[y * VENC_CHECK_WIDTH + x] = (uint8_t)(venc_check_y(x, y) + (venc_check_hash(x, y) & 31u) - 16u);
    uint8_t *uv = frame + VENC_CHECK_WIDTH * VENC_CHECK_HEIGHT;
    for (uint32_t cy = 0; cy < VENC_CHECK_HEIGHT / 2u; ++cy)
        for (uint32_t cx = 0; cx < VENC_CHECK_WIDTH / 2u; ++cx) {
            const uint32_t h = venc_check_hash(cx + 1000u, cy + 1000u);
            uv[cy * VENC_CHECK_WIDTH + 2u * cx] = (uint8_t)(venc_check_cb(cx, cy) + (h & 15u) - 8u);
            uv[cy * VENC_CHECK_WIDTH + 2u * cx + 1u] = (uint8_t)(venc_check_cr(cx, cy) + ((h >> 8) & 15u) - 8u);
        }
}
static inline void venc_check_fill(uint8_t *frame)
{
    for (uint32_t y = 0; y < VENC_CHECK_HEIGHT; ++y)
        for (uint32_t x = 0; x < VENC_CHECK_WIDTH; ++x) frame[y * VENC_CHECK_WIDTH + x] = venc_check_y(x, y);
    uint8_t *uv = frame + VENC_CHECK_WIDTH * VENC_CHECK_HEIGHT;
    for (uint32_t cy = 0; cy < VENC_CHECK_HEIGHT / 2u; ++cy)
        for (uint32_t cx = 0; cx < VENC_CHECK_WIDTH / 2u; ++cx) {
            uv[cy * VENC_CHECK_WIDTH + 2u * cx] = venc_check_cb(cx, cy);
            uv[cy * VENC_CHECK_WIDTH + 2u * cx + 1u] = venc_check_cr(cx, cy);
        }
}
#endif
