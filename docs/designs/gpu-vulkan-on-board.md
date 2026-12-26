# Design: Mesa's PowerVR Vulkan driver on the board

The A733 runs Mesa's static PowerVR Vulkan driver inside the unprivileged application image area (EL0). On hardware, it compiles the rotating cube's graphics pipeline on a Cortex-A76 core, renders off-screen frames matching Lavapipe (`llvmpipe`) byte for byte, executes compute and transfer streams, and sustains rendering alongside resident Neural Processing Unit (NPU) inference. Host checks cover concurrent contexts, free-list growth, reset routing, GPU virtual memory (VM) range edits, and C translation of Mesa render, compute, and transfer submissions. [Vulkan board evidence](../evidence/gpu-vulkan-on-board.jsonl)

Readers should know Vulkan, the PowerVR Rogue job model, and [gpu-graphics.md](gpu-graphics.md). Mesa paths below are relative to `src/` at pinned revision `86c7176d` (`tools/gpu-conformance.py`, MIT licence). Host size and compile reference figures come from that revision's release build under `~/.cache/sunstoneos/build/gpu-vulkan/`.

## Switching compute contexts

Two independent queues can keep separate compute contexts active.
[Board traces](../status/gpu.md#compute-interruption-latency) show the
normal queue interrupting the low queue. A ready draw or transfer stops
further compute dispatch until outstanding compute finishes. A blocked
wait lets its producer pass. See [queue order](gpu-vulkan-streams.md).

Two [failed runs](../evidence/gpu-vulkan-on-board.jsonl) exposed faults
that serial execution missed. The first image reversed the halves of
64-bit save and restore addresses. Recovery erased the first fault trace.
With the low word first, the next trace reached save and faulted at
`0xda00061000`, the first unmapped page after 97 PDS pages. The shared
register loop subtracted a full block after a partial transfer, wrapping
its unsigned count. Both save and restore now stop on the final burst.
Rebuild with `sdk/mesa/cross.py` after the [patch](../../sdk/mesa/winsys/context-switch.patch)
changes. CMake checks its digest before accepting an SDK archive.

## Mesa splits the driver at `struct pvr_winsys_ops`

Mesa's device-independent PowerVR driver (`imagination/vulkan/pvr_*.c`) builds command streams, firmware stream records, Programmable Data Sequencer (PDS) and Unified Shader Core (USC) programs, Hardware Render Target (HWRT) dataset arguments, and parameter-manager (PM) free-list parameters. It reaches the operating system only through the 27 operations of `struct pvr_winsys_ops` (`imagination/vulkan/winsys/pvr_winsys.h:358-453`). On Linux, `pvr_winsys_create` (`imagination/vulkan/winsys/pvr_winsys.c:51`) selects the Direct Rendering Manager (DRM) backend (`imagination/vulkan/winsys/powervr/`, 2,476 lines), which turns each call into a `drm/imagination` ioctl. Synchronization uses a separate interface, `struct vk_sync_type` (`vulkan/runtime/vk_sync.h`), backed on Linux by DRM syncobjs (`imagination/vulkan/winsys/powervr/pvr_drm.c:706`, `vulkan/runtime/vk_drm_syncobj.c`). File names in the table below are under `imagination/vulkan/winsys/powervr/`.

The SunstoneOS window-system layer (`sdk/mesa/winsys/`) replaces `winsys/powervr/` and runs inside the EL0 application. It manages buffer objects (BOs) and GPU virtual address (VA) ranges in user space, and calls the privileged EL1 GPU service through `ss_gpu_vk_call` and `ss_gpu_vk_wait` (`include/sunstone_gpu_vulkan.h`) to publish GPU page tables, manage firmware objects, and submit jobs.

| Winsys operation (DRM ioctl) | SunstoneOS driver call | Notes and status |
| --- | --- | --- |
| `device_info_init`, `get_heaps_info` (`DEV_QUERY` GPU, runtime, quirks, enhancements, heaps, static data areas, `pvr_drm.c:276-555`) | Constants for the pinned firmware (`PVR_FW_A733_BVNC`, runtime configuration, and `drm/imagination` heap layout) | The winsys uploads static programs when creating device heaps. |
| `buffer_create`, `buffer_destroy` (`CREATE_BO`, `DESTROY_BO`, `pvr_drm_bo.c`) | Page-granular slices placed inside 2 MiB blocks from `ss_memory_acquire` with `SS_MEMORY_UNCACHED` and GPU read/write bits. Empty blocks return via `ss_memory_release`. | Implemented (see GPU memory below). |
| `buffer_map`, `buffer_unmap` (`GET_BO_MMAP_OFFSET`, `mmap`) | Identity-mapped ledger memory already sits at its physical address in the application | Implemented. |
| `heap_alloc`, `heap_free` | Handled inside the winsys (`winsys/pvr_winsys_helper.c`) | Implemented. |
| `vma_map`, `vma_unmap` (`VM_MAP`, `VM_UNMAP`) | `a733_gpu_space_map`, `a733_gpu_space_unmap_begin`, and `a733_gpu_space_unmap_end` (`include/a733_gpu_space.h`) over a live page-table set (`drivers/gpu/pvr_gpu_vm_space.c`), bracketing unmaps and map updates with `pvr_gpu_service_mmu_flush` | Implemented. The service validates exact ranges and retains backing memory across the memory management unit (MMU) flush. |
| `free_list_create`, `free_list_destroy` (`CREATE_FREE_LIST`) | `pvr_replay_free_list`, growth via `pvr_replay_grow`, release via firmware `CLEANUP` (`drivers/gpu/pvr_replay.c`, `platform/a733/gpu_vulkan_target.c`) | Implemented. Firmware objects are addressed by opaque service IDs. |
| `render_target_dataset_create`, `_destroy` (`CREATE_HWRT_DATASET`) | `pvr_hwrt_records` (`drivers/gpu/pvr_replay.c`, `platform/a733/gpu_vulkan_target.c`) | Implemented with opaque IDs. |
| `render_ctx_create`, `render_ctx_destroy` (`CREATE_CONTEXT` render) | `pvr_render_context_build`, two client rings (`pvr_cccb_init`), and firmware `CLEANUP` of both contexts | Implemented with opaque IDs. |
| `render_submit` (geometry, partial render, fragment) | `pvr_job_stream_decode`, `pvr_job_kick_render_pair`, and `pvr_job_kick_fragment` | Implemented. Live submissions share command encoders with replay. |
| `compute_ctx_create`, `compute_submit`, optional aggregate compute submit | `pvr_compute_context_build` and `pvr_job_append_dispatch` (`platform/a733/gpu_vulkan_engine.c`) | Implemented. Each compute context owns a 16 KiB Compute Data Master (CDM) ring and context-switch state. One kick publishes all staged pairs that fit. |
| `transfer_ctx_create`, `transfer_submit` | `pvr_job_kick_stream` on a private 2 KiB TQ3D fragment ring (`platform/a733/gpu_vulkan_engine.c`) | Implemented. The worker validates the entire batch before accepting it and binds the wait to the first command and the signal to the last. |
| `null_job_submit` | Asynchronous service-side join (`SS_GPU_VK_SYNC_JOIN` in `drivers/gpu/pvr_vk_sync.c`) | Implemented. The winsys backs `vk_sync_type` with binary and 64-bit timeline objects. |
| `buffer_create_from_fd`, `buffer_get_fd` (dma-buf) | Omitted because SunstoneOS runs one trusted application per image | Not needed. |

**GPU memory.** The CPU maps application regions in 2 MiB blocks (`app_space_set_access` in `kernel/appmem/app_region.c`), so `ss_memory_acquire` allocates whole 2 MiB blocks and the winsys sub-allocates page-granular buffers with Mesa's range allocator (`util/vma.h`), mirroring how the DRM winsys manages GPU heaps (`imagination/vulkan/winsys/pvr_winsys_helper.c`). Because Mesa exposes one host-visible, host-coherent memory type (`imagination/vulkan/pvr_physical_device.c:1252-1256`), blocks are mapped Normal non-cacheable (`SS_MEMORY_UNCACHED`) on the CPU. CPU stores reach RAM without cache maintenance, and both the CPU and GPU can write to the same allocation safely. Write-back CPU mappings still forbid simultaneous CPU write and GPU write because a dirty cache-line eviction could overwrite GPU output.

`ss_memory_release` refuses to free a block while any GPU address space maps it (`umem_map` and `umem_device_maps` in `include/umem.h`). Unlike the static raw compute queue, a Vulkan address space (`platform/a733/gpu_space.c`, `platform/a733/gpu_vulkan_space.c`) tracks individual mapped ranges. On unmap, the worker first clears the page-table entries (`a733_gpu_space_unmap_begin`) and keeps the ledger mapping record alive until a subsequent GPU MMU flush finishes, then drops the record (`a733_gpu_space_unmap_end`). Page-table backing stays owned until the address space is destroyed for the same reason. Parameter-manager buffers marked `SS_GPU_VK_PM_PROTECT` are allocated privately by the kernel (`SS_GPU_VK_PM_BO_CREATE`) with no EL0 CPU mapping so the application cannot tamper with firmware page lists.

**Firmware context lifetime.** `pvr_fw_heap_alloc` (`include/pvr_fw_heap.h`) acquires kernel-owned uncached pages from the ledger, places them in unused regions of the firmware MIPS virtual space outside the boot reservations, publishes edited page-table lines, and completes an MMU flush before kicking a new context. Typed firmware IDs route free-list growth and reset notifications to the owning host object. In replay mode, `CREATE` can place independent live targets in disjoint ranges of one work lease, bounded by available RAM and firmware address space. `RELEASE` waits for every firmware `CLEANUP`, clears the old page-table entries, completes a full MMU flush, and only then returns pages to the ledger. If device state becomes unknown, the service retains all backing memory.

A new render or compute context can join an existing GPU address space after earlier jobs have run. Firmware assigns the page-catalogue register slot inside the shared VM context record (`pvr_rogue_fwif.h:594–615`). The driver verifies that the catalogue physical address matches its root and leaves the firmware's slot intact, writing the unallocated marker only when creating a fresh VM (`pvr_vm.c:520–527`, `pvr_queue.c:1062–1077`).

**Synchronization.** Each Mesa engine job takes optional binary wait and signal objects. Inside the ring, firmware `FENCE` precedes the task and `UPDATE` follows it. Geometry and partial render share one combined kick, with `FENCE_PR` ordering partial render behind geometry. Vulkan timelines use 64-bit monotonic values that Mesa routes through asynchronous `null_job_submit` calls. A wait for an already-reached value must succeed even after a higher signal arrives, and a future wait must return promptly so another queue can submit the matching signal.

Board measurements established that the A733's ordinary firmware `FENCE` (opcode 212) tests exact equality, so a word already at 2 leaves a wait for 1 blocked. The service (`drivers/gpu/pvr_job_sync.c`, `drivers/gpu/pvr_vk_sync.c`) therefore keeps full 64-bit timeline state on the CPU and hands firmware immutable 0-to-1 binary word generations. An asynchronous join holds references to its input generations until every wait completes, binary reset and move allocate fresh words when earlier jobs still reference the old word, a CPU signal writes 1 and rings the firmware doorbell if a GPU command is waiting, and the final fragment stage writes both its captured binary fence and its queue timeline in one `UPDATE`. [FENCE board measurement](../evidence/gpu-vulkan-on-board.jsonl) · [Mesa's submission path and firmware layout](gpu-vulkan-streams.md)

