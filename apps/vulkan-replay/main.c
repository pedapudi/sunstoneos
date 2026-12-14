/* SPDX-License-Identifier: MIT */
/* Replay one recorded Vulkan frame through the GPU render path and return the
 * image (README.md). */
#include "sunstone_app.h"
#include "gpu_render.h"
#include "../queue-add/program.h"
#include "FreeRTOS.h"
#include "task.h"
#include <stddef.h>
#include <string.h>

void vulkan_replay_main(void);
void vulkan_replay_init(void);
/* The package (tools/gpu-vulkan.py package) begins with this magic. */
static const char MAGIC[8] = {'S', 'S', 'V', 'K', 'R', 'P', '0', '1'};
/* The work memory holds the package copy and the 544 parameter-manager pages
 * of the recorded free lists, about 3.3 MiB; leases are whole 2 MiB blocks. */
#define MEMORY_BYTES (UINT64_C(4) << 20)
/* The whole replay, copy to completion, is a few milliseconds; the bound only
 * has to end a hung render before supervision does. */
#define REPLAY_US 200000u
#define IMAGE_BYTES (64u * 64u * 4u)

/* One BUILD and 99 FRAME requests on the same target, then its RELEASE: about
 * 1.7 s of frames at 60 Hz, enough for a per-frame time distribution. */
#define FRAMES 100u

struct replay_frame { uint32_t call_us, submit_us, kick_to_irq_us, irq_to_read_us, interrupts, resets; };
struct replay_result {
    uint32_t magic, version, result, detail;
    uint32_t frame, geometry_timeline, fragment_timeline, width;
    uint32_t height, row_pitch, partial_renders_low, partial_renders_high;
    uint32_t package_bytes, frames, identical_frames;  /* frames that returned OK; images equal to the first */
    uint32_t release_result, release_us, release_busy, grow_requests, grown_pages;
    uint32_t resets, reset_value;        /* all frames' reset notifications; the last one's fields */
    struct replay_frame frames_record[FRAMES];
    uint8_t image[IMAGE_BYTES];          /* the last frame's image */
    struct {
        uint32_t control_us, test_us, release_us, geometry, fragment, resume_us, blocked;
    } fence; /* emitted only for the two FENCE trials following BUILD */
};
_Static_assert(offsetof(struct replay_result, fence) == 88 + 24 * FRAMES + IMAGE_BYTES, "replay result");

/* The FENCE comparison's result (version 6) is the larger; the OS's fixed record holds 48 bytes. */
const uint32_t ss_result_bytes = sizeof(struct replay_result);

/* Read the whole file at path into memory, which must hold bytes; 0 or -1. */
static int read_input(const char *path, void *data, uint64_t bytes)
{
    const int fd = ss_file_open(path, SS_FILE_READ);
    if (fd < 0) return -1;
    const long got = ss_file_read(fd, 0, data, (size_t)bytes);
    (void)ss_file_close(fd);
    return got == (long)bytes ? 0 : -1;
}

