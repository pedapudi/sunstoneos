# Design: Mesa's PowerVR Vulkan driver on the board

The A733 runs Mesa's static PowerVR Vulkan driver from the application image area. It compiles the rotating cube's graphics pipeline on the Cortex-A76 and renders all 60 off-screen frames with a byte-identical llvmpipe comparison. Host checks cover concurrent contexts, free-list growth, reset routing, GPU VM range edits and C translation of Mesa render, compute and transfer submissions. [Vulkan board evidence](../evidence/gpu-vulkan-on-board.jsonl)

Readers are assumed to know Vulkan, the Rogue job model and [gpu-graphics.md](gpu-graphics.md). Mesa paths are relative to `src/` at the pinned revision `86c7176d` (`tools/gpu-conformance.py`, MIT licence). Host figures come from that revision's release build in `~/.cache/sunstoneos/build/gpu-vulkan/`.

## Mesa splits the driver at `struct pvr_winsys_ops`

The device-independent driver (`imagination/vulkan/pvr_*.c`) builds command streams, firmware stream records, PDS and USC programs, HWRT dataset arguments and free-list parameters. It reaches the kernel only through the 27 operations of `struct pvr_winsys_ops` (`imagination/vulkan/winsys/pvr_winsys.h:358-453`). `pvr_winsys_create` (`imagination/vulkan/winsys/pvr_winsys.c:51`) picks the DRM implementation (`imagination/vulkan/winsys/powervr/`, 2,476 lines), which turns each operation into a drm/imagination ioctl. Synchronisation is a separate interface, `struct vk_sync_type` (`vulkan/runtime/vk_sync.h`), which the DRM winsys fills with DRM syncobjs (`imagination/vulkan/winsys/powervr/pvr_drm.c:706`, `vulkan/runtime/vk_drm_syncobj.c`). File names in the table below are in `imagination/vulkan/winsys/powervr/`.

The SunstoneOS winsys replaces `winsys/powervr/` and runs in the application at EL0. The winsys allocates buffer objects and GPU virtual addresses at EL0. It asks the EL1 GPU service to publish mappings, manage firmware objects and submit jobs through `ss_gpu_vk_call`.

| Winsys operation (DRM ioctl) | SunstoneOS driver call | Gap |
| --- | --- | --- |
| `device_info_init`, `get_heaps_info` (`DEV_QUERY` GPU, runtime, quirks, enhancements, heaps, static data areas; `pvr_drm.c:276-555`) | constants of the one firmware image: `PVR_FW_A733_BVNC`, the firmware's runtime configuration, drm/imagination's heap layout | The winsys uploads the static programs when it creates the device heaps. |
| `buffer_create`, `buffer_destroy` (`CREATE_BO`, `DESTROY_BO`; `pvr_drm_bo.c`) | pages placed by the winsys in 2 MiB blocks from `ss_memory_acquire` with `SS_MEMORY_UNCACHED` and both GPU bits; an empty block goes back with `ss_memory_release` | none: see "GPU memory" below |
| `buffer_map`, `buffer_unmap` (`GET_BO_MMAP_OFFSET`, `mmap`) | none: ledger memory is mapped in the application at its physical address | none |
| `heap_alloc`, `heap_free` | in the winsys, as in Linux (`winsys/pvr_winsys_helper.c`) | none |
| `vma_map`, `vma_unmap` (`VM_MAP`, `VM_UNMAP`) | `a733_gpu_space_map`, `a733_gpu_space_unmap_begin` and `_end` (`include/a733_gpu_space.h`) over a live table set (`pvr_gpu_vm_map`, `pvr_gpu_vm_unmap` in `drivers/gpu/pvr_gpu_vm_space.c`), with the MMU flush before the next kick and between the two halves of an unmap (`pvr_gpu_service_mmu_flush`) | The service admits exact ranges and retains the backing through the flush. |
| `free_list_create`, `free_list_destroy` (`CREATE_FREE_LIST`) | `pvr_replay_free_list`, growth by `pvr_replay_grow`, release by CLEANUP (`drivers/gpu/pvr_replay.c`, `platform/a733/gpu_render.c`) | The service creates and retires objects by ID. |
| `render_target_dataset_create`, `_destroy` (`CREATE_HWRT_DATASET`) | `pvr_replay_hwrt` takes the same arguments | The service creates and retires objects by ID. |
| `render_ctx_create`, `render_ctx_destroy` (`CREATE_CONTEXT` render) | `pvr_render_context_build` and two client rings (`pvr_cccb_init`); CLEANUP of both contexts | The service creates and retires objects by ID. |
| `render_submit` (geometry, partial render, fragment) | `pvr_job_stream_decode`, `pvr_job_kick_render_pair` and `pvr_job_kick_fragment` | Live submissions use the same command encoders as replay. |
| `compute_ctx_create`, `compute_submit`, optional aggregate compute submit | `pvr_compute_context_build` and `pvr_job_append_dispatch` | Each Mesa compute context owns its CDM ring and context-switch state. One KICK publishes the accepted task and update pairs that fit in the ring. |
| `transfer_ctx_create`, `transfer_submit` | `pvr_job_kick_stream` on a private TQ3D fragment ring | The worker validates the whole batch before accepting it and places the wait on its first command and the signal on its last. |
| `null_job_submit` | Service-side asynchronous join of waits and a signal | The winsys provides `vk_sync_type` over binary and 64-bit timeline payloads. |
| `buffer_create_from_fd`, `buffer_get_fd` (dma-buf) | not offered: one application per image | none |

