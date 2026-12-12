# Static PowerVR Vulkan SDK

The build uses Mesa revision `86c7176d2dd0065555521bf8c61f208bf53c75d6`.
`cross.py` checks the source archive against the SHA-256 in
`tools/gpu-conformance.py`. Mesa's license notices stay with the extracted
sources. The OpenCL-to-SPIR-V compiler and the PCO and PDS precompilers run on
the build host. The application calls the static ICD and runs Mesa's Vulkan
runtime, SPIR-V front end, NIR and PCO on the A733. The PowerVR firmware
interprets the commands that the OS submits.

Run these commands with the SDK Clang and newlib pair supplied to
`tools/configure.py`. Use a directory under the SunstoneOS build cache.

```sh
"$P" -B sdk/mesa/cross.py --output "$B/driver" \
    --newlib "$SUNSTONE_GNU_ARM" --smp-newlib "$SUNSTONE_SMP_NEWLIB"

"$P" -B tools/configure.py . "$B/os" \
    -DSUNSTONE_A733_OS=ON -DSUNSTONE_A733_OS_GPU=ON -DSUNSTONE_GPU_RENDER=ON \
    -DSUNSTONE_APPLICATION=vulkan-cube -DSUNSTONE_MESA_ARTIFACTS="$B/driver/artifacts.json"
cmake --build "$B/os" --target sunstone-a733-os-vulkan-cube
```

The SDK writes an AArch64 archive and a manifest. Its relocatable link resolves
available Mesa dispatch entries before collecting unused sections. The size
report sums allocated text, read-only data, initialized writable data and
zeroed data. The image packs the SDK archive and the fixture objects into the
application area, with the runtime shim alongside newlib. The ELF load segments
give the occupied extent, including alignment between permission domains. The
driver and the C11 shim both use per-task TLS.

For the reference scene, exact pixel comparison and return layout, see
[the cube fixture](../../apps/vulkan-cube/README.md). The device's off-screen
render, display, compute and transfer requirements are listed in
[the Vulkan design](../../docs/designs/gpu-vulkan-on-board.md).

## PowerVR compute code generation

