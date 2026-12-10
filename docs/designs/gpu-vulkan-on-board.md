# Design: Mesa's PowerVR Vulkan driver on the board

Status: **proposed**; nothing below is implemented. The board replays one recorded Vulkan frame through the OS render path ([gpu-graphics.md](gpu-graphics.md)); this design runs the Vulkan driver itself in an application, so the application records and submits its frames live.

Readers are assumed to know Vulkan, the Rogue job model and [gpu-graphics.md](gpu-graphics.md). Mesa paths are relative to `src/` at the pinned revision `86c7176d` (`tools/gpu-conformance.py`, MIT licence). Host figures come from that revision's release build in `~/.cache/sunstoneos/build/gpu-vulkan/`.

## Mesa splits the driver at `struct pvr_winsys_ops`

The device-independent driver (`imagination/vulkan/pvr_*.c`) builds command streams, firmware stream records, PDS and USC programs, HWRT dataset arguments and free-list parameters. It reaches the kernel only through the 27 operations of `struct pvr_winsys_ops` (`imagination/vulkan/winsys/pvr_winsys.h:358-453`). `pvr_winsys_create` (`imagination/vulkan/winsys/pvr_winsys.c:51`) picks the DRM implementation (`imagination/vulkan/winsys/powervr/`, 2,476 lines), which turns each operation into a drm/imagination ioctl. Synchronisation is a separate interface, `struct vk_sync_type` (`vulkan/runtime/vk_sync.h`), which the DRM winsys fills with DRM syncobjs (`imagination/vulkan/winsys/powervr/pvr_drm.c:706`, `vulkan/runtime/vk_drm_syncobj.c`). File names in the table below are in `imagination/vulkan/winsys/powervr/`.

The SunstoneOS winsys replaces `winsys/powervr/` and runs in the application at EL0. Each operation becomes a call to the GPU service, which runs at EL1, as `gpu_render_replay` does today.

