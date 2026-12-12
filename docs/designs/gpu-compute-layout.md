# Pre-tiled operand layouts and compute shaders

**Status: implemented and host-tested; board qualification in progress.** The
SDK layout library ([sunstone_gpu_layout.h](../../include/sunstone_gpu_layout.h),
[sunstone_gpu_layout.c](../../sdk/gpu-layout/sunstone_gpu_layout.c)), ten
compute shaders plus two memory bandwidth probes (`shaders/gpu_layout_*.cl`),
and the returning benchmark application ([apps/gpu-layout-bench/](../../apps/gpu-layout-bench/README.md))
build and pass host exact-output and static compiler checks.

## Hardware bounds determine the tile geometry

The Allwinner A733 integrates an Imagination PowerVR BXM-4-64 MC1 GPU
(BVNC `36.56.104.183`) with one cluster and 16 ALU pipelines running at
1008 MHz (`include/a733_gpu_opp.h`). Each pipeline executes two FP32
multiply-add phases per clock, one signed 32-bit integer multiply-add in
phase 0, and up to four FP16 multiply-adds per clock when the compiler emits
packed FP16 instructions. The 32-bit LPDDR4-4080 interface has a 16.32 GB/s
pin rate, and the system-level cache (SLC) uses 512-bit (64-byte) lines.

Measured board ceilings on BXM-4-64 MC1 constrain every shader below those
theoretical pins:

| Resource | Theoretical peak | Measured on A733 silicon | Effective model parameter |
| --- | ---: | ---: | --- |
| FP32 dual-issue FMAD (register-resident) | 32.256 GMAC/s | 24.61 GMAC/s (0 bank conflicts) / 19.21 GMAC/s (0.75 conflicts/dual) | `+0.21 eqGrp` per paired `p0+p1` FMAD plus `+0.38 eqGrp` per mod-8 bank conflict |
| Signed INT32 phase-0 (`imadd32.s`) | 16.128 GMAC/s | — | `1.00 eqGrp` per `imadd32.s` |
| SLC → USC return bus (`bw_ld4_slc`) | 20.16 GB/s | 12.43 GB/s (13.46 net) | `4.77 eqGrp` per 32-bit word returned |
| Sequential DRAM streaming (`bw_ld4_dram`) | 16.32 GB/s | 5.05 GB/s (5.38 net) | 3.0× below LPDDR4 pin rate |
| Replicated `ld.16` 8 KiB stride (`bw_ld16_rep`) | — | 7.37 GB/s USC / 1.84 unique (7.54 net USC) | `450.0 / T` `eqGrp` per `ld.16` burst |
| Fixed queue dispatch floor | — | ~103 µs/job | `t0_disp = 103.0 µs` |
| Scattered output store epilogue | — | 160.3 µs per 256 KiB (`st.2`) | `160.3 µs` for 65,536 FP32 outputs, `320.7 µs` for 65,536 `int64_t` outputs |
| L0 USC instruction cache | — | 8 KiB hot-loop knee | `+36%` ALU penalty when `hotB > 8,192 B` |

Each hardware compute task executes 32 lanes (two 16-lane instance groups).
The unified register store provides 1,792 words per pipeline (896 words per
32-lane task) after hardware reserves (`rogue_hw_utils.h`), allocated in
four-register increments alongside the eight CDM vertex-in registers
configured by `drivers/gpu/pvr_compute_job.c`. The compute common store
provides 4,096 words per cluster in 16-word blocks. A shader using $R$
temporary registers per lane and $L$ local words plus three system
coefficients admits

$$T = \min\!\left(\left\lfloor\frac{896}{\lceil R / 4 \rceil \cdot 4 + 8}\right\rfloor,\; \left\lfloor\frac{4096}{\lceil (3 + L) / 16 \rceil \cdot 16}\right\rfloor,\; 64\right)$$

resident 32-lane tasks.

### Fastest measured path per operation and type

Board measurements divide the compute kernels into two distinct regimes:

- **Direct pre-tiled 16-bit operands (`gpu_layout_gemm_f16.cl`,
  `gpu_layout_gemm_i8_f32_exact.cl`):** `SS_GPU_LAYOUT_F16_PACKED` cuts
  operand traffic in half (2 bytes/element). Avoiding common-store addressing
  and the 8 KiB L0 instruction-cache knee keeps both hot loops under 3.2 KiB
  with high occupancy ($T = 11$ and $T = 9$). `gpu_layout_gemm_f16.cl` uses
  direct `ld.16` micro-panels (8.17 GMAC/s measured on silicon).
  `gpu_layout_gemm_i8_f32_exact.cl` uses software-pipelined `ld.4` loads
  (zero `ld.16`, 64-block exact FP32 chunks folded with `convert_int4` to
  `int64_t`), overlapping seven of eight load pairs behind the trailing 16
  FMADs (`ld -> wdf` distance 14 ALU groups) via post-allocation `wdf`
  sinking in `sdk/mesa/pco-prefetch.patch`.
