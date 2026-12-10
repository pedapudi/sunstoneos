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

/* A render target lives across frames, as drm/imagination keeps the render
 * context and a framebuffer's HWRT dataset and free lists until the
 * framebuffer changes (pvr_context.c, pvr_hwrt.c, pvr_free_list.c).
 *
 * BUILD makes the target from a package and renders its first frame. The
 * package (tools/gpu-vulkan.py package) starts package_lease, which the CPU
 * wrote. memory_lease is GPU-writable memory the CPU only reads; the render
 * path copies the package into it, maps each buffer there at its recorded GPU
 * address and takes the parameter-manager pages after the copy. Free lists
 * grow on request up to each list's maximum. PM pages use the rest of the
 * work range first, then additional GPU memory from the kernel ledger. A BUILD while a target exists releases that target first.
 * FRAME renders the next frame on the target: it writes the frame's commands
 * and kicks them; the leases must be the target's. RELEASE releases the
 * target's firmware objects and address space. CREATE builds an additional
 * target in a disjoint range of a work lease, keeping existing targets live.
 * FRAME and RELEASE select it by the two leases and work_offset. BUILD replaces
 * the default BUILD target. Both leases belong to the
 * context. job_us bounds each request from its admission to its end. */
enum gpu_render_operation { GPU_RENDER_BUILD, GPU_RENDER_FRAME, GPU_RENDER_RELEASE, GPU_RENDER_CREATE };
struct gpu_render_replay {
    uint16_t package_lease, memory_lease;
    uint32_t operation; /* enum gpu_render_operation */
    uint64_t package_bytes, job_us;
    /* FRAME diagnostic. Both waits see a CPU word initialized to 2. */
    uint32_t fence_probe; /* zero for normal operation, 2 for the control, 1 for the test */
    uint64_t work_offset, work_bytes; /* page-aligned; zero length means the rest of memory_lease */
};
/* result and detail are enum gpu_queue_result and enum gpu_queue_detail.
 * image is the address of the rendered image in the memory lease, readable
 * after OK; its rows are row_pitch bytes apart. frame counts the target's
 * frames from one; the timelines hold the values the firmware wrote for it:
 * the geometry timeline frame, the fragment timeline twice frame (one less at
 * the partial-render command). partial_renders is the firmware's
 * partial-render statistic of the session. */
struct gpu_render_result {
    uint16_t result, detail;
    uint32_t frame, geometry_timeline, fragment_timeline;
    /* From admission to the first kick (the build on BUILD, the commands on
     * FRAME), and from that kick to the worker's read of both timelines,
     * split at the last GPU interrupt before the read (UINT32_MAX when none). */
    uint32_t submit_us, kick_to_done_us, kick_to_irq_us, irq_to_read_us;
    uint32_t interrupts; /* GPU interrupts taken while the request ran */
    /* The release of the target's firmware objects and address space, and
     * the cleanup answers that an object was still busy. */
    uint32_t release_us, release_busy;
    /* The target's growth requests and the pages they added, both lists. */
    uint32_t grow_requests, grown_pages;
    /* CONTEXT_RESET_NOTIFICATIONs naming the render context while the request
     * ran, and the last one's reason << 24 | engine << 16 | job (low 16
     * bits), or the faulting address's low word for a page fault. */
    uint32_t resets, reset_value;
    int64_t partial_renders;
    uint64_t image;
    uint32_t width, height, row_pitch;
    /* Kick to CPU release of a pending diagnostic FENCE, both timelines at
     * release, and release to completion read. Zero when there was no release. */
    uint32_t fence_release_us, fence_geometry, fence_fragment, fence_resume_us;
    uint32_t fence_blocked; /* dependency cursor named this FENCE at CPU release */
};

/* Owner task only, after gpu_queue_context_create. Waits at most wait_ticks
 * for the result; TIMEOUT leaves the request running and the next call
 * collects its result. */
int gpu_render_replay(struct gpu_queue_context, const struct gpu_render_replay *, uint32_t wait_ticks,
                      struct gpu_render_result *);
#endif
