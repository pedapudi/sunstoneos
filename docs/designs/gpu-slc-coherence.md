# PowerVR system cache and CPU buffer visibility

The GPU memory-management unit controls the system-level cache (SLC) separately
from CPU cache policy. The SLC is a 16 KiB GPU cache on the A733
(`drivers/gpu/pvr_fw_state.c:60`). The CPU and GPU transfer ownership at job
submission and fence collection.

## The raw queue tests each direction of visibility

The pinned PowerVR kernel driver in [GPU sources](../gpu.md),
`bsp/drivers/gpu/imagination` at `2ac08e8c7cdc`, describes distinct leaf bits
for SLC bypass, coherent memory and read-only access
(`pvr_mmu.c:671–683`). It clears the coherent bit and takes SLC bypass
from the buffer's flags (`pvr_mmu.c:2601–2603`). CPU mappings are
write-combined by default, with CPU-cached mappings enabled for a device
reported as DMA coherent (`pvr_gem.h:64–68`, `pvr_gem.c:349–379`).
The queue writes its data-master command and then a fence update
(`pvr_queue.c:697–705`). The firmware interface defines a separate command
for SLC flush and invalidate (`pvr_rogue_fwif.h:957–968,1159–1162`).
The published interface leaves the SLC effects of ordinary job completion
unspecified.

SunstoneOS's raw compute queue keeps the coherent bit clear and maps
each lease writable by the CPU or GPU with SLC bypass
(`platform/a733/gpu_queue.c`, `a733_gpu_queue_create`). The native driver
cleans CPU-written lines before the kick. It cleans and invalidates CPU
lines that cover the GPU output when it collects the finished fence
(`drivers/gpu/pvr_compute_queue.c:155–176`). These are CPU cache operations.
The CPU output mapping is read-only to prevent an evicted CPU store from
overwriting GPU results. [Queue cache contract](gpu-compute-queue.md#a-job-binds-leases-in-place)

The optional `gpu-slc-coherence` image creates two lease pairs in one
address space. The first pair retains SLC bypass. The second can populate
the SLC. All four CPU mappings remain write-back. For each of the four
input and output pairings, the CPU writes 512 sequence-dependent words
to the same input range and submits the established vector-add program.
It checks every one of the 256 output words after each fence. Those reads
also populate the CPU output cache before reuse. Each case runs 64 jobs.
The active input and output span across the entire probe is 6 KiB.
The host decoder separates the two transfer directions, including the
first mismatching word and whether it matches an earlier submission.

Build `sunstone-a733-os-gpu-slc-coherence` with
`SUNSTONE_APPLICATION=gpu-slc-coherence` and `SUNSTONE_A733_OS_GPU=ON`.
Use `apps/gpu-slc-coherence/host.py` as the application decoder and a
128-byte result record. The shader uses normal loads and write-through
stores. Mesa's PCO selects both modes for the raw DMA intrinsics, which
carry no access qualifier (`src/compiler/nir/nir_intrinsics.py:3289–3293`,
`src/imagination/pco/pco_trans_nir.c:187–225,2739–2767` in `86c7176d`).

All 65,536 result words matched at 1008 MHz, including the normal-load
input and write-through output paths with SLC enabled. Mean kick-to-done
times were 89.062 µs with both spans bypassed and 88.328 µs with both
cached. The timing ranges overlap. This qualifies the tested visibility
at fixed addresses. The firmware's internal cache operations remain
unobserved. [SLC coherence evidence](../evidence/gpu-slc-coherence.jsonl)

## Vulkan host mappings require bidirectional ownership

Mesa reports host-coherent memory in the Vulkan driver. Its winsys
suballocates ordinary buffer objects from uncached CPU blocks, and its
GPU maps bypass the SLC
(`sdk/mesa/winsys/pvr_sunstone_bo.c:79–105,298–324`).
The [application memory contract](../dma-memory.md) permits both CPU and
GPU writes through an uncached CPU mapping. Current write-back memory
requires an exclusive writer. Enabling CPU write-back for Vulkan memory
requires a way to observe host writes and acquire GPU writes across all
legally synchronized access patterns, including persistent maps. The raw
queue's per-job binding ranges express its specific ownership rules and
are insufficient to establish the Vulkan contract.