## Mesa's run-time needs map onto the SDK

| Need | Mesa's use | SunstoneOS implementation |
| --- | --- | --- |
| Threads | C11 threads over pthreads (`c11/impl/threads_posix.c`) for `util_queue` and optional submit threads (`vulkan/runtime/vk_queue.c`) | C11 threads implemented over FreeRTOS tasks created from an application task (inheriting its address space). With native timeline sync and disk shader cache off, rendering needs no extra Mesa thread. |
| Mutexes, condition variables, once | `simple_mtx` (`util/simple_mtx.h`, `util/futex.h`), `cnd_t`, `u_rwlock` | FreeRTOS mutexes and task notifications (`sdk/mesa/runtime/`), like symmetric multiprocessing (SMP) newlib locks (`runtime/newlib_smp.c`), without futexes. |
| Thread-local storage | `__thread` in `util/os_misc.c`, `u_call_once.c`, `u_debug.c` | Native ELF thread-local storage (TLS). Each task gets its own TLS block and the scheduler restores `TPIDR_EL0` on context switches. |
| CPU mapping of GPU memory | `mmap` of a buffer object (`util/os_mman.h`) | Omitted because ledger memory is already mapped into the application. Mesa's host-coherent memory type uses Normal non-cacheable CPU mappings ([gpu-graphics.md](gpu-graphics.md)). |
| Memory allocator | `malloc`, `calloc`, `realloc`, aligned allocation | Newlib heap growing from the ledger in 2 MiB steps (`runtime_heap_grow`, [application-memory-layout.md](application-memory-layout.md)). |
| Shader cache on disk | `util/disk_cache_os.c` (directories, `mmap`, `flock`, `rename`) | Disabled at build (`-Dshader-cache=disabled`). An application `VkPipelineCache` blob can be stored through `include/sunstone_fs.h`. |
| Environment, clock, debug output | `os_get_option`, `clock_gettime`, `fprintf(stderr)` | Environment opt-in (`PVR_I_WANT_A_BROKEN_VULKAN_DRIVER`), the 24 MHz architectural counter, and the application log. |
| Loading | Vulkan loader and `dlopen` | Static link. Applications call `vk_icdGetInstanceProcAddr` directly. |
| Code size | Static AArch64 Vulkan driver and runtime | Linked into the application image area with separate executable, read-only, and writable ELF load segments. |