- **Cooperative common-store staging for 32-bit GEMM and all direct Conv2D
  (`gpu_layout_gemm_f32.cl`, `gpu_layout_gemm_f32_local.cl`,
  `gpu_layout_gemm_i32_exact.cl`, `gpu_layout_conv2d_f32.cl`,
  `gpu_layout_conv2d_i32_exact.cl`, `gpu_layout_conv2d_f16.cl`):** for 32-bit
  operands and spatial convolutions, direct `ld.16` hits the 12.43 GB/s SLC
  return ceiling and `ld.16` serialization. Cooperative staging in `__local`
  memory with coalesced `ld.4`/`ld.2` loads reduces global reads to 3.0–6.0
  words per 64 MACs while keeping every overlay hot loop below 3.8 KiB. On
  32-lane workgroups (one hardware task), PCO emits zero hardware barrier
  instructions for `barrier(CLK_LOCAL_MEM_FENCE)`:
  - `gpu_layout_gemm_f32.cl`: $4 \times 8$ workgroup ($32 \times 32 \times 8$
    tile, 512 local words, $T = 7$, 4.0 words/64 MACs, 64-bit `st.2` epilogue).
  - `gpu_layout_gemm_f32_local.cl`: $8 \times 4$ workgroup ($16 \times 32
    \times 8$ tile, 384 local words, $T = 10$, 64-bit `st.2` epilogue).
  - `gpu_layout_gemm_i32_exact.cl`: $8 \times 4$ workgroup ($16 \times 32
    \times 8$ tile, 384 local words, $T = 9$, exact `int16 × int8 → int64`).
  - `gpu_layout_conv2d_f32.cl` and `gpu_layout_conv2d_i32_exact.cl`: $8 \times 4$
    workgroups ($16 \times 32 \times 8$ `C_in = 8` stage, 384 local words,
    $T = 10$ and $T = 7$; `st.2` epilogue on FP32).
  - `gpu_layout_conv2d_f16.cl`: $8 \times 4$ workgroup ($16 \times 32 \times 8$
    `C_in = 8` stage, 192 local words, $T = 10$, `st.2` epilogue).
- **Masked byte-offset `cfN[idx0]` folding:** dynamic common-store offsets
  are bounded with explicit bitmasks (`(ly * 16u) & 0x7fu`, `(lx * 16u) &
  0x3fu`) before adding constant stage offsets so NIR proves no-unsigned-wrap
  and `sdk/mesa/pco-shared-offsets.patch` folds stage reads directly into
  `cfN[idx0]` operands.
- **Vector `st.2` output epilogues:** FP32 kernels emit two 64-bit `st.2`
  stores per 4-column row (`nir_dma_st_pco(0, addr, u.x, u.y)`) instead of
  four scalar `st.1` stores when all four columns are in bounds, halving
  scattered output store traffic on short-$K$ shapes.

### Throughput model

With directly measured BXM-4-64 hardware constants fixed and two fitted stall
coefficients ($c_{\text{raw}} = 1.04$, $c_{\text{wdf}} = 13.12$, fitted on
non-`int8` board runs with 5.04% RMS across the nine fixed-overlay kernels and
5.08% RMS across all fourteen layout runs, predicting unpipelined `gemm_i8`
within 1.7% blind), net per-64-MAC time on one cluster at 1008 MHz
($1032.192\text{ GMAC/s}\cdot\text{eqGrp}$) is bounded by:

$$\text{eq}_{\text{alu}} = \left(G_{\text{dyn},64} + U_{64} + 0.21\,F_{2,64} + 0.38\,B_{\text{bank},64} + 1.04\,R_{1..4,64}\,\frac{\max(0,\,11 - T)}{T}\right) I_{\text{ic}} + 13.12\,W_{\text{win},64}$$

$$\text{eq}_{\text{mem}} = 4.77\,D_{64} + \frac{450.0\,B_{16,64}}{T}$$

$$t_{\text{job}} = \frac{\text{MACs}_{\text{job}}}{1032.192\times 10^3 / \max(\text{eq}_{\text{alu}},\,\text{eq}_{\text{mem}})} + 103.0\;\mu\text{s} + t_{\text{epi}}$$