| Winsys operation (DRM ioctl) | SunstoneOS driver call | Gap |
| --- | --- | --- |
| `device_info_init`, `get_heaps_info` (`DEV_QUERY` GPU, runtime, quirks, enhancements, heaps, static data areas; `pvr_drm.c:276-555`) | constants of the one firmware image: `PVR_FW_A733_BVNC`, the firmware's runtime configuration, drm/imagination's heap layout | static data areas (EOT, fence, VDM sync, YUV CSC programs) are not built yet |
| `buffer_create`, `buffer_destroy` (`CREATE_BO`, `DESTROY_BO`; `pvr_drm_bo.c`) | pages from the unified ledger (`ss_memory_acquire`, which works in 2 MiB blocks) | a page-granular allocator for GPU buffers, and release of GPU memory before the session ends; today GPU memory lives until the session ends |
| `buffer_map`, `buffer_unmap` (`GET_BO_MMAP_OFFSET`, `mmap`) | none: ledger memory is mapped in the application at its physical address | none |
| `heap_alloc`, `heap_free` | in the winsys, as in Linux (`winsys/pvr_winsys_helper.c`) | none |
| `vma_map`, `vma_unmap` (`VM_MAP`, `VM_UNMAP`) | page-table edit in the context's address space (`drivers/gpu/pvr_gpu_vm.c`, `platform/a733/gpu_vm_memory.c`), then the MMU flush before the next kick (`pvr_gpu_service_mmu_flush`) | `pvr_gpu_vm_build` builds whole tables from a mapping list; incremental map and unmap of one range are missing |
| `free_list_create`, `free_list_destroy` (`CREATE_FREE_LIST`) | `pvr_replay_free_list`, growth by `pvr_replay_grow`, release by CLEANUP (`drivers/gpu/pvr_replay.c`, `platform/a733/gpu_render.c`) | firmware-object memory: see below |
| `render_target_dataset_create`, `_destroy` (`CREATE_HWRT_DATASET`) | `pvr_replay_hwrt` takes the same arguments | the same |
| `render_ctx_create`, `render_ctx_destroy` (`CREATE_CONTEXT` render) | `pvr_render_context_build` and two client rings (`pvr_cccb_init`); CLEANUP of both contexts | the same |
| `render_submit` (`SUBMIT_JOBS`: geometry, partial render, fragment; `pvr_drm_job_render.c:470-630`) | the frame path of `gpu_render.c`: `pvr_cccb_try_kick_pair`, `pvr_cccb_try_kick` | decoding of the firmware stream records into commands (`pvr_stream_process` in drm/imagination; today done in Python by `tools/gpu-vulkan.py`), and FENCE and UPDATE commands built from the submit's waits and signals |
| `compute_ctx_create`, `compute_submit` (`pvr_drm_job_compute.c`) | `pvr_compute_context_build` and the compute queue's ring (`drivers/gpu/pvr_compute_context.c`, `pvr_compute_queue.c`) | the queue takes `gpu_queue_job` records; a path for streams that Mesa builds is missing |
| `transfer_ctx_create`, `transfer_submit` (`pvr_drm_job_transfer.c`) | none | transfer contexts and their commands (drm/imagination's transfer-fragment context, `pvr_context.c`) |
| `null_job_submit` (`pvr_drm_job_null.c`) | CPU-side: wait, then signal | none |
| `buffer_create_from_fd`, `buffer_get_fd` (dma-buf) | not offered: one application per image | none |

**Firmware context lifetime.** Each create operation allocates firmware objects and each destroy releases them with CLEANUP commands waited on through their return, as `gpu_render.c` does for its one target. The objects then live from create to destroy, across frames. The render path currently holds one target's objects in two pages that are mapped into the firmware's address space once, at OPEN. The winsys needs a firmware-object heap with any number of contexts, datasets and free lists, which means mapping into the firmware's address space after OPEN. Firmware events must also reach their owner by identity: the growth requests and context-reset notifications that `gpu_render.c` now takes for its target must be routed to whichever free list or context they name.

**Synchronisation.** The winsys defines one `vk_sync_type` with `VK_SYNC_FEATURE_TIMELINE`, `GPU_WAIT`, `CPU_WAIT` and `WAIT_BEFORE_SIGNAL`. A sync is a value on a firmware-visible timeline word: the GPU signals it with an UPDATE command and waits on it with a FENCE command, as drm/imagination's queues do (`pvr_queue.c:640-705`). A CPU wait blocks on the GPU service's event until the value is reached, as `gpu_render_replay` does. With a native timeline type the runtime submits immediately and starts no submit thread (`vulkan/runtime/vk_device.c:50-72, 226-229`). drm/imagination skips waits that are already signalled before it writes a FENCE (`pvr_queue.c:656`); whether the firmware's FENCE accepts a value past the one waited for must be read from the firmware interface before any cross-queue wait relies on it.

## Mesa's run-time needs map onto the SDK

| Need | Mesa's use | SunstoneOS |
| --- | --- | --- |
| Threads | C11 threads over pthreads (`c11/impl/threads_posix.c`), used by `util_queue` and the optional submit thread (`vulkan/runtime/vk_queue.c`) | a C11 threads implementation over FreeRTOS tasks created from an application task, which inherit its address space; with a native timeline and the disk cache off, a frame needs no extra thread |
| Mutexes, condition variables, once | `simple_mtx` on futexes, or `mtx_t` when futexes are absent (`util/simple_mtx.h`, `util/futex.h`); `cnd_t`; `u_rwlock` | FreeRTOS mutexes and task notifications, as the SMP newlib locks are (`runtime/newlib_smp.c`); no futex |
| Thread-local storage | `__thread` in `util/os_misc.c`, `u_call_once.c`, `u_debug.c` | missing: nothing loads `TPIDR_EL0` per task. Either save it in the task context with a TLS block per task, or replace the uses in those three files |
| CPU mapping of GPU memory | `mmap` of a buffer object (`util/os_mman.h`) | not needed: ledger memory is already mapped. Mesa's one memory type is host-coherent, so the CPU maps it non-cacheable ([gpu-graphics.md](gpu-graphics.md), memory model) |
| Memory allocator | `malloc`, `calloc`, `realloc`, aligned allocation | newlib's allocator; its heap grows from the ledger in 2 MiB steps (`runtime_heap_grow`, [application-memory-layout.md](application-memory-layout.md)) |
| Shader cache on disk | `util/disk_cache_os.c`: directories, `mmap`, `flock`, `rename` | disabled at build (`-Dshader-cache=disabled`, as on the host). A `VkPipelineCache` blob is read and written with the POSIX-like file calls (`include/sunstone_fs.h`) that mimus also uses |
| Environment, clock, debug output | `os_get_option`, `clock_gettime`, `fprintf(stderr)` | an empty environment, the generic counter, the application's log |
| Loading | the Vulkan loader and `dlopen` | none: the application links the driver statically and calls `vk_icdGetInstanceProcAddr` |
| Code size | about 12 MB of text (below) | the application's code is limited to 2 MiB ([application-memory-layout.md](application-memory-layout.md), limit 1, open); this limit must be lifted first |

## The compiler runs on the board

The driver compiles its own internal shaders while it runs: clears, attachment loads and stores, transfers and partial-render stores are built with NIR and compiled through PCO in `imagination/vulkan/pvr_usc.c`, `pvr_arch_cmd_buffer.c`, `pvr_arch_spm.c`, `pvr_arch_mrt.c` and `pvr_transfer_frag_store.c`. These shaders do not pass through the pipeline cache. The compiler is therefore linked into the application in either option; the options differ only in where application pipelines compile.

- **Compile on the board.** The release build's text is 12.0 MB in the x86-64 shared library (`libvulkan_powervr_mesa.so`). Its objects hold 9.0 MB for NIR, 3.9 MB for Mesa's utilities, 0.45 MB for the SPIR-V front end and 0.42 MB for PCO, before the linker removes unused code. On the host, a run that creates the device, compiles the triangle's two-stage pipeline, records and submits takes 13 ms on a 5.5 GHz Core Ultra 7 270K Plus core, with 13 MB peak resident memory, most of it the mapped library. A Cortex-A76 at 2.0 GHz should take 4 to 8 times as long, 50 to 100 ms; this is an estimate until a board run measures it. A cube's pipeline, one matrix transform and one flat colour, is of similar size.
- **Compile on the host and load.** `tools/gpu-vulkan.py` already runs the driver on the host for this BVNC under Mesa's DRM shim. It can write the application's `VkPipelineCache` data as a session input, so application pipelines load in the time of a hash lookup. The code size stays, because internal shaders still compile on the board.

The design compiles on the board first, because both options need the compiler, and adds the host pipeline cache when an application's pipeline count makes start-up time matter.

## Presentation writes the swapchain to memory

Mesa's windowing code does not apply as it stands. The driver advertises `VK_EXT_headless_surface` only when a display, Wayland or X11 platform is built (`imagination/vulkan/pvr_physical_device.h:30-37`, `pvr_instance.c:62`), and the common swapchain code carries the DRM and dma-buf image paths (`vulkan/wsi/wsi_common.c`, `wsi_common_drm.c`).

- **Stage 1 renders off screen.** The cube renders into a linear `B8G8R8A8` image in host-visible memory, which the application reads after each frame's fence, as the replayed triangle is read today. No swapchain is involved.
- **A SunstoneOS WSI platform** (stage 4), modelled on `vulkan/wsi/wsi_common_headless.c` (648 lines), provides `VK_KHR_surface` and `VK_KHR_swapchain`. Its images are linear `B8G8R8A8` ledger memory, and each present passes the image index and its completion value to a present call in the OS. The check reads the presented image from that memory.
- **Scan-out** (stage 5): the DisplayPort or HDMI owner reads the same presented images unchanged ([gpu-graphics.md](gpu-graphics.md), presentation and display handoff).

## Stages

Each stage ends with one board run that confirms a prediction.

1. **A rotating cube rendered live.** A vkcube-like application: one cube with a flat colour on each face, a depth buffer, and a uniform matrix per frame. It renders N = 60 frames at known angles and compiles its pipeline on the board. Prerequisites: the code-size limit, the Mesa cross build with the runtime shim, the winsys's buffer, VM, free-list, dataset, render-context and render-submit operations with timeline syncs, and the firmware-object heap. Proof: the GPU receipt counts 60 jobs. Every pixel whose centre lies at least one pixel from a face edge equals llvmpipe's pixel for the same angle. The run also reports the pipeline compile time and the per-frame time from submit to completion.
2. **Compute and transfer.** Vulkan compute dispatches and copies through the compute and transfer contexts. Proof: a compute result and a buffer-to-image copy equal their host references.
3. **Host pipeline cache.** Application pipelines load from a `VkPipelineCache` written on the host. Proof: identical cube pixels and a start-up time without the pipeline compile.
4. **Memory swapchain.** The SunstoneOS WSI platform with linear swapchain images and present calls. Proof: each presented image equals llvmpipe's frame, read from swapchain memory with no copy by the application.
5. **Scan-out.** The display owner scans out presented images, after the display bring-up of [gpu-graphics.md](gpu-graphics.md)'s second milestone.
