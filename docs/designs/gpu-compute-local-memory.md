# Per-workgroup GPU local memory

Per-workgroup on-chip local memory is implemented, host-tested, and
board-qualified on port 3-1 for trusted compute programs with 32 work items per
workgroup. The original tiled matrix multiplication (GEMM) board qualification
(`1793566602125877874-e604614d` with 384 bytes of local memory against the
global-memory control `1793566402339564949-f2aad6a6`) is recorded in
[gpu.jsonl](../evidence/gpu.jsonl), alongside later cooperative local-memory
GEMM and convolution runs in [gpu-compute-layout.md](gpu-compute-layout.md).

This design assumes familiarity with GPU compute workgroups, command streams,
and C memory ownership. In PowerVR hardware, a coefficient is a 32-bit word in
the Unified Shading Cluster's (USC) on-chip common store. The compiler uses one
per-workgroup coefficient allocation to hold both system values (such as
workgroup IDs) and mutable OpenCL `__local` memory. A separate hardware
shared-register bank holds pipeline-wide constants.

## Local memory occupies the per-workgroup coefficient allocation

The pinned Mesa compiler implements OpenCL shared-memory accesses in two ways.

- `pco_trans_nir.c` translates `load_shared` and `store_shared` intrinsics into
  coefficient reads and writes through `trans_load_common_store` and
  `trans_store_common_store`. Variable offsets use indexed common-store
  instructions (`cfN[idx0]`) and never touch device DRAM.
- `pco_nir.c` falls back to global DRAM backing when a shader exceeds the
  common-store spill threshold, causing `pco_nir_io.c` to insert a shared base
  pointer and ordinary global loads and stores. SunstoneOS's local-memory
  compiler profile refuses any program that spills local memory to global DRAM.

Mesa's compute allocator (`pvr_alloc_cs_shmem` in `pvr_arch_pipeline.c`) places
local-memory words immediately after the system-value coefficient range, adds
their count to `common.coeffs`, and leaves `common.shareds` at zero for the
admitted profile. The allocation is private to each workgroup and disappears
when the workgroup finishes. The runtime allocates no DRAM buffer for it.

The Compute Data Master (CDM) reserves common-store space through `KERNEL0`'s
`usc_common_size` field in 64-byte (16-word) units. The resource encoder
reserves `ceil((system_words + local_words) / 16)` units and leaves
`KERNEL1.usc_common_shared` clear to select coefficients. For example, three
system words plus 96 local words reserve seven units (448 bytes), where 384
bytes hold local variables and the remainder covers system values and 64-byte
alignment.

The Allwinner A733 BXM-4-64 MC1 row (BVNC `36.56.104.183`) has 19,456
common-store words, one phantom, and six pixel tiles in flight. Mesa's
allocation model subtracts 1,024 reserved words and 6,144 partition words, and
silicon erratum BRN44079 caps the resulting region at 11,264 words. The six
pixel tiles reserve 1,024 words each, and vertex shared registers reserve
another 1,024 words, while enhancement ERN38748 clears the pending
shared-register reserve. Because this chip row supports compute overlap and has
neither BRN48492 nor ERN38020, 4,096 coefficient words remain available for
compute. That limit matches the CDM hardware encoding ceiling of 256 64-byte
units. The raw compute queue admits up to 4,096 total common-store words and
subtracts each program's system-value words to bound local memory.

Mesa's command-stream generator excludes coefficient storage from firmware
shared-register context save and restore, because the hardware context-switch
contract prevents preemption mid-workgroup. Existing firmware context objects
therefore support local-memory lifetimes without additional backing pages.

## Compiler metadata defines the admitted resources

Running `tools/gpu-program-compile.py compile --profile 4 --queue-program`
produces a compiled compute program and its immutable `gpu_queue_program`
descriptor. Older package wire formats continue to support only their existing
profiles.

The host compiler adapter uses Mesa's pinned compute system-value and
local-memory allocators. It preserves OpenCL `__local` variables until PCO
assigns their 32-bit byte offsets, omitting the usclib frontend's earlier local
layout pass so variables are never allocated twice. All other address spaces
keep the standard frontend lowering.

By default, the usclib tool passes a zero runtime local-memory limit. The
adapter overrides that limit with the 4,096-word hardware ceiling during
compiler selection. The offline compiler profile caps the total at 4,095 words
because the PCO precompiled header stores the coefficient count in a 12-bit
field. The profile also rejects compiler-selected global backing, implicit zero
initialization, register spilling, private scratch memory, atomics, library
calls, samplers, and nonzero entry offsets.

The generated `gpu_queue_program` descriptor carries five local-memory fields.

| Field | Contract |
| --- | --- |
| `abi` | `GPU_QUEUE_ABI_LOCAL` |
| `coefficients` | Three system words, or seven when group counts are read |
| `local_words` | Compiler-derived local range, at most 4,095 words minus system words |
| `barriers` | Zero, or `GPU_QUEUE_BARRIER_TASK` |
| `local_size` | Two dimensions with product 32 and third dimension equal to 1 |

