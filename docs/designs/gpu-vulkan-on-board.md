# Design: Mesa's PowerVR Vulkan driver on the board

**Accepted design.** The board replays one recorded Vulkan frame through the OS render path. The memory ledger, GPU VM range edits, live firmware-object heap and C translation of Mesa render, compute and transfer submissions have host checks. Application-facing Vulkan requires the Mesa cross-build and the service bindings listed below. [Board graphics evidence](gpu-graphics.md)

Readers are assumed to know Vulkan, the Rogue job model and [gpu-graphics.md](gpu-graphics.md). Mesa paths are relative to `src/` at the pinned revision `86c7176d` (`tools/gpu-conformance.py`, MIT licence). Host figures come from that revision's release build in `~/.cache/sunstoneos/build/gpu-vulkan/`.

## Mesa splits the driver at `struct pvr_winsys_ops`

The device-independent driver (`imagination/vulkan/pvr_*.c`) builds command streams, firmware stream records, PDS and USC programs, HWRT dataset arguments and free-list parameters. It reaches the kernel only through the 27 operations of `struct pvr_winsys_ops` (`imagination/vulkan/winsys/pvr_winsys.h:358-453`). `pvr_winsys_create` (`imagination/vulkan/winsys/pvr_winsys.c:51`) picks the DRM implementation (`imagination/vulkan/winsys/powervr/`, 2,476 lines), which turns each operation into a drm/imagination ioctl. Synchronisation is a separate interface, `struct vk_sync_type` (`vulkan/runtime/vk_sync.h`), which the DRM winsys fills with DRM syncobjs (`imagination/vulkan/winsys/powervr/pvr_drm.c:706`, `vulkan/runtime/vk_drm_syncobj.c`). File names in the table below are in `imagination/vulkan/winsys/powervr/`.

The SunstoneOS winsys replaces `winsys/powervr/` and runs in the application at EL0. Each operation becomes a call to the GPU service, which runs at EL1, as `gpu_render_replay` does today.

| Winsys operation (DRM ioctl) | SunstoneOS driver call | Gap |
| --- | --- | --- |
| `device_info_init`, `get_heaps_info` (`DEV_QUERY` GPU, runtime, quirks, enhancements, heaps, static data areas; `pvr_drm.c:276-555`) | constants of the one firmware image: `PVR_FW_A733_BVNC`, the firmware's runtime configuration, drm/imagination's heap layout | static data areas (EOT, fence, VDM sync, YUV CSC programs) are not built yet |
| `buffer_create`, `buffer_destroy` (`CREATE_BO`, `DESTROY_BO`; `pvr_drm_bo.c`) | pages placed by the winsys in 2 MiB blocks from `ss_memory_acquire` with `SS_MEMORY_UNCACHED` and both GPU bits; an empty block goes back with `ss_memory_release` | none: see "GPU memory" below |
| `buffer_map`, `buffer_unmap` (`GET_BO_MMAP_OFFSET`, `mmap`) | none: ledger memory is mapped in the application at its physical address | none |
| `heap_alloc`, `heap_free` | in the winsys, as in Linux (`winsys/pvr_winsys_helper.c`) | none |
| `vma_map`, `vma_unmap` (`VM_MAP`, `VM_UNMAP`) | `a733_gpu_space_map`, `a733_gpu_space_unmap_begin` and `_end` (`include/a733_gpu_space.h`) over a live table set (`pvr_gpu_vm_map`, `pvr_gpu_vm_unmap` in `drivers/gpu/pvr_gpu_vm_space.c`), with the MMU flush before the next kick and between the two halves of an unmap (`pvr_gpu_service_mmu_flush`) | the GPU service request that carries these calls from the winsys |
| `free_list_create`, `free_list_destroy` (`CREATE_FREE_LIST`) | `pvr_replay_free_list`, growth by `pvr_replay_grow`, release by CLEANUP (`drivers/gpu/pvr_replay.c`, `platform/a733/gpu_render.c`) | Mesa create/destroy service binding |
| `render_target_dataset_create`, `_destroy` (`CREATE_HWRT_DATASET`) | `pvr_replay_hwrt` takes the same arguments | Mesa create/destroy service binding |
| `render_ctx_create`, `render_ctx_destroy` (`CREATE_CONTEXT` render) | `pvr_render_context_build` and two client rings (`pvr_cccb_init`); CLEANUP of both contexts | Mesa create/destroy service binding |
| `render_submit` (geometry, partial render, fragment) | `pvr_job_stream_decode`, `pvr_job_kick_render_pair` and `pvr_job_kick_fragment` in the replay path | Bind live Mesa submissions to this path |
| `compute_ctx_create`, `compute_submit` | `pvr_compute_context_build` and `pvr_job_kick_stream` | Connect the application's context and queue |
| `transfer_ctx_create`, `transfer_submit` | `pvr_job_kick_stream` on an admitted transfer-fragment ring | Create the transfer context and expose its queue |
| `null_job_submit` | Service-side asynchronous join of waits and a signal | Bind Mesa's sync objects to the service |
| `buffer_create_from_fd`, `buffer_get_fd` (dma-buf) | not offered: one application per image | none |