**GPU memory.** The CPU maps application memory in 2 MiB blocks (`app_space_set_access` in `kernel/appmem/app_region.c`), so `ss_memory_acquire` hands out whole blocks, and the winsys places page-granular buffers inside them with Mesa's range allocator (`util/vma.h`), as the DRM winsys places buffer addresses in its heaps (`imagination/vulkan/winsys/pvr_winsys_helper.c`). Mesa exposes one memory type, host-visible and host-coherent (`imagination/vulkan/pvr_physical_device.c:1252-1256`), so the blocks are uncached: CPU stores reach memory without maintenance, and the CPU and the GPU may both write them. Write-back memory still refuses CPU write together with GPU write, because an evicted CPU line would overwrite GPU output. `ss_memory_release` gives back a block unless a GPU address space maps it: the ledger keeps a record of every device mapping (`umem_map`, `umem_device_maps` in `include/umem.h`), and the compute queue records each lease there for the rest of the session, since its map never changes. A winsys context's address space records each range it maps (`platform/a733/gpu_space.c`). An unmap clears the table entries first. The record stays until an MMU flush that started after the clear has completed, so the ledger cannot hand the memory to another user while the GPU's MMU may still hold a translation. Table pages stay with the space until it is discarded, for the same reason.

**Firmware context lifetime.** `pvr_fw_heap_alloc` takes pages from the unified allocator, finds space among the live firmware mappings and skips the MIPS and firmware configuration reservations. The GPU worker publishes the edited page-table lines and waits for the MMU-cache command before kicking a new context. Typed firmware IDs identify a free list or render context for growth and reset notifications. CREATE can place independent live targets in disjoint work ranges of the same application lease. The number of targets depends on available memory and firmware address space. RELEASE waits for each CLEANUP, clears the old PTEs and waits for a full translation flush before freeing the pages. Unknown device state retains the backing. [Firmware heap interface](../../include/pvr_fw_heap.h)

A render or compute context can join a VM after another target has run.
Firmware assigns the page catalogue register in the shared VM record
(`pvr_rogue_fwif.h:594–615`). The driver checks the catalogue address against
the root it owns and leaves the register untouched. Only a fresh VM requires
the unallocated marker. The reference driver initializes that marker in
`pvr_vm.c:520–527` and links queues to the existing record in
`pvr_queue.c:1062–1077`.

