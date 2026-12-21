# Per-workgroup GPU local memory

Status: qualified on the board (generic tiled GEMM with 384 bytes of local memory, four jobs) and host-tested.

The GPU queue implements bounded on-chip local memory for trusted compute
programs with 32 work items per workgroup. Board results: the local GEMM entry
`1793566602125877874-e604614d` and its global-memory control
`1793566402339564949-f2aad6a6` in [gpu.jsonl](../evidence/gpu.jsonl).

The reader is assumed to understand compute workgroups, GPU command streams,
and C memory ownership. A coefficient is a word in the PowerVR Unified Shading
Cluster's common store. The compiler uses one per-workgroup coefficient
allocation for system values and mutable local memory. A separate hardware
shared-register bank holds other pipeline data.

## Local memory occupies the per-workgroup coefficient allocation

The pinned Mesa compiler has two implementations of shared-memory accesses:

- `pco_trans_nir.c` translates `load_shared` and `store_shared` into coefficient
  reads and writes through `trans_load_common_store` and
  `trans_store_common_store`. A variable offset uses indexed common-store
  instructions; it does not introduce a device-memory address.
- `pco_nir.c` can select global backing when its spill threshold is exceeded.
  `pco_nir_io.c` then introduces a shared base pointer and ordinary global
  loads and stores. The local-memory profile refuses this compiler result.

The compute allocator, `pvr_alloc_cs_shmem` in `pvr_arch_pipeline.c`, places
local words after the system-value coefficient range. It adds their count to
`common.coeffs`. It leaves `common.shareds` zero for the admitted profile.
The local range is private to each workgroup and lasts until that group ends.
The runtime creates no DRAM allocation for it.

The CDM command processor reserves the common store using `KERNEL0`'s
`usc_common_size` field. The field measures 64-byte units. The resource encoder
reserves `ceil((system_words + local_words) / 16)` units and leaves
`KERNEL1.usc_common_shared` clear, selecting coefficients. For the example's
three system words and 96 local words, it reserves seven units, or 448 bytes.
384 bytes hold local data; the rest covers system values and alignment.

The A733 BXM row (36.56.104.183) has 19,456 common-store words, one
phantom, and six pixel tiles in flight. Mesa's allocation model subtracts
1,024 reserved words and 6,144 partition words. BRN44079 caps the resulting
region at 11,264 words. The six pixel tiles reserve 1,024 words each, and
vertex shared registers reserve another 1,024. ERN38748 clears the pending
shared-register reserve. The row has compute overlap and neither BRN48492 nor
ERN38020, leaving 4,096 coefficient words. This equals the CDM encoding ceiling
of 256 64-byte units. The raw queue admits a total of 4,096 words and subtracts
the program's actual system words to bound local memory.

Mesa's command-stream generator excludes coefficients from firmware shared
register preservation. Its context-switch contract prevents a switch during
execution of a workgroup. The existing context resources therefore suffice for
this local-memory lifetime.

## Compiler metadata defines the admitted resources

`tools/gpu-program-compile.py compile --profile 4 --queue-program` produces a
session program and its immutable `gpu_queue_program` descriptor. The package
wire format continues to support its existing profiles only.

The host adapter uses the pinned compute system-value and local-memory
allocators. It retains OpenCL `__local` variables until PCO assigns their
32-bit byte offsets. It removes the usclib frontend's earlier local layout
pass, which would otherwise allocate the variables twice. Other address spaces
retain the existing frontend lowering.

The usclib tool normally supplies a zero runtime local-memory limit. The
adapter supplies the 4,096-word hardware limit for compiler selection. The
offline compiler profile bounds the total at 4,095 words because the PCO
precompiled header stores the coefficient count in 12 bits. It also refuses
compiler-selected global backing, zero initialization, spilling, scratch,
atomics, library calls, samplers, and a nonzero entry offset.

The generated descriptor carries:

| Field | Contract |
| --- | --- |
| `abi` | `GPU_QUEUE_ABI_LOCAL` |
| `coefficients` | Three system words, or seven when group counts are read |
| `local_words` | Compiler-derived local range, at most 4,095 words minus system words |
| `barriers` | Zero, or `GPU_QUEUE_BARRIER_TASK` |
| `local_size` | Two dimensions with product 32; third dimension one |

