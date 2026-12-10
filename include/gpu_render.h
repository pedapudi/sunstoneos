#ifndef SUNSTONE_GPU_RENDER_H
#define SUNSTONE_GPU_RENDER_H
/* The GPU render path: the application interface for one recorded Vulkan
 * frame (docs/designs/gpu-graphics.md, "The board stage needs a render path").
 *
 * The render path runs beside the compute queue on the device that the
 * application's compute context opened (include/gpu_queue.h). It builds a
 * second GPU address space with the frame's buffers at their recorded GPU
 * addresses, the render context, HWRT dataset and free lists that the
 * recording names, and submits the geometry, partial-render and fragment
 * commands. Plain C, shared by the OS and applications. */
#include "gpu_queue.h"

/* The package (tools/gpu-vulkan.py package) starts the first lease, which the
 * CPU wrote. The second lease is GPU-writable memory the CPU only reads; the
 * render path copies the package into it, maps each buffer there at its
 * recorded GPU address and takes the parameter-manager pages after it. Both
 * leases belong to the context. job_us bounds the replay from the request to
 * both completion timelines. */
struct gpu_render_replay {
    uint16_t package_lease, memory_lease;
    uint32_t reserved;
    uint64_t package_bytes, job_us;
};
/* result and detail are enum gpu_queue_result and enum gpu_queue_detail.
 * image is the address of the rendered image in the memory lease, readable
 * after OK; its rows are row_pitch bytes apart. The timelines hold the values
 * the firmware wrote: the geometry timeline one, the fragment timeline two
 * (one at the partial-render command, two at the fragment command).
 * partial_renders is the firmware's partial-render statistic of the session.
 * kick_to_done_us spans the combined kick to the observed timelines. */
struct gpu_render_result {
    uint16_t result, detail;
    uint32_t geometry_timeline, fragment_timeline;
    /* From the first kick to the worker's read of both timelines, split at
     * the last GPU interrupt before that read (UINT32_MAX when none). */
    uint32_t kick_to_done_us, kick_to_irq_us, irq_to_read_us;
    int64_t partial_renders;
    uint64_t image;
    uint32_t width, height, row_pitch;
    uint32_t interrupts; /* GPU interrupts taken while the replay ran */
    /* From the read of both timelines to the release of the frame's
     * firmware objects and address space. */
    uint32_t release_us;
    uint32_t release_busy; /* cleanup answers that the object was still busy */
};

/* Owner task only, after gpu_queue_context_create, once per boot: the render
 * objects stay with the firmware until the device stops, so a second frame
 * needs the cleanup commands drm/imagination issues on destruction. Waits at
 * most wait_ticks for the result; TIMEOUT leaves the replay running. */
int gpu_render_replay(struct gpu_queue_context, const struct gpu_render_replay *, uint32_t wait_ticks,
                      struct gpu_render_result *);
#endif
