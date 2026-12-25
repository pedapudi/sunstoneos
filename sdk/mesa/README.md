# Static PowerVR Vulkan SDK

This directory builds a static AArch64 Vulkan Installable Client Driver (ICD)
for SunstoneOS from Mesa revision `86c7176d2dd0065555521bf8c61f208bf53c75d6`.
`sdk/mesa/cross.py` verifies the downloaded Mesa archive against the SHA-256
digest pinned in `tools/gpu-conformance.py`, while preserving Mesa's MIT
license notices in the extracted source tree.

The build splits execution across three environments. The OpenCL-to-SPIR-V
compiler (`mesa_clc`) and the PowerVR Compiler (PCO) and Programmable Data
Sequencer (PDS) precompilers run on the build host. The SunstoneOS application
calls the static ICD and runs Mesa's Vulkan runtime, SPIR-V front end, New
Intermediate Representation (NIR), and PCO shader compiler on the A733 CPUs.
The PowerVR MIPS firmware interprets the command streams submitted by the OS
GPU service.

## Build the static SDK and a Vulkan image

Use [the pinned build tools](../../docs/build.md). Set `NEWLIB_ROOT` and
`NEWLIB_SMP_ROOT` to the directories printed for the corresponding CMake
variables by the dry run. Use those same directories for both builds.

```sh
cache="$HOME/.cache/sunstoneos"
P="$cache/venv/bin/python3"
B="$cache/build/mesa-cube"
export PATH="$cache/host/usr/lib/llvm-21/bin:$PATH"
"$P" tools/configure.py --dry-run . "$B/os" -DSUNSTONE_A733_OS=ON
```

```sh
"$P" -B sdk/mesa/cross.py --output "$B/driver" \
    --newlib "${NEWLIB_ROOT:?}" --smp-newlib "${NEWLIB_SMP_ROOT:?}"

"$P" -B tools/configure.py . "$B/os" \
    -DNEWLIB_ROOT="$NEWLIB_ROOT" -DNEWLIB_SMP_ROOT="$NEWLIB_SMP_ROOT" \
    -DSUNSTONE_A733_OS=ON -DSUNSTONE_GPU_RENDER=ON \
    -DSUNSTONE_APPLICATION=vulkan-cube -DSUNSTONE_MESA_ARTIFACTS="$B/driver/artifacts.json"
cmake --build "$B/os" --target sunstone-a733-os-vulkan-cube
```

`sdk/mesa/cross.py` writes an AArch64 static archive and an `artifacts.json`
manifest consumed by `sdk/mesa/CMakeLists.txt` (`sunstone-mesa-vulkan`). Its
relocatable link resolves available Mesa dispatch entries before garbage-collecting
unused sections, and its size report sums allocated text, read-only data,
initialized writable data, and zeroed data. The OS image packs the SDK archive
and application objects into the application region while linking
`sunstone-mesa-runtime` ([runtime/README.md](runtime/README.md)) beside newlib.
The Executable and Linkable Format (ELF) load segments determine total occupied
RAM including alignment between permission domains. Both the Vulkan driver and
the C11 compatibility shim rely on per-task Thread-Local Storage (TLS).

See [apps/vulkan-cube/README.md](../../apps/vulkan-cube/README.md) for the
offscreen cube scene, exact pixel verification, and return layout, and
[gpu-vulkan-on-board.md](../../docs/designs/gpu-vulkan-on-board.md) for board
graphics, compute, and transfer capabilities.

## PowerVR compute code generation

SunstoneOS layers a series of MIT-licensed patches onto Mesa's PCO backend to
improve Rogue Unified Shading Cluster (USC) code generation for both Vulkan
compute shaders and offline raw compute programs.

### Base dual-issue and load overlap