Each symbol is normalized per 64 MACs unless noted:

- $G_{\text{dyn},64}$: dynamic instruction groups executed (hot-loop body plus
  per-iteration loop-control groups and amortized prologue, outer-loop, and
  chunk-fold groups).
- $U_{64}$: extra issue slot per `repeat 2` `unpck.f16f16` group (one extra
  group per `unpck`).
- $F_{2,64}$: dual-issue `p0 + p1` FP32 `fmad` groups (`0.21` fixed dual-issue
  overhead, measured on conflict-free `fp32-alu` at 24.61 GMAC/s).
- $B_{\text{bank},64}$: modulo-8 unified-store read bank conflicts among
  distinct `s0`–`s5` sources in dual-issue `fmad` groups (`0.38 eqGrp` per
  conflict, derived from `fp32-alu` at 19.21 vs 24.61 GMAC/s).
- $R_{1..4,64}$: hot-loop groups with a read-after-write dependency of distance
  1 to 4 groups, incurring pipeline stalls when resident occupancy $T < 11$.
- $I_{\text{ic}}$: instruction-cache factor (`1.36` when hot-loop bytes exceed
  8,192 B, `1.0` otherwise).
- $W_{\text{win},64}$: unhidden `wdf` wait windows (consecutive `wdf` groups
  count as one window; a window whose `ld -> wdf` distance is at least 10 ALU
  groups is hidden behind ALU issue at $T \ge 9$ and contributes `0`).
- $D_{64}$: 32-bit words returned per lane (`4.77 eqGrp/word`, matching the
  12.43 GB/s measured `bw_ld4_slc` ceiling, 13.46 GB/s net).
- $B_{16,64}$: replicated `ld.16` bursts per 64 MACs (`450.0 / T` `eqGrp`,
  matching the 7.37 GB/s USC / 1.84 GB/s unique `bw_ld16_rep` measurement at
  $T = 14$).
- $t_{\text{epi}}$: output-store epilogue time measured from `gemm_f32` at
  $K = 512$ vs $K = 128$ (`160.3 µs` for 65,536 FP32 outputs written as 32,768
  `st.2` stores = 256 KiB, and `320.7 µs` for 65,536 `int64_t` outputs written
  as 65,536 `st.2` stores = 512 KiB).

## Native operand layouts remove inner-loop unpacking

Applications convert weights once at model load or registration time and
convert activations once before dispatch using the freestanding C11 helpers in
[sunstone_gpu_layout.h](../../include/sunstone_gpu_layout.h) and
[sunstone_gpu_layout.c](../../sdk/gpu-layout/sunstone_gpu_layout.c). The
library performs no heap allocation and depends only on `<stddef.h>`,
`<stdint.h>`, and `<limits.h>`.

| Workload | Recommended format (also supported) | Padding rule | Layout geometry |
| --- | --- | --- | --- |
| FP16 GEMM / exact `int8` GEMM | `F16_PACKED` (`LMEM_32X32_F16_PACKED`, `LMEM_16X32_F16_PACKED`) | $M \to 16$, $N \to 32$, $K \to 16$ | 64-byte `[blk][K/8][8_k][2_pair]` packed binary16 panels (`exact_i64_output=1` for `int8`) |
| FP32 GEMM | `LMEM_32X32_F32` (`LMEM_F32`, `F32`) | $M \to 32$, $N \to 32$, $K \to 8$ | 512-byte coalesced WG tiles `[wg][K/4][4_k][32]` |
| Exact `int16 × int8` GEMM | `LMEM_16X32_I32` (`I32`) | $M \to 16$, $N \to 32$, $K \to 8$ | 512-byte A tiles and 1024-byte B tiles aligned to coalesced 16-byte lane loads |
| Direct Conv2D / Conv1D (`NHWC` / `OHWI`) | `LMEM_F32`, `LMEM_16X32_I32`, `LMEM_16X32_F16_PACKED` (`LMEM_32X32_F32`, `F32`/`I32`/`F16_PACKED`) | Spatial halo $(H+2P_h)\times(W+2P_w)$, $C_{\text{in}} \to 8$, $C_{\text{out}} \to 32$ | Padded `NHWC` input; filter `[C_out/32][K_h][K_w][C_in/8]` coalesced WG tiles (1024 B for 32-bit, 512 B for FP16) |
| Implicit-GEMM Conv2D / Conv1D | `LMEM_F32` → `LMEM_32X32_F32`, `LMEM_16X32_F16_PACKED` → `F16_PACKED`, `LMEM_16X32_I32` | $M = H_{\text{out}} W_{\text{out}}$, $N = C_{\text{out}}$, $K = K_h K_w C_{\text{in}}$ | Fused single-pass im2col directly into the fastest GEMM layout |
| Elementwise (`y = a x + b`) | `F32`, `I32`, `F16_PACKED` | Count padded to 256 (`512` for FP16) | Contiguous 32-byte (8-element) lane bursts |
| Row-wise reduction (`SUM`, `MAX`) | `F32`, `I32`, `F16_PACKED` | Columns padded to 128 with operator identity (`0`, `-FLT_MAX`, `-65504`, `INT32_MIN`) | Contiguous 128-element row chunks |