**GPU memory.** The CPU maps application memory in 2 MiB blocks (`app_space_set_access` in `kernel/appmem/app_region.c`), so `ss_memory_acquire` hands out whole blocks, and the winsys places page-granular buffers inside them with Mesa's range allocator (`util/vma.h`), as the DRM winsys places buffer addresses in its heaps (`imagination/vulkan/winsys/pvr_winsys_helper.c`). Mesa exposes one memory type, host-visible and host-coherent (`imagination/vulkan/pvr_physical_device.c:1252-1256`), so the blocks are uncached: CPU stores reach memory without maintenance, and the CPU and the GPU may both write them. Write-back memory still refuses CPU write together with GPU write, because an evicted CPU line would overwrite GPU output. `ss_memory_release` gives back a block unless a GPU address space maps it: the ledger keeps a record of every device mapping (`umem_map`, `umem_device_maps` in `include/umem.h`), and the compute queue records each lease there for the rest of the session, since its map never changes. A winsys context's address space records each range it maps (`platform/a733/gpu_space.c`). An unmap clears the table entries first. The record stays until an MMU flush that started after the clear has completed, so the ledger cannot hand the memory to another user while the GPU's MMU may still hold a translation. Table pages stay with the space until it is discarded, for the same reason.

**Firmware context lifetime.** `pvr_fw_heap_alloc` takes pages from the unified allocator, finds space among the live firmware mappings and skips the MIPS and firmware configuration reservations. The GPU worker publishes the edited page-table lines and waits for the MMU-cache command before kicking a new context. Typed firmware IDs identify a free list or render context for growth and reset notifications. CREATE can place independent live targets in disjoint work ranges of the same application lease. The number of targets depends on available memory and firmware address space. RELEASE waits for each CLEANUP, clears the old PTEs and waits for a full translation flush before freeing the pages. Unknown device state retains the backing. [Firmware heap interface](../../include/pvr_fw_heap.h)

**Synchronization.** Each Mesa engine job accepts binary waits and signals. The firmware FENCE precedes the task and UPDATE follows it. Geometry and partial render share a kick, with a separate FENCE_PR dependency on geometry. A Vulkan timeline uses 64-bit values. Mesa passes timeline waits and signals through asynchronous null-job submissions. A wait for a value already reached must succeed even after a greater signal, and a future wait must allow the signalling queue to submit. The service keeps the timeline value in a 64-bit host record. An asynchronous join holds references to its input generations until the last wait passes. Binary reset and move preserve words already referenced by jobs. The final fragment signals its captured binary fence and its queue timeline in one UPDATE. The SDK's `vk_sync_type` binding is part of the cross-build. [Mesa's submission path and firmware layout](gpu-vulkan-streams.md)

The A733 diagnostic compares ordinary FENCE opcode 212 with a CPU word already at or above the requested value. Under the equality hypothesis, the worker can release a pending wait with a CPU store and a firmware scheduler notification. The predicted measurements and time budget are recorded in [the FENCE evidence](../evidence/gpu-vulkan-on-board.jsonl).

## Mesa's run-time needs map onto the SDK