void vulkan_replay_init(void)
{
    ss_main_task(2, 8192, SS_CORE(2));
}
void vulkan_replay_main(void)
{
    /* The package, /input/replay.bin, alone measures repeated frames. The file /input/fence holding the eight
     * bytes FENCE212 selects the FENCE comparison on the same package. */
    uint64_t bytes = 0, fence_bytes = 0;
    int directory = 0;
    char selector[8] = {0};
    if (ss_storage_files(1, 512) < 0 || ss_file_stat("/input/replay.bin", &bytes, &directory) || directory) ss_fail(1);
    const int fence = !ss_file_stat("/input/fence", &fence_bytes, &directory) && !directory && fence_bytes == 8 &&
        !read_input("/input/fence", selector, 8) && !memcmp(selector, "FENCE212", 8);
    if (fence_bytes && !fence) ss_fail(1);
    const unsigned frames = fence ? 3 : FRAMES;
    /* The CPU writes the package and the GPU may read it; the render path
     * copies it into memory only the GPU and the kernel write. */
    void *package, *memory;
    if (bytes < 64 ||
        ss_memory_acquire(bytes, SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_GPU_READ, &package) != SS_MEMORY_OK ||
        ss_memory_acquire(MEMORY_BYTES, SS_MEMORY_READ | SS_MEMORY_GPU_WRITE, &memory) != SS_MEMORY_OK) ss_fail(3);
    if (read_input("/input/replay.bin", package, bytes)) ss_fail(1);
    if (memcmp(package, MAGIC, sizeof(MAGIC))) ss_fail(2);
    ss_progress();
    const struct gpu_queue_context_config config = {.job_us = REPLAY_US, .program = &gpu_queue_program,
        .lease_count = 2, .lease = {{.address = (uintptr_t)package}, {.address = (uintptr_t)memory}}};
    struct gpu_queue_context context;
    struct gpu_queue_lease_info leases[2];
    if (gpu_queue_context_create(&config, 4000, &context, leases) != GPU_QUEUE_OK) ss_fail(4);
    ss_progress();
    struct gpu_render_replay request = {.package_lease = 0, .memory_lease = 1, .operation = GPU_RENDER_BUILD,
        .package_bytes = bytes, .job_us = REPLAY_US};
    uint64_t frequency;
    __asm__ volatile("mrs %0,cntfrq_el0" : "=r"(frequency));
    static struct replay_result result;
    static uint8_t first[IMAGE_BYTES];
    result = (struct replay_result){.magic = UINT32_C(0x5052564b), .version = fence ? 6 : 5, .package_bytes = (uint32_t)bytes};
    struct gpu_render_result out = {0};
    for (unsigned f = 0; f < frames; ++f) {
        uint64_t began, ended;
        __asm__ volatile("isb\n mrs %0,cntvct_el0" : "=r"(began)::"memory");
        request.fence_probe = !fence || !f ? 0 : f == 1 ? 2 : 1;
        const int r = gpu_render_replay(context, &request, 500, &out);
        __asm__ volatile("isb\n mrs %0,cntvct_el0" : "=r"(ended)::"memory");
        result.result = (uint32_t)r; result.detail = out.detail; result.frame = out.frame;
        result.geometry_timeline = out.geometry_timeline; result.fragment_timeline = out.fragment_timeline;
        result.width = out.width; result.height = out.height; result.row_pitch = out.row_pitch;
        result.partial_renders_low = (uint32_t)out.partial_renders;
        result.partial_renders_high = (uint32_t)((uint64_t)out.partial_renders >> 32);
        result.grow_requests = out.grow_requests; result.grown_pages = out.grown_pages;
        result.frames_record[f] = (struct replay_frame){.call_us = (uint32_t)((ended - began) * 1000000u / frequency),
            .submit_us = out.submit_us, .kick_to_irq_us = out.kick_to_irq_us, .irq_to_read_us = out.irq_to_read_us,
            .interrupts = out.interrupts, .resets = out.resets};
        if (fence && f == 1) result.fence.control_us = out.kick_to_done_us;
        if (fence && f == 2) {
            result.fence.test_us = out.kick_to_done_us;
            result.fence.release_us = out.fence_release_us;
            result.fence.geometry = out.fence_geometry;
            result.fence.fragment = out.fence_fragment;
            result.fence.resume_us = out.fence_resume_us;
            result.fence.blocked = out.fence_blocked;
        }
        result.resets += out.resets;
        if (out.resets) result.reset_value = out.reset_value;
        if (r != GPU_QUEUE_OK || out.width != 64 || out.height != 64 || out.row_pitch < 256) break;
        for (unsigned y = 0; y < 64; ++y)
            memcpy(result.image + 256 * y, (const uint8_t *)(uintptr_t)out.image + (uint64_t)out.row_pitch * y, 256);
        if (!f) memcpy(first, result.image, IMAGE_BYTES);
        ++result.frames;
        result.identical_frames += !memcmp(first, result.image, IMAGE_BYTES);
        request.operation = GPU_RENDER_FRAME;
        if (!(f % 16)) ss_progress();
    }
    if (result.frames == frames) {
        request.operation = GPU_RENDER_RELEASE;
        request.fence_probe = 0;
        struct gpu_render_result released = {0};
        result.release_result = (uint32_t)gpu_render_replay(context, &request, 500, &released);
        result.resets += released.resets;
        if (released.resets) result.reset_value = released.reset_value;
        result.release_us = released.release_us; result.release_busy = released.release_busy;
    }
    ss_progress();
    if (gpu_queue_close(context, 4000) != GPU_QUEUE_OK) ss_fail(5);
    ss_finish(&result, fence ? sizeof(result) : offsetof(struct replay_result, fence));
}