Source conversion accepts `float`, `int16_t`, `int8_t`, and `int32_t`, with an
optional scale factor for floating-point targets. Packed binary16 conversion
uses freestanding round-to-nearest-even software routines
(`ss_gpu_f32_to_f16`, `ss_gpu_f16_to_f32`, `ss_gpu_pack_f16x2`) that match
IEEE-754 across all 65,536 half-precision bit patterns.

### Exact integer accumulation bounds

- **Full-range `int16 × int8` (`gpu_layout_gemm_i32_exact.cl`,
  `gpu_layout_conv2d_i32_exact.cl`):** the largest product is
  $-32768 \times -128 = 2^{22}$. Inner loops accumulate at most 496 terms
  ($62 \times 8$, worst-case sum $2{,}080{,}374{,}784 < 2^{31}$) per chunk
  before folding signed 32-bit partial sums into exact 64-bit `(low, high)`
  sums.
- **Exact `int8 × int8` via packed binary16 + FP32 dual-issue
  (`gpu_layout_gemm_i8_f32_exact.cl`):** every signed `int8` value in
  $[-128, +127]$ is represented without rounding in IEEE-754 binary16 (exact
  integer range $[-2048, +2048]$). Every unpacked product and sum of up to
  1,024 terms ($1024 \times 128^2 = 2^{24}$) is an exact integer in the 24-bit
  FP32 significand. Accumulating 1,024-term chunks ($64 \times 16$) on both
  FP32 FMAD phases and folding each exact integer chunk with `convert_int4`
  into exact 64-bit integers matches CPU `int64_t` arithmetic for arbitrary
  $K$.

## Static compiler measurements

All ten compute shaders and both diagnostic bandwidth probes compile with zero
spills and zero private scratch under `apps/gpu-program/compile.py` against
both pristine Mesa `86c7176d` and the repository's SDK PCO overlay
(`sdk/mesa/pco-*.patch`). Every overlay compute shader fits inside the 8 KiB
L0 USC instruction cache (`hotB <= 3,786 B`).

