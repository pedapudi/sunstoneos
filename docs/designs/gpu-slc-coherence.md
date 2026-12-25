# PowerVR system cache and CPU buffer visibility

The PowerVR BXM-4-64 Memory Management Unit (MMU) controls its on-chip 16 KiB
System-Level Cache (SLC, `drivers/gpu/pvr_fw_state.c:60`) independently of the
ARM64 CPU's cache policy. Because the A733 does not maintain hardware cache
coherence between the CPU caches and the GPU SLC, the CPU and GPU transfer
buffer ownership explicitly at job submission and fence collection. Board runs
on port 3-1 verify visibility across raw compute queues, Vulkan compute and
graphics, and recognition grid replay.
[SLC coherence evidence](../evidence/gpu-slc-coherence.jsonl)

## The raw queue tests each direction of visibility

The pinned PowerVR Linux driver (`bsp/drivers/gpu/imagination` at
`2ac08e8c7cdc`) defines separate GPU page-table leaf bits for SLC bypass,
cache coherence, and read-only access (`pvr_mmu.c:671–683`). It leaves the
coherent bit clear and sets SLC bypass only from per-buffer flags
(`pvr_mmu.c:2601–2603`), using write-combined CPU mappings by default and
cached CPU mappings only on DMA-coherent platforms (`pvr_gem.h:64–68`,
`pvr_gem.c:349–379`). Every submitted job places its data-master command before
its timeline `UPDATE` (`pvr_queue.c:697–705`), relying on firmware to flush
device caches after each job before advancing the timeline
(`include/pvr_drm.h:521–527`). Although the firmware Application Binary
Interface (ABI) also defines an explicit SLC flush-and-invalidate command
(`pvr_rogue_fwif.h:957–968,1159–1162`), normal submissions do not emit it.

In SunstoneOS, the raw compute queue enables the SLC on application data leases
while keeping the hardware coherent bit clear (`platform/a733/gpu_queue.c`,
`a733_gpu_queue_create`). Before kicking a job, the CPU cleans CPU-written
input cache lines to the Point of Coherency (`DC CVAC`). After firmware
advances the timeline `UPDATE`, the collecting task cleans and invalidates the
CPU cache lines covering the GPU-written output range (`DC CIVAC` in
`drivers/gpu/pvr_compute_queue.c`, `finish_job_output`). Because CPU mappings
for GPU-written leases stay read-only, those cache lines never hold dirty CPU
stores. [Queue cache contract](gpu-compute-queue.md#a-job-binds-leases-in-place)

To verify both transfer directions on physical silicon, the optional
`gpu-slc-coherence` image (`-DSUNSTONE_APPLICATION=gpu-slc-coherence`, decoded
by `apps/gpu-slc-coherence/host.py` with a 128-byte result record) maps two
lease pairs in one GPU address space, one with SLC bypass enabled and one with
the SLC enabled, while keeping all four CPU mappings write-back. For each of
the four input/output cache pairings, the CPU rewrites 512 sequence-dependent
words at the same address, runs the vector-add shader (which uses normal loads
and write-through stores emitted by Mesa's PCO compiler for raw DMA intrinsics,
`pco_trans_nir.c:187–225,2739–2767` at `86c7176d`), and verifies all 256 output
words across 64 iterations (6 KiB total active span).

All 65,536 checked output words matched at 1008 MHz across every pairing. Mean
kick-to-done times overlapped closely (89.062 µs with both spans bypassed and
88.328 µs with both cached), confirming bidirectional visibility at reused
addresses under the firmware's per-job cache contract.

## Vulkan host mappings require bidirectional ownership

Mesa's Vulkan driver advertises host-coherent memory types. In SunstoneOS, the
Vulkan window-system layer ([sdk/mesa/winsys/pvr_sunstone_bo.c](../../sdk/mesa/winsys/pvr_sunstone_bo.c))
suballocates ordinary buffer objects from uncached CPU memory (MAIR `0x44`)
while enabling the GPU SLC unless Mesa passes `PVR_WINSYS_BO_FLAG_GPU_UNCACHED`
or allocates firmware-protected parameter-manager buffers (following
`pvr_drm_bo.c:167–179` at `86c7176d`). Using uncached CPU mappings satisfies the
[application memory contract](../dma-memory.md) for buffers written by both CPU
and GPU, whereas CPU write-back mappings require an exclusive writer.

On the 32-tap RGBA Vulkan compute filter (whose storage-buffer instructions
allow PCO write-back stores, `pco_trans_nir.c:1605–1614`), the CPU rewrites
the same mapped input and clears the output between five fenced rounds. With
the SLC enabled, all 1,310,720 output words matched at 1.090 GMAC/s (3.38% of
FP32 peak), compared with 0.369 GMAC/s under all-bypass control at the same
compiler and 40 KICKs (a 2.96× speedup consistent with overlapping filter-tap
reuse). The Vulkan compute-to-transfer fixture verified all 100 words across a
binary semaphore with the SLC enabled, and offscreen Vulkan cube rendering
matched all 60 `llvmpipe` reference frames at 709 µs median submit-to-fence.

Separately, the Mesa SDK overlay corrects a flag mismatch in upstream
`pvr_arch_job_context.c:1130–1136`, passing `PVR_BO_ALLOC_FLAG_GPU_UNCACHED`
(bit 2) instead of a winsys flag (bit 1) so the context-switch resume buffer
keeps its intended GPU cache bypass.

## Recognition grid replay isolates writable activation leases

In the 148-grid recognition replay (`apps/gpu-linear-replay`), model weights
already use the SLC while output leases keep SLC bypass. Allowing the
CPU-written activation lease to populate the SLC (while keeping GPU read-only
protection and cleaning CPU lines before every kick) raised the original
unmodified recognition shader from 2.581 GMAC/s to 3.287 GMAC/s (20.38% of the
16.128 GMAC/s integer ceiling), with every sum and lane tag verified at reused
backing addresses. The tiled, predicated shader moved only slightly (from
2.915 to 2.950 GMAC/s), implicating repeated global activation reads in the
original shader's runtime.

## Publication requires an acquired fence and a cleaned input range

Every caller must acquire the previous job's fence before rewriting an input
range. In a multi-dispatch batch, the queue emits separate compute and `UPDATE`
commands before one `KICK`. Allocations keep a single cache policy and identity
address across contexts, uncollected output ranges block overlapping
submissions, and recovery retains mappings while discarding in-flight work
until isolation finishes. Both `apps/gpu-contexts` (reusing ranges across
context destroy and recreate) and `apps/gpu-lifecycle` (timeout recovery)
verified cached visibility on port 3-1. The separate firmware `SLCFLUSHINVAL`
command remains unused because its range alignment and context selection rules
are unspecified in the published open-firmware interface.