`pco-compute.patch` extends Mesa's MIT-licensed PowerVR compiler. The SDK
applies it to the AArch64 driver, and the host comparison applies it to one
standalone compiler. It pairs adjacent compute FP32 multiply-adds after register
allocation when their physical registers are independent, the source slots
can encode them, and the two operations have compatible execution flags.
The pair uses Mesa's FMAD phase definitions and the two-result selector map
used by integer atomic add. Signed and unsigned extraction use Mesa's
bitwise instruction phases directly when NIR proves the field width is
nonzero. A runtime width keeps the test that makes a zero-width extract
return zero. See `pco_map.py:896–925,2944–2969,3659–3710`,
`pco_group_instrs.c:198–223`, and `pco_trans_nir.c:3999–4011` in
[Mesa 86c7176d](https://gitlab.freedesktop.org/mesa/mesa/-/tree/86c7176d2dd0065555521bf8c61f208bf53c75d6/src/imagination/pco).

The static driver uses the overlay when it compiles Vulkan compute on the
A733. To compare standalone compiler outputs, use two build directories.
Keep one copy of the pinned Mesa source pristine and apply
`pco-compute.patch` with `patch -p1` in the other copy. Build
`src/compiler/clc/mesa_clc` and `src/imagination/pco/uscgen/pco_clc` on the
host using the native setup in `cross.py`. Build both copies against the
same configuration.

`checks/pvr-compute-throughput.py` checks the emitted groups and the fallback
cases. Set `PCO_DEBUG_PRINT=cs,internal,passes,stats` while capturing both
compilers' output.

- Use `apps/gpu-program/compile.py compile --profile 3 --queue-program` with
  each compiler and `checks/pvr-compute-fp32.cl`. Write the captures to
  `fp32-baseline` and `fp32-grouped`.
- Compile `sunstoneos/shaders/pvr_mimus_linear.cl` from mimus revision
  `f0f39344788c656ed0e5c20818e00b1bd054db84` the same way and write its
  captures to `integer-baseline` and `integer-grouped`.
- Assemble `checks/pvr-compute-isa.spvasm` with `spirv-as --target-env opencl2.2`.
  Run each `pco_clc` with the assembled SPIR-V and output paths `kernel.h`
  and `kernel.c` under `isa-baseline` and `isa-grouped`. Capture stdout and
  stderr in `usc.log` in each directory. This fixture covers an adjacent
  dependent FMAD pair and signed and unsigned extracts with fixed,
  runtime and zero widths.

Pass the captures' parent directory to the check. The generated queue program
headers provide the same resource metadata and raw USC used by the board
fixture.

Compile `checks/pvr-compute-fp32-dense.cl`, `checks/pvr-compute-fp32-interleaved.cl`
and `checks/pvr-compute-fp32-spaced.cl` with the grouping overlay and the same
profile 3 command. Pass their capture directories as `--dense-fp32`,
`--interleaved-fp32` and `--spaced-fp32` to check the grouped instructions
and the dependency spacing in the allocated registers. Compile
`checks/pvr-compute-integer-local.cl` with pristine Mesa and
`--profile 4 --session --queue-program` for the coefficient-staged comparison.

`pco-prefetch.patch` uses the two USC data-request counters to overlap
independent cached compute loads, including vector loads (`ld.2`, `ld.4`,
`ld.16`) followed by `PCO_OP_COMP` component extracts and pure address ALU
(`movi32`, `add64_32`, `iadd32`, `imadd32`, `imul32`, `shift`, `mbyp`,
`movs1`). `mark_load_pairs` tracks both the first load's vector SSA result
and its extracted scalar component SSAs so vector slicing does not cancel
pairing while any consumer of the loaded vector or its components forces
serial `wdf` ordering. Register allocation keeps both addresses live until
both waits. Post-allocation legalization checks the physical references,
moves the first wait across pure address operations and the second load when
both addresses and results are available and independent, and sinks the
paired `wdf drc0; wdf drc1` waits together past consecutive independent
pure-ALU instructions in the same basic block that neither read nor write
the load destinations nor overwrite the load addresses. Each counter has one
request pending, and both waits precede the first use of the results. See
the [backend LD instruction](https://docs.imgtec.com/reference-manuals/powervr-instruction-set-reference/html/topics/backend-instruction.html)
and [WDF instruction](https://docs.imgtec.com/reference-manuals/powervr-instruction-set-reference/html/topics/data-access-instructions/WDF.html).

The prefetch check compares two copies of the compiler that both carry
`pco-compute.patch`. Apply `pco-prefetch.patch` to only one of them. Compile
the same pinned mimus source and `checks/pvr-compute-dependent-load.cl` with
both compilers through profile 3 as above. Pass the four capture directories
in this order to `checks/pvr-compute-prefetch.py`: serial mimus, overlapping
mimus, dependent-load serial, dependent-load overlapping. The check reads the
LD and WDF encodings from the linked USC and verifies the register lifetimes
for the overlapping pairs in the compiler's final PCO IR. The dependent-load case
must have identical bytes under both compilers.

### Shader-derived recurrence and shared-memory optimizations

The SDK layers four PCO patches on the compiler above. The recurrence
pass uses Mesa's NIR loop analysis and unroller for a bounded loop with
independent FP32 accumulator backedges. The register affinity pass prefers
the predecessor's physical register where both do not interfere. The
grouper encodes compatible FMAD, FADD and FMUL pairs in phases 0 and 1.
It can pair across one independent floating instruction, within one
basic block and without crossing an execution-condition change. The
shared-offset pass can fold a proven byte offset into a common-store
address and keep the previous IDX0 or IDX1 setting while its operand
and execution condition stay valid. See `src/imagination/pco/pco_ra.c`,
`pco_group_instrs.c`, `pco_nir.c` and `pco_legalize.c` in the pinned Mesa
tree and the corresponding SDK patches.

For a host capture, build two native Vulkan ICDs and a PowerVR no-op DRM
shim with the producer environment in `tools/gpu-vulkan.py`. Apply
`pco-compute.patch` and `pco-prefetch.patch` to both ICDs. Apply
`pco-recurrence-unroll.patch`, `pco-register-affinity.patch`,
`pco-float-groups.patch` and `pco-shared-offsets.patch` to the candidate,
in that order. Build the [filter fixture](../../apps/vulkan-compute-transfer/README.md)
and run its host driver with `--filter` on both ICDs. Set `LD_PRELOAD`
to `libpowervr_noop_drm_shim.so`, `PVR_SHIM_DEVICE_BVNC=36.56.104.183`,
`PVR_I_WANT_A_BROKEN_VULKAN_DRIVER=1`, `PCO_DEBUG_PRINT=cs,stats,nir` and
`PCO_COLOR=0`. The shim compiles the shader and acknowledges submits.
The captured IR is the test input, and the fixture's CPU comparison
reports differences because the shim executes no shader work.

For the explicit loop-control check, disassemble the filter SPIR-V with
`spirv-dis`, change the `OpLoopMerge` control operand from `None` to
`DontUnroll`, and assemble again for Vulkan 1.1. Run that input with the
same candidate ICD. Pass the control, candidate and `DontUnroll` console
logs to `checks/pvr-fir-pco.py` in that order.

The experimental indexed coefficient patch allows signed SMADD32 to consume a stable
coefficient value directly in S0. It proves all uses before deleting a
temporary load. It keeps the same IDX0 value and leaves the load in place
across a write, a change in execution condition or another possible mutation.
For the control build, apply
[`pco-indexed-smadd.patch`](experiments/pco-indexed-smadd.patch)
after `pco-shared-offsets.patch`. The SDK uses the materialized form:
the direct coefficient form was slower on the paired board replay.
`checks/pvr-indexed-smadd.py` checks the operand encodings against the
materialized and forwarded captures from the
[recognition replay](../../apps/gpu-linear-replay/README.md). Also pass the
two compiler captures of `checks/pvr-indexed-smadd-mutation.cl` under
profile 4. The checker requires byte-identical code for the mutation case.

### Multi-phase instruction grouping and FP16 vectors

`pco-general-groups.patch` replaces the float-only pairer with a general
multi-phase grouper for compute shaders, following the BXM-4-64 / Rogue PCO
co-issue rules documented in [gpu-pco-coissue.md](../../docs/designs/gpu-pco-coissue.md).
Within one basic block and one execution condition, it pairs independent
Phase 0 (`FADD`, `FMUL`, `FMAD`, `MBYP`, `UNPCK`, `FDS*`, `IMADD32`,
`IADD32`, `IMUL32`) and Phase 1 (`FADD`, `FMUL`, `FMAD`, `MBYP`, `FDS*`)
operations across a 16-instruction dependency-safe lookahead window, swaps
Phase 0 and Phase 1 when a Phase 0-only operation follows a Phase 1-capable
one, attaches dependent or independent Phase 2 `PCK` operations (`p0_p2` and
three-phase `p0_p1_p2`, excluding `INT32_64` Phase 0 operations from
`S3 -> IS0 -> FTE` independent `PCK` co-issue because the hardware integer
unit drives `FTE`), validates that `IMADD32` Phase 0 groups never set `IS0`
or read `FTE` in `pco_validate.c`, and caps each group at one common-store
or indexed source read. Run `checks/pvr-pco-fte-invariant.py` to check the
`INT32_64` `FTE`/co-issue invariants across both PCO IR and encoded USC
binaries of all GPU layout and conformance compute programs, and run
`checks/pvr-pco-coissue.py` on pristine and patched compiler captures to
check group counts, writeback non-aliasing and the single common-store port
invariant.

`pco-fp16.patch` enables 16-bit floating-point storage and vector arithmetic
for OpenCL C (`half2`, `half4`) and Vulkan (`VK_KHR_16bit_storage` and
`VK_KHR_shader_float16_int8` with `shaderFloat16`, `storageBuffer16BitAccess`
and `uniformAndStorageBuffer16BitAccess`). Pinned Mesa `86c7176d` reserves
`F16SOP` (`0b0100`) in `F_SNGL_OP` without defining its binary bitfield
encoding (`pco_isa.py:1383-1384`), so this patch lowers 16-bit buffer and
shared-memory accesses to packed 32-bit transfers, promotes 16-bit float ALU
to FP32 with IEEE-754 round-to-nearest-even `f2f16`, and folds packed
two-lane unpack and pack sequences directly into hardware `UNPCK.F16F16` and
`PCK.F16F16` (`.rpt = 2`). Together with `pco-general-groups.patch`, packed
FP16 vectors execute dual-issue FP32 FMADs for FP32 accumulation and
three-phase `unpck.f16f16` + `fmad` + `pck.f16f16` groups for per-step FP16
rounding. Run `checks/pvr-compute-fp16.py` with `checks/pvr-compute-fp16.cl`,
the Vulkan FP16 captures and a host Lavapipe ICD to verify both emitted PCO
groups and bit-exact IEEE-754 binary16 results.

`pco-loop-coalesce.patch` extends `src/imagination/pco/pco_ra.c` for compute
shaders in three ways: it coalesces single-block loop-carried scalar `vreg`
accumulator chains (`mbyp %a0, $v` -> scalar ALU updates -> `mbyp $v, %ak`)
onto `$v` whenever `$v`'s live range already encloses `[r, w]` and has no
other loop accesses, removes post-allocation identity `mbyp rN, rN` no-ops
that upstream `pco_ra_func` leaves behind after rewriting SSAs and vregs to
hardware registers, and biases `choose_accumulator_reg` to minimize weighted
8-bank unified-store (`ROGUE_USC_NUM_UNIFIED_STORE_BANKS`) read collisions
across up to 64 co-issued `FMAD` operand and accumulator peers within an
eight-register window of the lowest available temporary.

The recurrence, register preference, loop-accumulator coalescing, multi-phase
grouping, FP16 lowering and shared-offset changes use Mesa infrastructure and
can be reviewed upstream independently. The context allocation flag correction
also applies to upstream Mesa.
The optional compute batch hook could be shared by other winsys backends.
The SunstoneOS queue transport, cache admission and runtime shim belong
to this port.