### Cross-build and first application link

`sdk/mesa/cross.py` builds the host code generators (`mesa_clc`, `vtn_bindgen2`, `pdsc_precomp`, and `pco_clc`) separately from the AArch64 target archive. It configures a Meson release build with the SunstoneOS winsys, a static Installable Client Driver (ICD), no window system, and no disk shader cache. A relocatable link (`ld.lld -r --gc-sections`) resolves Mesa's weak dispatch table entries before garbage-collecting unused sections. The application image packs the resulting archive and application objects into the application area while linking the C11 runtime shim alongside newlib in the OS core, with per-task ELF TLS blocks. [Build and link commands](../../sdk/mesa/README.md)

The linked driver retains 2,881,472 bytes of text, 7,885,013 bytes of read-only data, 9,028 bytes of initialized writable data, and 9,121 bytes of zeroed data, recorded in the SDK manifest (`artifacts.json`). ELF program headers separate executable, read-only, and writable permission domains. [Application memory layout](application-memory-layout.md)

The winsys exposes one BXM-4-64 physical device. It creates one GPU address space per `VkDevice`, populates Mesa's heaps, submits geometry, partial-render, and fragment stages with retained binary fences, and places parameter-manager list entries in kernel-private `SS_GPU_VK_PM_PROTECT` buffers unreachable from EL0. It also creates separate compute and transfer contexts and submits Mesa's control streams through the same GPU worker. The host Vulkan fixture captures both engine streams and checks fences, while the firmware host model verifies command ordering, completion, and cleanup. [Compute and transfer fixture](../../apps/vulkan-compute-transfer/README.md)

