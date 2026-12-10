/* SPDX-License-Identifier: MIT */
/* Replay one recorded Vulkan frame through the GPU render path and return the
 * image (README.md). */
#include "sunstone_app.h"
#include "gpu_render.h"
#include "../queue-add/program.h"
#include "FreeRTOS.h"
#include "task.h"
#include <string.h>

void vulkan_replay_main(const struct ss_grant *grant);
void vulkan_replay_init(void);
#define REGION_PACKAGE 0u
/* The package (tools/gpu-vulkan.py package) begins with this magic. */
static const char MAGIC[8] = {'S', 'S', 'V', 'K', 'R', 'P', '0', '1'};
/* The work memory holds the package copy and the 544 parameter-manager pages
 * of the recorded free lists, about 3.3 MiB; leases are whole 2 MiB blocks. */
#define MEMORY_BYTES (UINT64_C(4) << 20)
/* The whole replay, copy to completion, is a few milliseconds; the bound only
 * has to end a hung render before supervision does. */
#define REPLAY_US 200000u
#define IMAGE_BYTES (64u * 64u * 4u)

/* Three frames: the first on objects built since boot, the second on objects
 * built again after the first frame's release, the third to show that the
 * cycle repeats. */
#define FRAMES 3u

struct replay_frame {
    uint32_t elapsed_us, kick_to_done_us, kick_to_irq_us, irq_to_read_us, release_us, release_busy, interrupts;
};
struct replay_result {
    uint32_t magic, version, result, detail;
    uint32_t geometry_timeline, fragment_timeline, width, height;
    uint32_t row_pitch, partial_renders_low, partial_renders_high, package_bytes;
    uint32_t frames, identical_frames;   /* replays that returned OK; their images equal to the first */
    struct replay_frame frame[FRAMES];
    uint8_t image[IMAGE_BYTES];          /* the last frame's image */
};
_Static_assert(sizeof(struct replay_result) == 56 + 28 * FRAMES + IMAGE_BYTES, "replay result");

void vulkan_replay_init(void)
{
    ss_main_task(2, 8192, SS_CORE(2));
}
void vulkan_replay_main(const struct ss_grant *grant)
{
    if (grant->region_count != 1) ss_fail(1);
    const uint64_t bytes = grant->regions[REGION_PACKAGE].bytes;
    const void *input = grant->regions[REGION_PACKAGE].base;
    if (bytes < 64 || memcmp(input, MAGIC, sizeof(MAGIC))) ss_fail(2);
    /* The CPU writes the package and the GPU may read it; the render path
     * copies it into memory only the GPU and the kernel write. */
    void *package, *memory;
    if (ss_memory_acquire(bytes, SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_GPU_READ, &package) != SS_MEMORY_OK ||
        ss_memory_acquire(MEMORY_BYTES, SS_MEMORY_READ | SS_MEMORY_GPU_WRITE, &memory) != SS_MEMORY_OK) ss_fail(3);
    memcpy(package, input, bytes);
    ss_progress();
    const struct gpu_queue_context_config config = {.job_us = REPLAY_US, .program = &gpu_queue_program,
        .lease_count = 2, .lease = {{.address = (uintptr_t)package}, {.address = (uintptr_t)memory}}};
    struct gpu_queue_context context;
    struct gpu_queue_lease_info leases[2];
    if (gpu_queue_context_create(&config, 4000, &context, leases) != GPU_QUEUE_OK) ss_fail(4);
    ss_progress();
    const struct gpu_render_replay request = {.package_lease = 0, .memory_lease = 1, .package_bytes = bytes,
        .job_us = REPLAY_US};
    uint64_t frequency;
    __asm__ volatile("mrs %0,cntfrq_el0" : "=r"(frequency));
    static struct replay_result result;
    static uint8_t first[IMAGE_BYTES];
    result = (struct replay_result){.magic = UINT32_C(0x5052564b), .version = 4, .package_bytes = (uint32_t)bytes};
    for (unsigned f = 0; f < FRAMES; ++f) {
        struct gpu_render_result out = {0};
        uint64_t began, ended;
        __asm__ volatile("isb\n mrs %0,cntvct_el0" : "=r"(began)::"memory");
        const int r = gpu_render_replay(context, &request, 500, &out);
        __asm__ volatile("isb\n mrs %0,cntvct_el0" : "=r"(ended)::"memory");
        ss_progress();
        result.result = (uint32_t)r; result.detail = out.detail;
        result.geometry_timeline = out.geometry_timeline; result.fragment_timeline = out.fragment_timeline;
        result.width = out.width; result.height = out.height; result.row_pitch = out.row_pitch;
        result.partial_renders_low = (uint32_t)out.partial_renders;
        result.partial_renders_high = (uint32_t)((uint64_t)out.partial_renders >> 32);
        result.frame[f] = (struct replay_frame){.elapsed_us = (uint32_t)((ended - began) * 1000000u / frequency),
            .kick_to_done_us = out.kick_to_done_us, .kick_to_irq_us = out.kick_to_irq_us,
            .irq_to_read_us = out.irq_to_read_us, .release_us = out.release_us,
            .release_busy = out.release_busy, .interrupts = out.interrupts};
        if (r != GPU_QUEUE_OK || out.width != 64 || out.height != 64 || out.row_pitch < 256) break;
        /* The next frame's copy of the package marks the image again, so an
         * equal image is that frame's own rendering. */
        for (unsigned y = 0; y < 64; ++y)
            memcpy(result.image + 256 * y, (const uint8_t *)(uintptr_t)out.image + (uint64_t)out.row_pitch * y, 256);
        if (!f) memcpy(first, result.image, IMAGE_BYTES);
        ++result.frames;
        result.identical_frames += !memcmp(first, result.image, IMAGE_BYTES);
    }
    if (gpu_queue_close(context, 4000) != GPU_QUEUE_OK) ss_fail(5);
    ss_finish(&result, sizeof(result));
}