| Need | Mesa's use | SunstoneOS |
| --- | --- | --- |
| Threads | C11 threads over pthreads (`c11/impl/threads_posix.c`), used by `util_queue` and the optional submit thread (`vulkan/runtime/vk_queue.c`) | a C11 threads implementation over FreeRTOS tasks created from an application task, which inherit its address space; with a native timeline and the disk cache off, a frame needs no extra thread |
| Mutexes, condition variables, once | `simple_mtx` on futexes, or `mtx_t` when futexes are absent (`util/simple_mtx.h`, `util/futex.h`); `cnd_t`; `u_rwlock` | FreeRTOS mutexes and task notifications, as the SMP newlib locks are (`runtime/newlib_smp.c`); no futex |
| Thread-local storage | `__thread` in `util/os_misc.c`, `u_call_once.c`, `u_debug.c` | missing: nothing loads `TPIDR_EL0` per task. The scheduler saves and restores it per task with a TLS block per task, an OS feature with a latency check; Mesa stays unchanged |
| CPU mapping of GPU memory | `mmap` of a buffer object (`util/os_mman.h`) | not needed: ledger memory is already mapped. Mesa's one memory type is host-coherent, so the CPU maps it non-cacheable ([gpu-graphics.md](gpu-graphics.md), memory model) |
| Memory allocator | `malloc`, `calloc`, `realloc`, aligned allocation | newlib's allocator; its heap grows from the ledger in 2 MiB steps (`runtime_heap_grow`, [application-memory-layout.md](application-memory-layout.md)) |
| Shader cache on disk | `util/disk_cache_os.c`: directories, `mmap`, `flock`, `rename` | disabled at build (`-Dshader-cache=disabled`, as on the host). A `VkPipelineCache` blob is read and written with the POSIX-like file calls (`include/sunstone_fs.h`) that mimus also uses |
| Environment, clock, debug output | `os_get_option`, `clock_gettime`, `fprintf(stderr)` | the BVNC opt-in described below, the generic counter and the application's log |
| Loading | the Vulkan loader and `dlopen` | none: the application links the driver statically and calls `vk_icdGetInstanceProcAddr` |
| Code size | about 12 MB of text (below) | the application's code is limited to 2 MiB. The bound is a layout choice, not a hardware limit: `CODE ... LENGTH = 2M` at `0x4100_0000` (`platform/a733-smp-cached/link.ld:4`, `tools/memory_layout.py:38`), with RAM placed directly after it at `0x4120_0000` (`link.ld:5`). Only the entry at `0x4100_0000` and the monitor at `0x4200_0000` are fixed. The code region is to be sized from the linked image ([application-memory-layout.md](application-memory-layout.md), limit 1) |

### Cross-build and first application link

Use the Mesa archive pinned by `tools/gpu-conformance.py` (revision `86c7176d`, SHA-256 `ca5e3ac4b61b8dc659cc489c7eb3c7bcc750f6820fbf39f0b831ac87fb00da58`). Keep the port in the SunstoneOS SDK. Mesa's Vulkan commands, Rogue register-stream producer, NIR and PCO compile from the release sources.

1. Build native generators from that revision, including Mesa's Python generators, mesa-clc and the Imagination precompilers. Use separate Meson build and host-machine files. For the target, use the SDK's `aarch64-none-elf` Clang, newlib headers and libraries, `llvm-ar` and `ld.lld`. Select the Imagination Vulkan driver in release mode, with an empty platform list and shader disk cache disabled. Use host tools for generated shader tables. The target still needs SPIR-V, NIR, PCO, USC and PDS to create pipelines and internal shaders. The build graph is in Mesa `src/imagination/vulkan/meson.build:6–78,147–212`.
2. Select the SunstoneOS winsys and static ICD at link time. Mesa's existing Meson target explicitly selects DRM source files, depends on libdrm and produces a shared library. Device enumeration also calls DRM before creating the winsys (`pvr_instance.c:175–266`, `pvr_physical_device.c:1198–1228`). Supply a platform entry for the single session-granted GPU, its device features, static heap areas and the BO/VM and submit service calls. For this unqualified BVNC the application environment must supply `PVR_I_WANT_A_BROKEN_VULKAN_DRIVER=1` (`pvr_physical_device.c:1232–1244`). Link the application against `vk_icdGetInstanceProcAddr`.
3. Connect C11 task creation, mutexes, condition variables, once, monotonic time, allocations and logging to the SDK. Allocate TLS from the linked TLS template for each task. Save and restore `TPIDR_EL0` across switches and verify independent initialized and zero-filled TLS across cores. Check scheduler wake latency. Bind binary sync generations, 64-bit timeline waits and asynchronous null-job joins through Mesa's `vk_sync_type`. Verify that a submit waiting for a future signal returns to its caller so the signalling queue can run.
4. Place the linked text and data in the application image area sized from its program headers. Inspect target undefined symbols, relocations and segment sizes before building the RAM session. First enumerate the GPU, create a device, run the on-board pipeline compiler on an A76 and time it. Then render 60 off-screen cube frames with alternating HWRT data. Check a receipt of 60 completed frames and compare face-interior pixels to llvmpipe at the same angles. Shader compilation time and per-frame GPU completion time are separate measurements.

## The compiler runs on the board

