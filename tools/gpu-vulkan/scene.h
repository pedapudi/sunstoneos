/* The first-milestone scene: one triangle with one colour per vertex on a
 * cleared 64 x 64 R8G8B8A8 image (docs/designs/gpu-graphics.md).
 *
 * Vertex positions are window coordinates on a 1/16-pixel grid, which every
 * Vulkan implementation represents exactly (the specification requires at
 * least 4 subpixel bits), so the board and the reference rasterize the same
 * edges. Colours are multiples of 1/255. */
#ifndef GPU_VULKAN_SCENE_H
#define GPU_VULKAN_SCENE_H
#define SCENE_SIZE 64
static const float scene_window[3][2] = {{6.25f, 5.125f}, {58.1875f, 18.6875f}, {20.625f, 59.375f}};
static const float scene_colour[3][4] = {{1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}};
static const float scene_clear[4] = {32 / 255.0f, 128 / 255.0f, 192 / 255.0f, 1};
/* Clip-space position of vertex i: x and y from window coordinates with
 * y down, as Vulkan's viewport transform maps them. */
/* Before the render, word i of the image holds SCENE_MARK | i. A complete
 * render pass overwrites every word, so a word that still holds its mark after
 * a replay was never written. */
#define SCENE_MARK 0x5a000000u
static inline float scene_clip(unsigned i, unsigned axis)
{ return scene_window[i][axis] * (2.0f / SCENE_SIZE) - 1.0f; }
#endif