**Synchronization.** Each Mesa engine job accepts binary waits and signals. The firmware FENCE precedes the task and UPDATE follows it. Geometry and partial render share a kick, with a separate FENCE_PR dependency on geometry. A Vulkan timeline uses 64-bit values. Mesa passes timeline waits and signals through asynchronous null-job submissions. A wait for a value already reached must succeed even after a greater signal, and a future wait must allow the signalling queue to submit. The service keeps the timeline value in a 64-bit host record. An asynchronous join holds references to its input generations until the last wait passes. Binary reset and move preserve words already referenced by jobs. The final fragment signals its captured binary fence and its queue timeline in one UPDATE. The winsys implements `vk_sync_type` with the same service records. [Mesa's submission path and firmware layout](gpu-vulkan-streams.md)

On the A733, ordinary FENCE (212) waits for equality. A word advanced to 2 leaves a wait for 1 pending. The SDK must resolve a surpassed Vulkan timeline value in the service and give firmware an immutable binary generation. A CPU signal publishes the required value before notifying the firmware scheduler. [FENCE board measurement](../evidence/gpu-vulkan-on-board.jsonl)

## Mesa's run-time needs map onto the SDK

| Need | Mesa's use | SunstoneOS |
| --- | --- | --- |
| Threads | C11 threads over pthreads (`c11/impl/threads_posix.c`), used by `util_queue` and the optional submit thread (`vulkan/runtime/vk_queue.c`) | a C11 threads implementation over FreeRTOS tasks created from an application task, which inherit its address space; with a native timeline and the disk cache off, a frame needs no extra thread |
| Mutexes, condition variables, once | `simple_mtx` on futexes, or `mtx_t` when futexes are absent (`util/simple_mtx.h`, `util/futex.h`); `cnd_t`; `u_rwlock` | FreeRTOS mutexes and task notifications, as the SMP newlib locks are (`runtime/newlib_smp.c`); no futex |
| Thread-local storage | `__thread` in `util/os_misc.c`, `u_call_once.c`, `u_debug.c` | the driver and C11 runtime use native ELF TLS. The image must give each task its own TLS block and restore `TPIDR_EL0` on a switch. |
| CPU mapping of GPU memory | `mmap` of a buffer object (`util/os_mman.h`) | not needed: ledger memory is already mapped. Mesa's one memory type is host-coherent, so the CPU maps it non-cacheable ([gpu-graphics.md](gpu-graphics.md), memory model) |
| Memory allocator | `malloc`, `calloc`, `realloc`, aligned allocation | newlib's allocator; its heap grows from the ledger in 2 MiB steps (`runtime_heap_grow`, [application-memory-layout.md](application-memory-layout.md)) |
| Shader cache on disk | `util/disk_cache_os.c`: directories, `mmap`, `flock`, `rename` | disabled at build (`-Dshader-cache=disabled`, as on the host). A `VkPipelineCache` blob is read and written with the POSIX-like file calls (`include/sunstone_fs.h`) that mimus also uses |
| Environment, clock, debug output | `os_get_option`, `clock_gettime`, `fprintf(stderr)` | the BVNC opt-in described below, the generic counter and the application's log |
| Loading | the Vulkan loader and `dlopen` | none: the application links the driver statically and calls `vk_icdGetInstanceProcAddr` |
| Code size | static AArch64 Vulkan driver and runtime | the application image area holds the linked code, read-only data and writable data in separate blocks. The program headers give the loaders their extents. |

### Cross-build and first application link

The SDK builds the native generators separately from the AArch64 driver. It
uses Mesa's release build with the SunstoneOS winsys, a static ICD, no window
system and no disk shader cache. The shared Mesa shader compiler and register
stream producer come from the pinned source. The static link resolves available
Mesa dispatch entries before discarding unused sections. The driver and fixture
link into the application image area. The runtime shim links with newlib in the
core, and the scheduler allocates a separate ELF TLS block for each task.
[Build and link commands](../../sdk/mesa/README.md)

The driver link retains 2,881,472 bytes of text, 7,885,013 bytes of read-only
data, 9,028 bytes of initialized writable data and 9,121 bytes of zeroed data.
The SDK manifest records these section totals. The ELF program headers give
the loader separate executable, read-only and writable application segments.
[Application memory layout](application-memory-layout.md)

The winsys exposes one BXM-4-64 GPU. It creates a GPU
address space per logical device, populates the heaps and submits the
geometry, partial and final fragment stages with retained binary fences.
Parameter-manager list entries live in private kernel-backed buffers. The
application supplies GPU virtual addresses and cannot change those entries
through a CPU map. The winsys also creates distinct compute and transfer contexts
and submits Mesa's control streams through the same worker. The host Vulkan
fixture captures both engine streams and waits for both fences. The firmware
model checks their command ordering, completion and cleanup.
[Compute and transfer fixture](../../apps/vulkan-compute-transfer/README.md)

The pinned driver treats this BVNC as experimental. The fixtures set Mesa's
`PVR_I_WANT_A_BROKEN_VULKAN_DRIVER` option before opening the instance
(`imagination/vulkan/pvr_physical_device.c:1252-1261`).

The cube waits until the CPU clock is ready (`ss_clock_ready()`) and not throttled, then times `vkCreateGraphicsPipelines`
with an empty pipeline cache. It records two command buffers in one pool.
Each targets a separate framebuffer and uses its own graphics queue and
fence. Mesa clears the previous submission's syncs at the start of a
queue submit (`pvr_arch_queue.c:957–1002,1135–1144`). Using separate
queues lets the second draw supply a dependency for the first.

The first draw waits at the vertex shader for the next timeline value.
The application checks its fence before submitting the second draw,
which signals that value. After both fences signal, the application checks
that the timeline advanced by one and compares the pixels.
The one-queue llvmpipe reference omits the reverse dependency. The decoder
distinguishes discrepancies near edges from discrepancies in the interior.
[Cube inputs and result format](../../apps/vulkan-cube/README.md)

The optional workload keeps a resident NPU graph on CPU1. It submits
one job before each pair of draws. The speech case uses graph 96 of
the [Mimus corpus](../status/mimus.md#transcript-differences) and alternates
the first and last subsampling tiles of recording 30. The two simulator
references differ at 22,518 of 22,528 elements. Each submission must
overwrite the output and match all 45,056 bytes, including padding.

The sustained run keeps both queues, framebuffers and the resident graph
open for 360 rotations. Its first rotation ends at timeline value 2³² − 1.
The next pair waits for 2³². On port 3-3 every first fence was pending
before the second submit and every counter read matched. All 88,473,600
pixels across 21,600 frames and all 10,800 speech outputs matched.

Vulkan initialization through NPU queue close took 94.659 s. In every
pair the application submitted the first draw after NPU acceptance and
observed both fences by the NPU interrupt. The overlapping requests
accounted for 19.743 s. The longest draw interval was 2.099 ms and
the longest NPU acceptance-to-interrupt interval was 5.304 ms.
These intervals include software delays and cannot isolate simultaneous
hardware execution.
[Sustained run](../evidence/gpu-vulkan-on-board.jsonl) `1797957654246664993-b95cc29b`

The [thermal comparison](../evidence/gpu-vulkan-on-board.jsonl)
`1797958268248691137-d95583cd` reused all eight inputs on 3-3. The OS
records the last reading before Vulkan initialization and then samples
every 125 ms through queue close. All 758 readings covered five fresh
channels at NORMAL. In 94.654 s the application matched all frames and
speech outputs again. Requests overlapped for 19.739 s. Thermal
equilibrium remains open.

The [cooling check](../../apps/vulkan-cube/README.md#observe-cpu-cooling-between-draw-pairs)
keeps both Vulkan queues and the resident graph open across a 44 °C
CPU test trip. On 3-3 the application can pause between pairs while the
NPU finishes a job and resume drawing at the restored CPU rates.
[Application pause](../evidence/gpu-vulkan-on-board.jsonl) `1797967938495681619-e7e0ee5b`

To test submission during cooling, the main task starts drawing as
soon as the NPU accepts the paired job. The bench image samples the
thermal policy immediately before and after the first successful
`os_gpu_vulkan_admit` call in the selected pair. On 3-3 the entry
sample showed CPU-L throttling at 44.144 °C. The NPU interrupt arrived
during the interval. The worker still observed throttling after acquiring
the matching output. The return sample showed NORMAL at 41.168 °C,
168.597 ms after the entry sample. Both fences signaled and the CPU
owner reported top rates. All 2,040 frames and 1,020 speech outputs
matched, including a further rotation on the same queues.
The interval can include scheduling delays. Establishing whether the
driver actually blocked the task requires observing its wait and wake.
[Admission record](../evidence/gpu-vulkan-on-board.jsonl) `1797969251142204379-9dc42682`

On port 3-1 both draw fences completed before the corresponding NPU
interrupt in all 30 pairs. The median NPU acceptance-to-IRQ interval
was 5.294 ms. Draw submission through fence observation occupied a median
1.832 ms inside that interval. The single-input ShuffleNetV2 case
checks two saturated bytes, so use the
alternating inputs to check output freshness.
[Board records](../evidence/gpu-vulkan-on-board.jsonl) `1797955774100901580-bb9fcec5`
and `1797954021670157014-fc942137`.

## Vulkan compute throughput

An application can pass consecutive compute command buffers to one
`vkQueueSubmit`. Mesa groups compute tasks in that run when the winsys
supports an aggregate submit. The driver preserves the first external wait,
orders each task and its timeline update, and signals the submission after
the last update. The ring has room for eight filter tasks in one publication.
Render, transfer and explicit event operations bound the aggregation.
[Command translation and firmware ordering](gpu-vulkan-streams.md)

The RGBA filter uses one 32-tap loop over a storage buffer. Mesa proves the
trip count and keeps the unroll inside NIR's expansion budget. PCO steers
an FMAD result toward the color of the preceding accumulator when the
allocation graph permits it. The grouper pairs instructions whose physical
registers, source encodings and predicates allow both phases. The compiler
also combines input loads after unrolling. The generated shader uses
208 groups per invocation, with 64 dual FMAD groups and 16 data-wait groups.
It has a whole-shader issue ceiling of 9.925 GMAC/s at 1008 MHz.
[The fixture and exact output comparison](../../apps/vulkan-compute-transfer/README.md)

The 16 KiB system-level cache serves ordinary Vulkan BOs unless Mesa
requests uncached device access. Their CPU mappings remain uncached and
the firmware-owned context and parameter backing retain the requested
device cache policy. The filter rewrites its CPU input and output allocations
between fenced rounds to check visibility at the same addresses.
[Cache policy and independent coherence measurements](gpu-slc-coherence.md)

| Filter configuration | GMAC/s | Measured time for 32 images | `vkQueueSubmit` wall time | KICKs for all 40 jobs |
| --- | ---: | ---: | ---: | ---: |
| Separate kicks, looped shader, SLC bypass | 0.3687 | 91.011 ms | 4.948 ms | 40 |
| Batch, looped shader, SLC bypass | 0.3779 | 88.802 ms | 1.003 ms | 5 |
| Batch, compiler optimized, SLC bypass | 0.5902 | 56.853 ms | 1.006 ms | 5 |
| Separate kicks, looped shader, SLC enabled | 1.0897 | 30.791 ms | 4.916 ms | 40 |
| Batch, compiler optimized, SLC enabled | 1.3397 | 25.046 ms | 0.999 ms | 5 |

All configurations pass 1,310,720 exact output comparisons. With all
three changes, mean time per measured image is 0.783 ms. The ideal issue
time is 0.106 ms. The following controls isolate changes to its 0.677 ms
remainder.

**Submission and firmware framing.** Across 32 timed images, eight
individual queue calls per round take 32.395 ms and one call per round
takes 25.045 ms. The paired test uses the same recorded command buffers.
Each of the 28 removed submission boundaries saves an average 262.5 µs,
including the scheduling and backpressure induced by the extra boundaries.
With one call and one KICK in both conditions, recording the eight
dispatches into one command buffer reduces 25.102 ms to 23.569 ms.
The resulting single CDM task avoids seven stream terminations and
firmware UPDATEs per round. This saves 47.9 µs per image. Host
`vkQueueSubmit` wall time changes by 67 µs across the 32 images. The
combined stream still takes 0.737 ms per image.

**Data service.** The shader requests 5.37 MB per image across all lanes,
with 294 KB of distinct bytes. At the 16.32 GB/s DRAM pin rate, the
corresponding ideal transfer times are 0.329 ms and 0.018 ms. Cache and
coefficient reuse determine how often the GPU transfers those bytes and
how the resulting waits overlap instruction issue. An address-mask
control uses one binary and identical output values. Restricting the
source to four rows reduces unique source bytes per image from 162,816
to 10,176 and time from 0.781 to 0.711 ms. The 70.8 µs saving is greater
than the 9.35 µs change in the ideal transfer time for one read of each
source byte. The timing is sensitive to repeated data requests and
their service latency. The test gives no direct count of cache misses
or transfers at the DRAM pins.

**Register residency.** The same 216-group shader uses 35 temporary
words per lane. Mesa rounds the allocation to 36 and requests four
attribute words. The BXM compute store has 28,672 usable words, giving a
register-capacity upper bound of 22 concurrent 32-lane tasks. A diagnostic
changes only the DOUTU reservation to 76 temporary words, lowering that
upper bound to 11. The ordinary reservation takes 0.780 ms per image and
the larger one takes 0.768 ms. Lowering the cap gives no slowdown in this
pair. The actual number of resident tasks and any stall cost at that
residency remain unmeasured. See pinned Mesa
`src/imagination/include/hwdef/rogue_hw_utils.h:369–409` and
`src/imagination/vulkan/pvr_arch_pipeline.c:751–755`.

The locality control still takes 0.601 ms per image above its own issue
floor. The controlled differences share GPU resources and cannot be summed
into a cycle breakdown. [Source locality and residency evidence](../evidence/gpu-fir-locality.jsonl)
[Vulkan submission evidence](../evidence/gpu-vulkan-on-board.jsonl)

## The compiler runs on the board

The driver compiles its own internal shaders while it runs: clears, attachment loads and stores, transfers and partial-render stores are built with NIR and compiled through PCO in `imagination/vulkan/pvr_usc.c`, `pvr_arch_cmd_buffer.c`, `pvr_arch_spm.c`, `pvr_arch_mrt.c` and `pvr_transfer_frag_store.c`. These shaders do not pass through the pipeline cache. The compiler is therefore linked into the application in either option; the options differ only in where application pipelines compile.

- **Compile on the board.** The release build's text is 12.0 MB in the x86-64 shared library (`libvulkan_powervr_mesa.so`). Its objects hold 9.0 MB for NIR, 3.9 MB for Mesa's utilities, 0.45 MB for the SPIR-V front end and 0.42 MB for PCO, before the linker removes unused code. On the host, a run that creates the device, compiles the triangle's two-stage pipeline, records and submits takes 13 ms on a 5.5 GHz Core Ultra 7 270K Plus core, with 13 MB peak resident memory, most of it the mapped library. Stage 1 measures the compile time on the Cortex-A76.
- **Compile on the host and load.** `tools/gpu-vulkan.py` already runs the driver on the host for this BVNC under Mesa's DRM shim. It can write the application's `VkPipelineCache` data as an input file, so application pipelines load in the time of a hash lookup. The code size stays, because internal shaders still compile on the board.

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
4. Translation of Mesa's firmware stream records into firmware commands in C (`pvr_stream_process` in drm/imagination), including its FENCE and UPDATE commands. The board verifies ordinary FENCE equality and binary UPDATE on render. Host checks cover the stream translation for all three engines.

The Mesa build for the board follows, then the stages below. Each stage ends with one board run that confirms a prediction.

1. **Live off-screen rendering.** The A76 compiled the pipeline in 4.273 ms.
   In run `1797928303578387728-25ad1e8e`, all 245,760 pixels across 60
   frames matched llvmpipe. The GPU receipt counted 60 jobs. The median
   time from submit to observing the fence was 1,359.5 µs, including work
   for the other draw. [Cube board measurement](../evidence/gpu-vulkan-on-board.jsonl)
2. **Compute and transfer.** Vulkan dispatches and buffer copies through the compute and transfer contexts. The filter and the compute-to-transfer test match their CPU references. The latter finishes both jobs and checks both the copied range and the untouched guard words. [Board evidence](../evidence/gpu-vulkan-on-board.jsonl)
3. **Host pipeline cache.** Application pipelines load from a `VkPipelineCache` written on the host. Proof: identical cube pixels and a start-up time without the pipeline compile.
4. **Memory swapchain.** The SunstoneOS WSI platform with linear swapchain images and present calls. Proof: each presented image equals llvmpipe's frame, read from swapchain memory with no copy by the application.
5. **Scan-out.** The display owner scans out presented images, after the display bring-up of [gpu-graphics.md](gpu-graphics.md)'s second milestone.