The driver compiles its own internal shaders while it runs: clears, attachment loads and stores, transfers and partial-render stores are built with NIR and compiled through PCO in `imagination/vulkan/pvr_usc.c`, `pvr_arch_cmd_buffer.c`, `pvr_arch_spm.c`, `pvr_arch_mrt.c` and `pvr_transfer_frag_store.c`. These shaders do not pass through the pipeline cache. The compiler is therefore linked into the application in either option; the options differ only in where application pipelines compile.

- **Compile on the board.** The release build's text is 12.0 MB in the x86-64 shared library (`libvulkan_powervr_mesa.so`). Its objects hold 9.0 MB for NIR, 3.9 MB for Mesa's utilities, 0.45 MB for the SPIR-V front end and 0.42 MB for PCO, before the linker removes unused code. On the host, a run that creates the device, compiles the triangle's two-stage pipeline, records and submits takes 13 ms on a 5.5 GHz Core Ultra 7 270K Plus core, with 13 MB peak resident memory, most of it the mapped library. Stage 1 measures the compile time on the Cortex-A76.
- **Compile on the host and load.** `tools/gpu-vulkan.py` already runs the driver on the host for this BVNC under Mesa's DRM shim. It can write the application's `VkPipelineCache` data as a session input, so application pipelines load in the time of a hash lookup. The code size stays, because internal shaders still compile on the board.

The design compiles on the board first, because both options need the compiler, and adds the host pipeline cache when an application's pipeline count makes start-up time matter.

## Presentation writes the swapchain to memory

Mesa's windowing code does not apply as it stands. The driver advertises `VK_EXT_headless_surface` only when a display, Wayland or X11 platform is built (`imagination/vulkan/pvr_physical_device.h:30-37`, `pvr_instance.c:62`), and the common swapchain code carries the DRM and dma-buf image paths (`vulkan/wsi/wsi_common.c`, `wsi_common_drm.c`).

- **Stage 1 renders off screen.** The cube renders into a linear `B8G8R8A8` image in host-visible memory, which the application reads after each frame's fence, as the replayed triangle is read today. No swapchain is involved.
- **A SunstoneOS WSI platform** (stage 4), modelled on `vulkan/wsi/wsi_common_headless.c` (648 lines), provides `VK_KHR_surface` and `VK_KHR_swapchain`. Its images are linear `B8G8R8A8` ledger memory, and each present passes the image index and its completion value to a present call in the OS. The check reads the presented image from that memory.
- **Scan-out** (stage 5): the DisplayPort or HDMI owner reads the same presented images unchanged ([gpu-graphics.md](gpu-graphics.md), presentation and display handoff).

## Stages

The driver gaps come first, each landing with a host check, in this order:

1. GPU memory that is released when no GPU address space maps it, and uncached memory for Mesa's memory type (implemented; `checks/umem-ledger.c`, the `memory-acquire-release` case of `checks/qemu-os-boot.py`).
2. GPU address-space map and unmap by range, each range recorded in the ledger, with the MMU flush before the next kick (implemented; `checks/gpu-vm-space.py`).
3. The firmware-object heap, with growth requests and reset notifications routed to the free list or context they name.
4. Translation of Mesa's firmware stream records into firmware commands in C (`pvr_stream_process` in drm/imagination), including its FENCE and UPDATE commands. The ordinary FENCE comparison requires the physical run.

The Mesa build for the board follows, then the stages below. Each stage ends with one board run that confirms a prediction.

1. **A rotating cube rendered live.** A vkcube-like application: one cube with a flat colour on each face, a depth buffer, and a uniform matrix per frame. It renders N = 60 frames at known angles and compiles its pipeline on the board. Prerequisites: the code-size limit, the Mesa cross build with the runtime shim, the winsys's buffer, VM, free-list, dataset, render-context and render-submit operations with timeline syncs, and the firmware-object heap. Proof: the GPU receipt counts 60 jobs. Every pixel whose centre lies at least one pixel from a face edge equals llvmpipe's pixel for the same angle. The run also reports the pipeline compile time and the per-frame time from submit to completion.
2. **Compute and transfer.** Vulkan compute dispatches and copies through the compute and transfer contexts. Proof: a compute result and a buffer-to-image copy equal their host references.
3. **Host pipeline cache.** Application pipelines load from a `VkPipelineCache` written on the host. Proof: identical cube pixels and a start-up time without the pipeline compile.
4. **Memory swapchain.** The SunstoneOS WSI platform with linear swapchain images and present calls. Proof: each presented image equals llvmpipe's frame, read from swapchain memory with no copy by the application.
5. **Scan-out.** The display owner scans out presented images, after the display bring-up of [gpu-graphics.md](gpu-graphics.md)'s second milestone.
