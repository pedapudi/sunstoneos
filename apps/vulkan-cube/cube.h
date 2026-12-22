#ifndef SUNSTONE_VULKAN_CUBE_H
#define SUNSTONE_VULKAN_CUBE_H

#include <vulkan/vulkan.h>
#include <stddef.h>

enum { CUBE_SIZE = 64, CUBE_FRAMES = 60, CUBE_PIXELS = CUBE_SIZE * CUBE_SIZE };
struct cube_scene {
    const uint32_t *shaders[2];
    size_t shader_bytes[2];
    const float (*matrix)[16];
    uint32_t queues, rotations;
    void (*draw_window)(unsigned pair, int begin);
};
struct cube_frame {
    uint32_t submit_us, interior_differences, edge_differences;
    uint32_t first_pixel, expected, actual;
};
struct cube_result {
    uint32_t magic, version, frames, failure_line;
    int32_t vk_result;
    uint32_t compile_us, driver_version;
    char device[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
    struct cube_frame frame[CUBE_FRAMES];
    uint32_t queues, first_pending;
};
#define CUBE_MAGIC 0x45425543u

/* The host reference and board image provide the clock and read both linear
 * colour attachments after both fences in each pair signal. */
uint64_t cube_now_us(void);
void cube_pixels(unsigned frame, struct cube_frame *, const unsigned char *bgra, size_t pitch);
void cube_run(PFN_vkGetInstanceProcAddr, const struct cube_scene *, struct cube_result *);
#endif