The compiler export verifies that the local range begins immediately after the
system words and that the compiler's total coefficient count equals their sum.
An instrumented compiler build must emit identical shader bytes to an
uninstrumented build using the same adapter. The compiler manifest records both
executable hashes and the adapter source identities.

At context creation, `pvr_compute_job_common_words`
([pvr_compute_job.c](../../drivers/gpu/pvr_compute_job.c)) validates the
descriptor and snapshots the total common-store allocation into `common_words`.
The existing shader-code copy and immutable context lifetime apply unchanged.
Subsequent jobs reserve that saved allocation without re-reading mutable caller
metadata. Programs using `GPU_QUEUE_ABI_GRID` or `GPU_QUEUE_ABI_GRID_INLINE`
must declare zero `local_words` and zero `barriers`, preserving their existing
command bytes.

Program machine code and resource metadata remain trusted image inputs. Shape
checks and hashes cannot prove memory-access bounds or barrier uniformity of
arbitrary USC instructions. Code review of each shader source must establish
array bounds, initialization before every local read, and uniform control flow
at every barrier.

## Every admitted workgroup occupies one hardware task

The grid encoder flattens the local dimensions to 32 hardware instances, so one
hardware task executes one complete workgroup. Mesa's `pco_nir_sync.c` removes
workgroup barrier instructions automatically when a workgroup has at most 32
instances. Larger workgroups require library routines, hardware mutexes, and
extra synchronization counters, all of which this profile refuses.

Every work item in the 32-lane workgroup must reach every source barrier.
Padded rows and columns participate in tile loads, zero filling, and both
barriers, with only the final global output stores masked off for out-of-bounds
lanes. The barrier after tile consumption guarantees that the next depth tile
cannot overwrite shared elements still needed by another lane.

The Programmable Data Sequencer (PDS) initializer writes workgroup IDs and its
existing group-count slots into coefficient words. When a program declares only
three system coefficients, the unused count slots overlap the start of the
local-memory range. Shaders must explicitly initialize every local-memory
element they read and never assume zero or preserved initial contents.

## Scope of the tiled GEMM evidence

The original port 3-1 qualification records in [gpu.jsonl](../evidence/gpu.jsonl)
exercise a 13 × 11 FP32 matrix product with inner depth 19. Each workgroup
covered eight rows and four columns in depth tiles of eight. All 32 work items
executed two barriers per tile, out-of-range loads contributed zero, and four
jobs with changing inputs exercised partial tiles and verified every output and
both guard regions. The local kernel used 384 bytes per workgroup, while its
control loaded directly from global memory with zero local words and zero
barriers.

Those historical qualification sources remain in Git at
`7729a3cb99e8:apps/queue-gemm/`, while active builds exercise local memory
through [gpu-layout-bench](../../apps/gpu-layout-bench/README.md) and
[gpu-throughput](../../apps/gpu-throughput/README.md).
[Resource checks](../../checks/gpu-local/resources.c) verify allocation counts,
CDM command bytes, and refusal paths on the host. See
[gpu-compute-local-memory.jsonl](../evidence/gpu-compute-local-memory.jsonl)
for the host compiler and descriptor check records.

## Source provenance and execution boundaries

Mesa revision `86c7176d2dd0065555521bf8c61f208bf53c75d6` supplies the compiler,
local allocator, barrier lowering, instruction translation, and command model.
The `gpu-compute-programs-mesa` record in `sources.lock.json` pins its archive
SHA-256 to
`ca5e3ac4b61b8dc659cc489c7eb3c7bcc750f6820fbf39f0b831ac87fb00da58`.

- `src/imagination/pco/pco_nir.c`, `pco_nir_io.c`, `pco_nir_sync.c`, and
  `pco_trans_nir.c` implement local-memory accesses, spill selection, and
  barrier lowering.
- `src/imagination/vulkan/pvr_arch_pipeline.c` implements system-value and
  local-memory allocation.
- `src/imagination/vulkan/pvr_arch_cmd_buffer.c` defines allocation encoding
  and the workgroup context-switch contract.
- `src/imagination/common/device_info/bxm-4-64.h:133–240` and
  `src/imagination/drm-shim/pvr_noop.c:55–136` define the BVNC hardware row and
  common-store allocation model shared with the SunstoneOS winsys.
- `src/imagination/pco/pco_data.h:250–263` defines the 12-bit precompiled
  coefficient count field.
- `src/imagination/csbgen/rogue/cdm.xml` and
  `src/imagination/include/hwdef/rogue_hw_defs.h` define CDM units and encoding
  limits.

All Mesa sources retain their MIT license notices. Mesa and the compiler
adapter run offline on the build host. Generated USC binaries run on the GPU,
while the native resource encoder and compute queue run under FreeRTOS on the
A733 CPUs. The PowerVR firmware remains an opaque dependency tracked by the GPU
firmware source record. Local-memory support introduces no additional
downloaded source or runtime compiler.