Because pinned Mesa treats BVNC `36.56.104.183` as experimental, each fixture sets `PVR_I_WANT_A_BROKEN_VULKAN_DRIVER=1` before creating its Vulkan instance (`imagination/vulkan/pvr_physical_device.c:1252-1261`).

In `vulkan-cube`, the application waits until `ss_clock_ready()` is true and `ss_throttled()` is false, then times `vkCreateGraphicsPipelines` with an empty pipeline cache. It records two command buffers from one pool, each targeting its own framebuffer, graphics queue, and fence. Because Mesa resets prior submission sync objects at the start of `vkQueueSubmit` (`pvr_arch_queue.c:957–1002,1135–1144`), using two queues allows the second draw to supply a timeline dependency for the first. The first draw waits at the vertex shader for the next timeline value, the application confirms its fence is still `VK_NOT_READY`, and then the second queue submits the signalling draw. After both fences complete, the application checks the timeline value and compares every pixel against `llvmpipe`, separating edge discrepancies from interior ones. [Cube inputs and result format](../../apps/vulkan-cube/README.md)

The optional concurrent workload pins a resident NPU graph on CPU1 (`ss_npu_core()`) and submits one inference before each draw pair. The speech test uses graph 96 of the [Mimus corpus](../status/mimus.md#transcript-differences) and alternates the first and last subsampling tiles of recording 30, whose references differ in 22,518 of 22,528 elements (45,056 bytes including padding).

Board runs in [gpu-vulkan-on-board.jsonl](../evidence/gpu-vulkan-on-board.jsonl) establish the following off-screen and concurrent results.

- **Sustained 360-rotation rendering and alternating NPU inference (`1797957654246664993-b95cc29b`, port 3-3).** Reused both queues, framebuffers, and the resident NPU graph across 360 rotations, crossing timeline value 2³² between rotations 1 and 2. Every first fence was pending before the second submit, every counter read matched, and all 88,473,600 pixels (21,600 frames) and 10,800 speech outputs matched. Total time from Vulkan init through NPU queue close was 94.659 s, with 19.743 s of request overlap, a 2.099 ms maximum draw-pair interval, and a 5.304 ms maximum NPU acceptance-to-IRQ interval. Because those intervals include software overhead, they do not isolate simultaneous hardware execution.
- **Thermal-window repeat (`1797958268248691137-d95583cd`, port 3-3).** Reused all eight inputs with 125 ms thermal sampling. All 758 readings stayed fresh across all five channels at `NORMAL` over 94.654 s, matching every frame and speech output with 19.739 s of request overlap. Thermal equilibrium remains open.
- **CPU cooling with application pause (`1797967938495681619-e7e0ee5b`, port 3-3).** Under a 44 °C CPU software trip ([cooling check](../../apps/vulkan-cube/README.md#observe-cpu-cooling-between-draw-pairs)), the application paused between pairs while one NPU job finished and resumed drawing on the same queues after CPU clocks returned to top rates.
- **Vulkan admission during CPU cooling (`1797969251142204379-9dc42682`, port 3-3).** Wrapping `os_gpu_vulkan_admit` recorded `CPU-L` throttling at 44.144 °C on entry, the NPU IRQ arriving during the interval, throttling still active after NPU output acquisition, and `NORMAL` at 41.168 °C on successful return 168.597 ms later. Both fences signalled, CPU top rates returned, and all 2,040 frames and 1,020 speech outputs matched. Confirming whether the task actually blocked inside the driver requires tracing its wait and wake directly.
- **Single-rotation paired runs (`1797955774100901580-bb9fcec5` and `1797954021670157014-fc942137`, port 3-1).** Both draw fences finished before the paired NPU interrupt in all 30 pairs, with a 5.294 ms median NPU acceptance-to-IRQ interval and a 1.832 ms median draw interval inside it. Because ShuffleNetV2 checks only two saturated bytes, alternating speech inputs are preferred for verifying output freshness.

## Vulkan compute throughput

When an application passes consecutive compute command buffers to one `vkQueueSubmit`, Mesa groups them into one aggregate winsys call (`sdk/mesa/winsys/compute-batch.patch`). The driver keeps the external wait on the first task, orders each task and its internal timeline update, and attaches the external signal to the last update. The 16 KiB compute ring holds up to 88 consecutive compute command buffers (more than enough for the eight-image filter batch) in one Kernel Command Control Buffer (KCCB) kick. Graphics, transfer, and explicit event commands split batches. [Command translation and firmware ordering](gpu-vulkan-streams.md)

The 32-tap horizontal RGBA filter (`apps/vulkan-compute-transfer/filter.comp`) loops over a storage buffer. Mesa proves the constant trip count and unrolls the loop within New Intermediate Representation (NIR)'s expansion budget. The PowerVR Compiler (PCO)'s register-affinity pass steers fused multiply-add (`FMAD`) outputs toward the preceding accumulator register when interference allows, its grouper co-issues compatible instructions across execution phases, and it combines unrolled input loads. The compiled shader executes 208 instruction groups per invocation (including 64 dual-FMAD groups and 16 data-wait groups), giving a whole-shader issue ceiling of 9.925 billion multiply-accumulates per second (GMAC/s) at 1008 MHz. [The fixture and exact output comparison](../../apps/vulkan-compute-transfer/README.md)

Ordinary Vulkan buffer objects enable the GPU's 16 KiB system-level cache (SLC) unless Mesa sets `SS_GPU_VK_BYPASS_CACHE`. Their CPU mappings remain uncached, and firmware-owned context and parameter buffers keep their requested device cache policy. Rewriting the same input and output addresses across fenced rounds checks visibility. [Cache policy and independent coherence measurements](gpu-slc-coherence.md)

| Filter configuration | GMAC/s | Measured time for 32 images | `vkQueueSubmit` wall time | KICKs for all 40 jobs |
| --- | ---: | ---: | ---: | ---: |
| Separate kicks, looped shader, SLC bypass | 0.3687 | 91.011 ms | 4.948 ms | 40 |
| Batch, looped shader, SLC bypass | 0.3779 | 88.802 ms | 1.003 ms | 5 |
| Batch, compiler optimized, SLC bypass | 0.5902 | 56.853 ms | 1.006 ms | 5 |
| Separate kicks, looped shader, SLC enabled | 1.0897 | 30.791 ms | 4.916 ms | 40 |
| Batch, compiler optimized, SLC enabled | 1.3397 | 25.046 ms | 0.999 ms | 5 |

Every row passed all 1,310,720 exact output checks. With batching, compiler optimizations, and SLC enabled, mean time per measured image is 0.783 ms compared to a 0.106 ms ideal instruction-issue floor, leaving 0.677 ms of non-issue time. Three controlled comparisons isolate factors inside that remainder.

- **Submission and firmware framing.** Across 32 timed images on identical command buffers, eight separate `vkQueueSubmit` calls per round take 32.395 ms while one batched call takes 25.045 ms, saving 262.5 µs per removed submission boundary (including scheduling and backpressure). Recording all eight dispatches into one command buffer (still one `vkQueueSubmit` and one kick per round) cuts 25.102 ms to 23.569 ms (0.737 ms per image), saving 47.9 µs per image by eliminating seven CDM stream terminations and firmware `UPDATE` commands per round while changing host `vkQueueSubmit` wall time by 67 µs across 32 images.
- **Data service.** The filter requests 5.37 MB per image across all lanes from 294 KB of unique bytes. At the 16.32 GB/s DRAM pin bandwidth, ideal transfer times are 0.329 ms and 0.018 ms. Using one shader binary and identical outputs, clamping source reads to four rows (`fir4` vs `fir3`) reduces unique source bytes per image from 162,816 to 10,176 and image time from 0.781 ms to 0.711 ms. Because that 70.8 µs gain exceeds the 9.35 µs ideal single-read difference, repeated cache misses and memory-service latency matter, although this test does not count DRAM transfers directly.
- **Register residency.** The 216-group locality shader uses 35 temporary words per lane (rounded by Mesa to 36) plus 4 attribute words. With 28,672 usable compute-store words on BXM-4-64, register capacity caps residency at 22 concurrent 32-lane tasks. Raising only the Data Output to Unified Store (DOUTU) reservation to 76 temporary words halves that cap to 11 tasks, yet image time changes from 0.780 ms to 0.768 ms, showing no slowdown from reduced register residency in this pair. Actual resident task counts and stall causes remain unmeasured (`src/imagination/include/hwdef/rogue_hw_utils.h:369–409`, `src/imagination/vulkan/pvr_arch_pipeline.c:751–755`).

Even the four-row locality control sits 0.601 ms per image above its issue floor, and because these controls share GPU resources, their deltas cannot be summed into an additive cycle breakdown. [Source locality and residency evidence](../evidence/gpu-fir-locality.jsonl) · [Vulkan submission evidence](../evidence/gpu-vulkan-on-board.jsonl)

## The compiler runs on the board

Mesa's PowerVR driver compiles internal utility shaders at run time for clears, attachment loads and stores, blits, transfers, and partial-render stores (`imagination/vulkan/pvr_usc.c`, `pvr_arch_cmd_buffer.c`, `pvr_arch_spm.c`, `pvr_arch_mrt.c`, `pvr_transfer_frag_store.c`). Because these shaders bypass `VkPipelineCache`, the NIR and PCO compiler must be linked into the board application regardless of where application pipelines compile.

- **Compile on the board (implemented).** In the host x86-64 release build (`libvulkan_powervr_mesa.so`), total text is 12.0 MB before link-time garbage collection (9.0 MB NIR, 3.9 MB Mesa utilities, 0.45 MB SPIR-V front end, and 0.42 MB PCO in object files). On a 5.5 GHz Core Ultra 7 270K Plus host, device creation, compiling the triangle pipeline, recording, and submitting took 13 ms with 13 MB peak resident memory. On the A733 Cortex-A76, compiling the cube pipeline took 4.263 ms to 4.273 ms.
- **Compile on the host and load (future optimization).** Because `tools/gpu-vulkan.py` already runs the same BVNC driver on the host under the DRM shim, it can export a `VkPipelineCache` file for applications whose pipeline count makes startup compile time significant. The on-board compiler stays linked for internal shaders.

## Presentation writes the swapchain to memory

Mesa's Linux window-system code does not apply on SunstoneOS. Mesa exposes `VK_EXT_headless_surface` only when a display, Wayland, or X11 platform is enabled (`imagination/vulkan/pvr_physical_device.h:30-37`, `pvr_instance.c:62`), and common swapchain code assumes DRM and dma-buf paths (`vulkan/wsi/wsi_common.c`, `wsi_common_drm.c`).

- **Stage 1 renders off screen (implemented and board-demonstrated).** Applications render directly into linear `B8G8R8A8` images in host-visible ledger memory and read pixels after each fence, with no swapchain.
- **SunstoneOS WSI platform (future, stage 4).** Modelled on `vulkan/wsi/wsi_common_headless.c` (648 lines), this platform will provide `VK_KHR_surface` and `VK_KHR_swapchain` backed by linear `B8G8R8A8` ledger memory, passing the image index and completion sync to an OS present call.
- **Scan-out (future, stage 5).** The DisplayPort or HDMI owner will scan out presented linear swapchain images directly without an extra copy ([gpu-graphics.md](gpu-graphics.md)).

## Stages

The four kernel-side driver prerequisites are implemented and host-tested (and exercised on the board by the Vulkan fixtures).

1. Releasable uncached GPU ledger memory refused while mapped (`checks/umem-ledger.c`, `memory-acquire-release` in `checks/qemu-os-boot.py`).
2. Per-range GPU address-space map and unmap tracked in the ledger with MMU flushes (`checks/gpu-vm-space.py`).
3. Firmware-object heap (`drivers/gpu/pvr_fw_heap.c`) routing growth requests and reset notifications by typed firmware ID.
4. C translation of Mesa register streams (`drivers/gpu/pvr_job_stream.c`, `drivers/gpu/pvr_job_submit.c`), including binary `FENCE` and `UPDATE` handling across all three engines.

The five board-level Vulkan milestones progress as follows.

1. **Live off-screen rendering (board-demonstrated).** The Cortex-A76 compiled the cube pipeline in 4.273 ms. In run `1797928303578387728-25ad1e8e`, all 245,760 pixels across 60 frames matched `llvmpipe`, the GPU receipt counted 60 jobs, and median submit-to-fence time was 1,359.5 µs (including the paired draw). [Cube board measurement](../evidence/gpu-vulkan-on-board.jsonl)
2. **Compute and transfer (board-demonstrated).** Compute dispatches, semaphore-ordered buffer copies, the 32-tap RGBA filter, and FP16 arithmetic match their CPU references on the board, verifying both copied ranges and untouched guard words. [Board evidence](../evidence/gpu-vulkan-on-board.jsonl)
3. **Host pipeline cache (future).** Load application pipelines from a host-generated `VkPipelineCache` file and verify identical cube pixels with reduced startup compile time.
4. **Memory swapchain (future).** Implement the SunstoneOS WSI platform with linear swapchain images and present calls, verifying every presented image against `llvmpipe` directly from swapchain memory.
5. **Scan-out (future).** Connect presented swapchain images to the display owner after physical display bring-up in [gpu-graphics.md](gpu-graphics.md).
