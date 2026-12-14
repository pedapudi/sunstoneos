/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include "cube.h"
#include "sunstone_app.h"
#include <stdlib.h>
#include <vulkan/vk_icd.h>
#include <string.h>

static const unsigned char *reference, *edge_masks;
static struct cube_result result;

uint64_t cube_now_us(void) { return ss_counter_ticks() / 24; }

void cube_pixels(unsigned frame, struct cube_frame *r, const unsigned char *bgra, size_t pitch)
{
    size_t base = (size_t)frame * CUBE_PIXELS;
    for (unsigned y = 0; y < CUBE_SIZE; ++y) {
        for (unsigned x = 0; x < CUBE_SIZE; ++x) {
            unsigned pixel = y * CUBE_SIZE + x;
            const unsigned char *expected = reference + (base + pixel) * 4;
            const unsigned char *actual = bgra + y * pitch + x * 4;
            if (!memcmp(expected, actual, 4)) continue;
            if (!r->interior_differences && !r->edge_differences) {
                r->first_pixel = pixel;
                memcpy(&r->expected, expected, 4);
                memcpy(&r->actual, actual, 4);
            }
            if (edge_masks[(base + pixel) / 8] & (1u << (pixel % 8))) ++r->edge_differences;
            else ++r->interior_differences;
        }
    }
    ss_progress();
}

void vulkan_cube_init(void);
void vulkan_cube_main(void);
void vulkan_cube_init(void)
{
    /* Give Mesa the stack block already reserved beside the guard by
     * the OS for the application, including its shader compiler calls. */
    ss_main_task(2, 2u << 20, SS_CORE(6));
}

/* The result's frame records make it larger than the OS's fixed 48-byte record. */
const uint32_t ss_result_bytes = sizeof(struct cube_result);

/* Read the whole file /input/<name> (host.py writes them) into heap memory: 0, or a negated errno value. */
static int load(const char *path, struct ss_span *span)
{
    uint64_t size = 0;
    int directory = 0;
    int rc = ss_file_stat(path, &size, &directory);
    if (rc) return rc;
    if (directory || !size) return -1;
    void *base = malloc((size_t)size);
    if (!base) return -2;
    const int fd = ss_file_open(path, SS_FILE_READ);
    if (fd < 0) return fd;
    const long got = ss_file_read(fd, 0, base, (size_t)size);
    (void)ss_file_close(fd);
    if (got != (long)size) return got < 0 ? (int)got : -1;
    *span = (struct ss_span){base, (size_t)size};
    return 0;
}

void vulkan_cube_main(void)
{
    static const char *const paths[5] = {"/input/cube.vert.spv", "/input/cube.frag.spv", "/input/matrices.bin",
                                         "/input/reference.bgra", "/input/edge-mask.bin"};
    struct ss_span s[5];
    if (ss_storage_files(1, 512) < 0) ss_fail(1);
    for (unsigned i = 0; i < 5; ++i)
        if (load(paths[i], &s[i])) ss_fail_value(1, i);
    if (ss_main_core() != 6 ||
        s[2].bytes != CUBE_FRAMES * 16 * sizeof(float) || s[3].bytes != CUBE_FRAMES * CUBE_PIXELS * 4 ||
        s[4].bytes != CUBE_FRAMES * CUBE_PIXELS / 8) ss_fail(1);
    for (unsigned i = 0; i < 2; ++i)
        if (s[i].bytes < 20 || (s[i].bytes & 3)) ss_fail(2);
    if (setenv("PVR_I_WANT_A_BROKEN_VULKAN_DRIVER", "1", 1)) ss_fail(4);
    while (!ss_clock_ready() || ss_throttled()) {
        if (ss_stop_requested()) ss_fail(3);
        ss_progress();
        ss_wait_until(cube_now_us() + 1000);
    }
    const struct cube_scene scene = {{s[0].base, s[1].base}, {s[0].bytes, s[1].bytes}, s[2].base};
    reference = s[3].base;
    edge_masks = s[4].base;
    cube_run(vk_icdGetInstanceProcAddr, &scene, &result);
    ss_finish(&result, sizeof(result));
}