| Shader | Profile | Compiler | Temps | Local words | Resident tasks $T$ | Hot groups / ops | Hot loop bytes | Dual FMAD pairs (bank colls) | Model net / job GMAC/s |
| --- | ---: | --- | ---: | ---: | ---: | --- | ---: | --- | ---: |
| `gpu_layout_gemm_f32` | 4 | Pristine | 115 | 512 | 7 | 885 / 256 | 10,606 | 0 (0) | 2.61 / 2.56 |
| `gpu_layout_gemm_f32` | 4 | Overlay | 85 | 512 | 7 | 288 / 256 | 3,786 | 128 (38) | 10.10 / 9.36 |
| `gpu_layout_gemm_i32_exact` | 4 | Pristine | 102 | 384 | 8 | 545 / 128 | 6,600 | 0 (0) | 2.96 / 2.85 |
| `gpu_layout_gemm_i32_exact` | 4 | Overlay | 85 | 384 | 9 | 222 / 128 | 2,658 | 0 (0) | 7.25 / 6.64 |
| `gpu_layout_gemm_i8_f32_exact` | 3 | Pristine | 102 | 0 | 8 | 415 / 256 | 4,884 | 0 (0) | 5.36 / 5.02 |
| `gpu_layout_gemm_i8_f32_exact` | 3 | Overlay | 86 | 0 | 9 | 248 / 256 | 3,186 | 128 (64) | 9.79 / 8.71 |
| `gpu_layout_gemm_f16` | 3 | Pristine | 83 | 0 | 9 | 386 / 256 | 4,776 | 0 (0) | 7.51 / 7.09 |
| `gpu_layout_gemm_f16` | 3 | Overlay | 71 | 0 | 11 | 217 / 256 | 2,934 | 128 (92) | 8.80 / 8.24 |
| `gpu_layout_gemm_f32_local` | 4 | Pristine | 68 | 384 | 10 | 546 / 128 | 6,044 | 0 (0) | 3.33 / 3.24 |
| `gpu_layout_gemm_f32_local` | 4 | Overlay | 54 | 384 | 10 | 183 / 128 | 2,224 | 64 (16) | 8.54 / 8.01 |
| `gpu_layout_conv2d_f32` | 4 | Pristine | 93 | 384 | 8 | 539 / 128 | 6,368 | 0 (0) | 2.86 / 2.75 |
| `gpu_layout_conv2d_f32` | 4 | Overlay | 80 | 384 | 10 | 179 / 128 | 2,258 | 64 (25) | 7.11 / 6.47 |
| `gpu_layout_conv2d_i32_exact` | 4 | Pristine | 128 | 384 | 6 | 539 / 128 | 6,500 | 0 (0) | 2.33 / 2.21 |
| `gpu_layout_conv2d_i32_exact` | 4 | Overlay | 111 | 384 | 7 | 183 / 128 | 2,366 | 0 (0) | 5.80 / 5.13 |
| `gpu_layout_conv2d_f16` | 4 | Pristine | 95 | 192 | 8 | 385 / 128 | 4,522 | 0 (0) | 3.66 / 3.49 |
| `gpu_layout_conv2d_f16` | 4 | Overlay | 79 | 192 | 10 | 167 / 128 | 2,150 | 56 (24) | 7.22 / 6.56 |
| `gpu_layout_elemwise_fma_f32` | 3 | Overlay | 51 | 0 | 14 | 48 / 8 | 464 | 4 (0) | DRAM-bound (0.34 Gelem/s at 5.38 GB/s) |
| `gpu_layout_reduce_sum_f32` | 4 | Overlay | 19 | 32 | 32 | 12 / 4 | 122 | 0 (0) | DRAM-bound (1.35 Gelem/s at 5.38 GB/s) |
| `gpu_layout_bw_probe` | 3 | Overlay | 28 | 0 | 24 | 20 / 2 `ld.4` | 210 | 0 (0) | Diagnostic SLC/DRAM probe (12.43 / 5.05 GB/s) |
| `gpu_layout_bw_probe_ld16` | 3 | Overlay | 51 | 0 | 14 | 45 / 2 `ld.16` | 504 | 0 (0) | Diagnostic `ld.16` probe (7.37 USC / 1.84 unique GB/s) |

### Remaining compiler limitation

Pinned Mesa `86c7176d` reserves `F16SOP` (`0b0100`) in `F_SNGL_OP` without
defining its binary encoding (`docs/designs/gpu-pco-coissue.md`). Replacing
`repeat 2` `unpck.f16f16` plus dual-issue FP32 FMADs with packed FP16
sum-of-products remains blocked until an open upstream Mesa encoding is
available.

## Verification

- [gpu-compute-layout.py](../../checks/gpu-compute-layout.py): compiles the
  SDK library for freestanding AArch64 and builds all twelve unchanged `.cl`
  shaders with Clang OpenCL C 2.0 (`-x cl -cl-std=CL2.0`) under AddressSanitizer
  and UndefinedBehaviorSanitizer. Verifies all 65,536 binary16 round-trips,
  plan refusal paths, non-multiple tiles, guard bands, 32-thread
  `pthread_barrier_t` synchronization for every cooperative local-memory
  shader, full-range `+2^31` / `+2^32` (`int16 × int8`) and `2^24`
  (`int8 × int8`) boundaries, direct Conv2D/Conv1D, fused im2col-to-GEMM
  Conv2D, and both bandwidth probes against scalar CPU references.
- [gpu-compute-layout-static.py](../../checks/gpu-compute-layout-static.py):
  decodes the raw USC binaries and PCO final IR of all ten compute shaders and
  both bandwidth probes across pristine Mesa and the SDK overlay, verifying
  zero spills, zero scratch, exact paired-FMAD binary encodings, 8 KiB L0
  instruction-cache fit (`hot_bytes <= 8192`) on overlay builds, and
  groups-per-64-MAC bounds.
- [gpu-layout-bench](../../apps/gpu-layout-bench/README.md): returning native
  AArch64 application linking the SDK library and ten compiled programs across
  twelve measured slots (eight compute kernels plus four diagnostic probes:
  `gemm_f32_k128`, `bw_ld4_slc`, `bw_ld4_dram`, `bw_ld16_rep`). Passes
  `tools/sunstone-image-link.py`, offline EL3 session admission
  (`tools/session.py check --admit`), and offline `tools/board.py check`.
