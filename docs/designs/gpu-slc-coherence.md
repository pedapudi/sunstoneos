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
(`pvr_queue.c:697–705`). The driver documents normal device memory
cache flushing after each job for coherence (`include/pvr_drm.h:521–527`).
The firmware interface also defines a separate SLC flush and invalidate
command (`pvr_rogue_fwif.h:957–968,1159–1162`). The command formats do
not expose the internal cache operations of an ordinary job.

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
suballocates ordinary buffer objects from uncached CPU blocks. It enables
the SLC for those GPU mappings unless Mesa requests
`PVR_WINSYS_BO_FLAG_GPU_UNCACHED`. Firmware-protected parameter-manager
allocations also retain bypass. The policy follows the cache flag in Mesa
`src/imagination/vulkan/winsys/powervr/pvr_drm_bo.c:167–179` at
`86c7176d`. [SunstoneOS winsys](../../sdk/mesa/winsys/pvr_sunstone_bo.c)

The [application memory contract](../dma-memory.md) permits both CPU and
GPU writes through an uncached CPU mapping. Current write-back memory
requires an exclusive writer. Enabling CPU write-back for host-coherent
Vulkan memory requires a publication and acquisition contract for
persistent CPU mappings as well as the GPU fence.

The Vulkan filter performs 32 taps for each output channel using ordinary
storage-buffer loads and stores. PCO can emit write-back stores for
these buffer instructions without the coherent or volatile qualifier
(`src/imagination/pco/pco_trans_nir.c:187–225,1605–1614`).
The CPU rewrites the same mapped source, resets the output between five
fenced rounds and verifies every output. With the SLC enabled it matches
1,310,720 reference words and reaches 1.090 GMAC/s, 3.38% of FP32 peak.
At the same compiler and 40 KICKs, the all-bypass control measures
0.369 GMAC/s. The 2.96-fold difference tracks the cache policy, and is
consistent with reuse among overlapping source taps. Cache miss counts
and the individual costs of instruction issue, memory stalls and
firmware execution remain unmeasured. [Filter evidence](../evidence/gpu-slc-coherence.jsonl)

The compute-to-transfer fixture checks all 100 words with the SLC enabled,
including a copy that depends on shader output through a Vulkan binary
semaphore. The existing off-screen render workload matches every pixel in
its 60 llvmpipe reference frames with the same device cache flags. The
median submit-to-fence time is 709 µs. The verified receipts count two
and 60 jobs, respectively. [Cache regression evidence](../evidence/gpu-slc-coherence.jsonl)

The Mesa context switch storage uses allocator flags. In
`pvr_arch_job_context.c:1130–1136` the original call gave
`pvr_bo_alloc` winsys flags, where bit 1 names GPU cache bypass. The
allocator reads bit 1 as CPU mapping and uses bit 2 for GPU cache bypass
(`pvr_bo.h:97–118`, `pvr_bo.c:273–286`, `winsys/pvr_winsys.h:99–116`).
The SDK overlay uses `PVR_BO_ALLOC_FLAG_GPU_UNCACHED` to express the
intended bypass on the resume buffer.

## Recognition grid replay isolates writable activation leases

The raw replay has two sealed model inputs, one CPU-written activation
lease and one GPU-written output lease. The model inputs already use
the SLC. The cache experiment allows the activation lease to use the
SLC while retaining GPU read-only protection. The CPU still cleans the
written range before every kick. The output leases retain SLC bypass
and the driver invalidates their CPU lines after collection. The replay
writes each activation at the same backing address for the next job
and checks every sum and lane tag after its fence.

On the 148 original grids, the unchanged original shader moves from
2.581 to 3.287 GMAC/s when the activation lease uses the SLC. That is
20.38% of the 16.128 GMAC/s integer phase ceiling. The tiled,
predicated program moves from 2.915 to 2.950 GMAC/s, and neither of
the other coefficient-staged variants gains more than 1.4%. This
difference implicates repeated global activation reads in the original
shader's time. Padding, address generation, unpacking and memory
operations still take group slots outside the integer multiply. The
board run checks the specific cache handoff for these programs, not the
frequency of memory requests or the firmware's cache operations.
[Recognition cache evidence](../evidence/gpu-slc-coherence.jsonl)

## Publication requires an acquired fence and a cleaned input range

For a serial queue that issues one KICK per job, the pinned driver's
per-job cache contract supports a producer waiting on the previous job's
fence before writing again. The next job starts after the CPU has cleaned
the written range to the point of coherency. GPU read-only mappings
keep the device from dirtying that range. This is the pattern the
recognition activation test exercises. Establishing an opt-in for that
pattern also requires preserving the read-only ownership across aliases
and excluding in-flight access during CPU writes. The generic raw lease
policy retains its original bypass.

The optional flush command describes either a data-master context
or a range. The public wire definition leaves the range's address
domain, alignment and invalidation completion guarantee unspecified.
The pinned driver's generic KCCB wait reads the command's executed
bit (`pvr_ccb.c:394–415`). That acknowledges the control command,
while the workload's own UPDATE marks its completion. The board
vendor's alternate host driver uses command 104 for a compute context
flush without invalidation and waits for the slot result
(`services/server/devices/rgxcompute.c:1272–1337`, command number in
`include/rogue/rgx_fwif_km.h:901`). The active open interface assigns
105 to the SLC request, and its pinned job path has no explicit flush
command. The alternate path supplies no guarantee for invalidating
an input range with the active firmware.

A separate invalidate and completion wait could consume 317.8 µs per
job before eliminating the original shader's measured cache gain of
47.030 ms over 148 jobs. The tiled predicated variant's 2.302 ms gain
leaves only 15.6 µs per job. The measured warm KCCB intake alone is
about 28 µs. The comparison does not measure an SLC command's time,
and invalidating a whole context could evict reused weights as well.
[Dispatch timing](gpu-fast-path.md)