The compiler export checks that the local range begins immediately after the
system words. The compiler's total coefficient count must equal their sum.
The instrumented compiler must emit identical bytes to an uninstrumented
compiler using the same adapter. Both executable identities and the adapter
source identities appear in the compiler manifest.

At context creation, the runtime checks the descriptor and snapshots the total
common-store allocation in `common_words`. Its existing code copy and retained
context lifetime also apply to local-memory programs. Jobs reserve that saved
allocation; they do not re-read mutable caller metadata. Existing grid programs
require zero local words and zero barriers and retain their command bytes.

Program code and resource metadata remain trusted image inputs. Shape validation
and hashes cannot prove arbitrary machine code's accesses or barrier behavior.
Source review must establish bounds, initialization before every local read,
and uniform control flow at every barrier.

## Every admitted workgroup occupies one hardware task

The grid encoder flattens the local dimensions to 32 hardware instances. One
hardware task contains one workgroup. Mesa's `pco_nir_sync.c` removes workgroup
barriers when the workgroup has at most 32 instances. Its larger-workgroup
implementation uses library routines, mutex operations, and extra counters;
those requirements are refused here.

All work items must reach each source barrier. Padded rows and columns still
participate in tile loading, zero filling, and both barriers. Only final output
stores exclude padded work items. The barrier after tile consumption prevents
a subsequent depth tile from overwriting values still needed by another lane.

The PDS initializer writes group IDs and its existing group-count slots. When
only three system coefficients are used, some count slots overlap the local
range. Programs must initialize all local values they read; those initializer
writes establish no supported initial local value.

## Scope of the tiled GEMM evidence

The [GPU records](../evidence/gpu.jsonl) cover a 13 × 11 FP32 product with
a depth of 19. Each workgroup covered eight rows and four columns in tiles
of depth eight. All 32 work items participated in two barriers per tile.
Out-of-range loads contributed zero. Four jobs with changing operands
exercised partial tiles and checked every result and both guard regions.
The local kernel used 384 bytes per workgroup. Its control loaded directly
from global memory and used no local words or barriers.

The recorded test sources are available in Git at
`7729a3cb99e8:apps/queue-gemm/`. The current build has no such application.
[Resource checks](../../checks/gpu-local/resources.c) cover allocation
counts, command bytes and refusal without modifying the command stream.
See the [compiler and descriptor records](../evidence/gpu-compute-local-memory.jsonl)
for the scope of the host checks.

## Source provenance and execution boundaries

Mesa revision `86c7176d2dd0065555521bf8c61f208bf53c75d6` supplies the compiler,
local allocator, barrier lowering, instruction translation, and command model.
The existing `gpu-compute-programs-mesa` record in `sources.lock.json` pins
its archive SHA-256 to
`ca5e3ac4b61b8dc659cc489c7eb3c7bcc750f6820fbf39f0b831ac87fb00da58`.
The relevant source files are:

- `src/imagination/pco/pco_nir.c`, `pco_nir_io.c`, `pco_nir_sync.c`, and
  `pco_trans_nir.c` for local accesses, spill selection, and barriers.
- `src/imagination/vulkan/pvr_arch_pipeline.c` for system and local allocation.
- `src/imagination/vulkan/pvr_arch_cmd_buffer.c` for allocation encoding and
  the workgroup context-switch contract.
- `src/imagination/common/device_info/bxm-4-64.h:133–240` and
  `src/imagination/drm-shim/pvr_noop.c:55–136` for the exact BVNC row and
  common-store allocation model, also used by the SunstoneOS winsys.
- `src/imagination/pco/pco_data.h:250–263` for the precompiled count field.
- `src/imagination/csbgen/rogue/cdm.xml` and
  `src/imagination/include/hwdef/rogue_hw_defs.h` for units and encoding limits.

These sources are available under their preserved MIT notices. Mesa and the
adapter execute on the host. Generated USC instructions execute on the GPU;
the native resource builder and queue execute under FreeRTOS. The existing
PowerVR firmware remains an opaque dependency documented by the GPU firmware
source record. This feature introduces no downloaded source or runtime compiler.