- **`pco-compute.patch`.** Pairs adjacent 32-bit floating-point (FP32) fused
  multiply-add (`FMAD`) instructions after register allocation when their
  physical registers are independent, source slots can encode all operands, and
  execution flags match. The pair uses Mesa's Phase 0 and Phase 1 `FMAD` maps
  and the two-result internal selector map used by integer atomic add. Signed
  and unsigned bitfield extractions use Mesa's bitwise phases directly whenever
  NIR proves the field width is nonzero, while runtime widths retain the
  zero-width guard. See `pco_map.py:896–925,2944–2969,3659–3710`,
  `pco_group_instrs.c:198–223`, and `pco_trans_nir.c:3999–4011` in
  [Mesa 86c7176d](https://gitlab.freedesktop.org/mesa/mesa/-/tree/86c7176d2dd0065555521bf8c61f208bf53c75d6/src/imagination/pco).
- **`pco-prefetch.patch`.** Uses both USC Data Request Counters (`drc0` and
  `drc1`) to overlap independent cached compute loads, including vector loads
  (`ld.2`, `ld.4`, `ld.16`) separated by `PCO_OP_COMP` component extracts and
  pure address Arithmetic Logic Unit (ALU) operations (`movi32`, `add64_32`,
  `iadd32`, `imadd32`, `imul32`, `shift`, `mbyp`, `movs1`). `mark_load_pairs`
  tracks both the first load's vector Static Single Assignment (SSA) result and
  its extracted component SSAs so slicing does not block pairing while any
  actual hardware consumer enforces serial Wait-for-Data-Fence (`wdf`) ordering.
  Register allocation keeps both load addresses live until both waits, and
  post-allocation legalization moves the first wait across pure address ALU and
  the second load before sinking paired `wdf drc0` and `wdf drc1` waits past
  independent pure-ALU instructions inside the same basic block. Each counter
  keeps at most one request pending, and both waits precede the first use of
  either loaded value. See the PowerVR ISA references for
  [LD](https://docs.imgtec.com/reference-manuals/powervr-instruction-set-reference/html/topics/backend-instruction.html)
  and
  [WDF](https://docs.imgtec.com/reference-manuals/powervr-instruction-set-reference/html/topics/data-access-instructions/WDF.html).

To compare standalone host compilers, keep one Mesa `86c7176d` checkout
pristine and apply `pco-compute.patch` (with `patch -p1`) in a second checkout,
building `src/compiler/clc/mesa_clc` and `src/imagination/pco/uscgen/pco_clc`
with identical native configurations from `cross.py`.

To run `checks/pvr-compute-throughput.py`, set
`PCO_DEBUG_PRINT=cs,internal,passes,stats` and generate three capture pairs
under one parent directory.

- Compile `checks/pvr-compute-fp32.cl` with
  `tools/gpu-program-compile.py compile --profile 3 --queue-program` into
  `fp32-baseline` and `fp32-grouped`.
- Compile `sunstoneos/shaders/pvr_mimus_linear.cl` from Mimus revision
  `f0f39344788c656ed0e5c20818e00b1bd054db84` the same way into
  `integer-baseline` and `integer-grouped`.
- Assemble `checks/pvr-compute-isa.spvasm` with
  `spirv-as --target-env opencl2.2` and run each `pco_clc` to emit `kernel.h`,
  `kernel.c`, and combined stdout/stderr in `usc.log` under `isa-baseline` and
  `isa-grouped`, exercising dependent `FMAD` pairs and fixed, runtime, and
  zero-width bitfield extracts.

Optionally compile `checks/pvr-compute-fp32-dense.cl`,
`checks/pvr-compute-fp32-interleaved.cl`, and `checks/pvr-compute-fp32-spaced.cl`
with the overlay under profile 3 and pass their directories via `--dense-fp32`,
`--interleaved-fp32`, and `--spaced-fp32` to verify register recurrence
spacing. Compile `checks/pvr-compute-integer-local.cl` with pristine Mesa and
`--profile 4 --session --queue-program` for the coefficient-staged baseline.

To run `checks/pvr-compute-prefetch.py`, start from two compilers carrying
`pco-compute.patch`, apply `pco-prefetch.patch` to only the second, compile the
pinned Mimus linear shader and `checks/pvr-compute-dependent-load.cl` under
profile 3 with both, and pass the four capture directories in order (serial
Mimus, overlapping Mimus, serial dependent load, overlapping dependent load).
The check inspects encoded `LD` and `WDF` instructions, verifies live register
ranges in final PCO IR, and requires byte-identical output on the dependent
load case.

### Shader-derived recurrence and shared-memory optimizations

Four additional patches extend loop unrolling, register allocation, float
grouping, and common-store addressing.

- **`pco-recurrence-unroll.patch`** uses Mesa's NIR loop analysis and unroller
  on bounded loops carrying independent FP32 accumulator backedges.
- **`pco-register-affinity.patch`** prefers the predecessor's physical register
  whenever live ranges do not interfere.
- **`pco-float-groups.patch`** pairs compatible `FMAD`, `FADD`, and `FMUL`
  instructions in Phases 0 and 1 across one independent float instruction
  inside one basic block without crossing an execution-condition change.
- **`pco-shared-offsets.patch`** folds proven constant byte offsets into
  common-store coefficient operands (`cfN[idx0]`) and reuses the existing
  `IDX0` or `IDX1` register while its operand and execution condition stay
  valid.

To run `checks/pvr-fir-pco.py`, build two native Vulkan ICDs plus the PowerVR
no-op DRM shim (`tools/gpu-vulkan.py`), applying `pco-compute.patch` and
`pco-prefetch.patch` to the control and adding `pco-recurrence-unroll.patch`,
`pco-register-affinity.patch`, `pco-float-groups.patch`, and
`pco-shared-offsets.patch` in order to the candidate. Run the
[filter fixture](../../apps/vulkan-compute-transfer/README.md) host driver with
`--filter` on both ICDs using `LD_PRELOAD` pointing to
`libpowervr_noop_drm_shim.so` with `PVR_SHIM_DEVICE_BVNC=36.56.104.183`,
`PVR_I_WANT_A_BROKEN_VULKAN_DRIVER=1`, `PCO_DEBUG_PRINT=cs,stats,nir`, and
`PCO_COLOR=0`. The shim compiles shaders and acknowledges submissions without
executing them, so CPU pixel mismatches are expected while the captured IR is
verified. For the loop-control check, disassemble the filter SPIR-V with
`spirv-dis`, change `OpLoopMerge` from `None` to `DontUnroll`, reassemble for
Vulkan 1.1, run on the candidate ICD, and pass control, candidate, and
`DontUnroll` logs in order to `checks/pvr-fir-pco.py`.

The experimental patch
[`experiments/pco-indexed-smadd.patch`](experiments/pco-indexed-smadd.patch)
lets signed `SMADD32` read a stable coefficient operand directly from `S0`
after proving all uses and verifying no intervening writes or execution-condition
changes. Because direct coefficient reads ran slower than materialized
temporary weights on A733 silicon ([gpu-operand-layout.md](../../docs/designs/gpu-operand-layout.md)),
the production SDK omits this patch. `checks/pvr-indexed-smadd.py` verifies
operand encodings against the `unpacked-moves` and `unpacked-forwarded`
captures from [gpu-linear-replay](../../apps/gpu-linear-replay/README.md) plus
two profile-4 captures of `checks/pvr-indexed-smadd-mutation.cl` (which must
remain byte-identical).

### Multi-phase instruction grouping and FP16 vectors

Three further patches generalize instruction co-issue, add 16-bit
floating-point (FP16) support, and optimize unified-store register banking.

- **`pco-general-groups.patch`.** Replaces the float-only pairer with a general
  multi-phase grouper implementing the BXM-4-64 Rogue rules documented in
  [gpu-pco-coissue.md](../../docs/designs/gpu-pco-coissue.md). Within one basic
  block and execution condition, it pairs independent Phase 0 (`FADD`, `FMUL`,
  `FMAD`, `MBYP`, `UNPCK`, `FDS*`, `IMADD32`, `IADD32`, `IMUL32`) and Phase 1
  (`FADD`, `FMUL`, `FMAD`, `MBYP`, `FDS*`) operations across a 16-instruction
  dependency-safe lookahead window, swaps phases when a Phase 0-only operation
  follows a Phase 1-capable one, attaches dependent or independent Phase 2
  `PCK` operations (`p0_p2` and `p0_p1_p2`, excluding `INT32_64` Phase 0
  operations from `S3 -> IS0 -> FTE` independent `PCK` co-issue because the
  integer unit drives `FTE`), validates `IMADD32` `FTE`/`IS0` exclusivity in
  `pco_validate.c`, and limits every group to at most one common-store or
  indexed source read. `checks/pvr-pco-fte-invariant.py` checks `INT32_64`
  invariants across PCO IR and encoded USC binaries of all SDK compute shaders,
  and `checks/pvr-pco-coissue.py` verifies group counts, non-aliasing
  writebacks, and the single common-store port limit.
- **`pco-fp16.patch`.** Enables 16-bit float storage and vector math for OpenCL
  C (`half2`, `half4`) and Vulkan (`VK_KHR_16bit_storage` and
  `VK_KHR_shader_float16_int8` with `shaderFloat16`,
  `storageBuffer16BitAccess`, and `uniformAndStorageBuffer16BitAccess`).
  Because pinned Mesa `86c7176d` leaves `F16SOP` (`0b0100` in `F_SNGL_OP`)
  unimplemented (`pco_isa.py:1383-1384`), this patch lowers 16-bit buffer and
  shared-memory accesses to packed 32-bit transfers, promotes 16-bit float ALU
  to FP32 with IEEE-754 round-to-nearest-even `f2f16`, and folds packed
  two-lane unpack and pack sequences into hardware `UNPCK.F16F16` and
  `PCK.F16F16` (`.rpt = 2`). Combined with `pco-general-groups.patch`, packed
  FP16 vectors execute dual-issue FP32 `FMAD` groups for FP32 accumulation and
  three-phase `unpck.f16f16` + `fmad` + `pck.f16f16` groups for per-step FP16
  rounding. `checks/pvr-compute-fp16.py` checks emitted PCO groups and exact
  IEEE-754 binary16 outputs against a host Lavapipe ICD.
- **`pco-loop-coalesce.patch`.** Extends `src/imagination/pco/pco_ra.c` for
  compute shaders to coalesce single-block loop-carried scalar `vreg`
  accumulator chains (`mbyp %a0, $v` through scalar ALU updates to
  `mbyp $v, %ak`) onto `$v` whenever `$v`'s live range encloses `[r, w]` with
  no other loop accesses, delete post-allocation identity `mbyp rN, rN` copies,
  and bias `choose_accumulator_reg` to minimize weighted 8-bank unified-store
  (`ROGUE_USC_NUM_UNIFIED_STORE_BANKS`) read collisions across up to 64
  co-issued `FMAD` operand and accumulator peers within an eight-register
  window of the lowest available temporary.

### Upstreamability boundary

The recurrence unrolling, register affinity, loop-accumulator coalescing,
multi-phase grouping, FP16 lowering, shared-offset folding, and context
allocation flag patches rely only on standard Mesa infrastructure and can be
reviewed upstream independently. The optional compute batch hook is reusable by
other window-system (winsys) backends, whereas the SunstoneOS queue transport,
cache admission, and runtime shim belong specifically to this OS port.
