# Pre-tiled operand layouts and compute shaders

The GPU operand layout library, ten compute shaders, two memory bandwidth
probes, and the returning benchmark application are implemented, host-tested,
and board-measured on port 3-1. The library lives in
[sunstone_gpu_layout.h](../../include/sunstone_gpu_layout.h) and
[sunstone_gpu_layout.c](../../sdk/gpu-layout/sunstone_gpu_layout.c), the shader
sources live in `shaders/gpu_layout_*.cl`, and the benchmark application is
[apps/gpu-layout-bench/](../../apps/gpu-layout-bench/README.md).

This design assumes familiarity with matrix multiplication (GEMM), 2D
convolution (Conv2D), GPU workgroups, and cache lines. Pre-tiling rearranges
matrix and tensor elements on the CPU once before GPU dispatch so every shader
lane reads contiguous, aligned 64-byte bursts without inner-loop bounds checks
or byte unpacking.

## Hardware bounds determine the tile geometry

The Allwinner A733 integrates an Imagination PowerVR BXM-4-64 MC1 GPU (hardware
version code BVNC `36.56.104.183`) with one Unified Shading Cluster (USC) and
16 Arithmetic Logic Unit (ALU) pipelines running at 1008 MHz
(`include/a733_gpu_opp.h`). Each pipeline executes two 32-bit floating-point
(FP32) fused multiply-add (FMAD) phases per clock, one signed 32-bit integer
multiply-add in Phase 0, and up to four 16-bit floating-point (FP16)
multiply-adds per clock if packed FP16 instructions are emitted. The 32-bit
LPDDR4-4080 memory interface has a 16.32 GB/s theoretical pin rate, and the
System-Level Cache (SLC) uses 512-bit (64-byte) cache lines.

Board measurements on A733 silicon constrain real shaders below those
theoretical peaks. In the table below, `eqGrp` denotes equivalent instruction
groups per 32-lane hardware task, and `T` denotes the number of resident
32-lane tasks on the cluster.

| Resource | Theoretical peak | Measured on A733 silicon | Effective model parameter |
| --- | ---: | ---: | --- |
| FP32 dual-issue FMAD (register-resident) | 32.256 GMAC/s | 24.61 GMAC/s (0 bank conflicts) / 19.21 GMAC/s (0.75 conflicts/dual) | `+0.21 eqGrp` per paired `p0+p1` FMAD plus `+0.38 eqGrp` per mod-8 bank conflict |
| Signed INT32 Phase 0 (`imadd32.s`) | 16.128 GMAC/s | — | `1.00 eqGrp` per `imadd32.s` |
| SLC to USC return bus (`bw_ld4_slc`) | 20.16 GB/s | 12.43 GB/s (13.46 net, 10.78 GB/s in combined run) | `4.77 eqGrp` per 32-bit word returned |
| Sequential DRAM streaming (`bw_ld4_dram`) | 16.32 GB/s | 5.05 GB/s (5.38 net) | 3.0× below LPDDR4 pin rate |
| Replicated `ld.16` 8 KiB stride (`bw_ld16_rep`) | — | 7.37 GB/s USC / 1.84 unique (7.54 net USC) | `450.0 / T` `eqGrp` per `ld.16` burst |
| Fixed queue dispatch floor | — | ~103 µs/job | `t0_disp = 103.0 µs` |
| Scattered output store epilogue | — | 160.3 µs per 256 KiB (`st.2`) | `160.3 µs` for 65,536 FP32 outputs, `320.7 µs` for 65,536 `int64_t` outputs |
| L0 USC instruction cache | — | 8 KiB hot-loop knee | `+36%` ALU penalty when `hotB > 8,192 B` |

Each hardware compute task runs 32 lanes (two 16-lane instance groups). After
hardware reserves (`rogue_hw_utils.h`), the unified register store offers 1,792
32-bit words per pipeline (896 words per 32-lane task), allocated in
four-register increments alongside the eight Compute Data Master (CDM)
vertex-in registers configured in `drivers/gpu/pvr_compute_job.c`. The compute
common store offers 4,096 words per cluster allocated in 16-word blocks. A
shader using $R$ temporary registers per lane and $L$ local-memory words plus
three system-value coefficients admits

$$T = \min\!\left(\left\lfloor\frac{896}{\lceil R / 4 \rceil \cdot 4 + 8}\right\rfloor,\; \left\lfloor\frac{4096}{\lceil (3 + L) / 16 \rceil \cdot 16}\right\rfloor,\; 64\right)$$

resident 32-lane tasks simultaneously.

### Fastest measured path per operation and type

Board measurements split the compute kernels into two operating regimes.

- **Direct pre-tiled 16-bit operands (`gpu_layout_gemm_f16.cl`,
  `gpu_layout_gemm_i8_f32_exact.cl`).** The `SS_GPU_LAYOUT_F16_PACKED` format
  halves memory traffic to 2 bytes per element. Skipping common-store
  addressing keeps both hot loops under 3.2 KiB (well inside the 8 KiB L0
  instruction cache) with high task residency ($T = 11$ and $T = 9$).
  `gpu_layout_gemm_f16.cl` loads direct 64-byte `ld.16` micro-panels (8.17
  GMAC/s measured on silicon). `gpu_layout_gemm_i8_f32_exact.cl` uses
  software-pipelined `ld.4` loads (no `ld.16` bursts) and exact 64-block FP32
  accumulation folded with `convert_int4` to `int64_t`. Post-allocation
  Wait-for-Data-Fence (`wdf`) sinking in `sdk/mesa/pco-prefetch.patch` hides
  seven of eight load pairs behind the trailing 16 FMADs (`ld` to `wdf`
  distance of 14 ALU groups), reaching 8.078 GMAC/s on port 3-1.
- **Cooperative common-store staging for 32-bit GEMM and all direct Conv2D
  kernels (`gpu_layout_gemm_f32.cl`, `gpu_layout_gemm_f32_local.cl`,
  `gpu_layout_gemm_i32_exact.cl`, `gpu_layout_conv2d_f32.cl`,
  `gpu_layout_conv2d_i32_exact.cl`, `gpu_layout_conv2d_f16.cl`).** For 32-bit
  operands and spatial convolutions, direct `ld.16` hits the 12.43 GB/s SLC
  return limit and `ld.16` burst serialization. Staging tiles cooperatively in
  OpenCL `__local` memory with coalesced `ld.4` and `ld.2` loads reduces global
  memory reads to 3.0–6.0 words per 64 MACs while keeping every overlay hot
  loop below 3.8 KiB. Because each 32-lane workgroup occupies one hardware
  task, the PCO compiler lowers `barrier(CLK_LOCAL_MEM_FENCE)` to zero hardware
  barrier instructions.
  - `gpu_layout_gemm_f32.cl` uses a $4 \times 8$ workgroup ($32 \times 32
    \times 8$ tile, 512 local words, $T = 7$, 4.0 words per 64 MACs, 64-bit
    `st.2` epilogue).
  - `gpu_layout_gemm_f32_local.cl` uses an $8 \times 4$ workgroup ($16 \times
    32 \times 8$ tile, 384 local words, $T = 10$, 64-bit `st.2` epilogue).
  - `gpu_layout_gemm_i32_exact.cl` uses an $8 \times 4$ workgroup ($16 \times
    32 \times 8$ tile, 384 local words, $T = 9$, exact `int16 × int8 → int64`).
  - `gpu_layout_conv2d_f32.cl` and `gpu_layout_conv2d_i32_exact.cl` use
    $8 \times 4$ workgroups ($16 \times 32 \times 8$ input-channel stage, 384
    local words, $T = 10$ and $T = 7$, with a `st.2` epilogue on FP32).
  - `gpu_layout_conv2d_f16.cl` uses an $8 \times 4$ workgroup ($16 \times 32
    \times 8$ input-channel stage, 192 local words, $T = 10$, `st.2` epilogue).
- **Masked byte-offset `cfN[idx0]` folding.** Shaders bound dynamic
  common-store offsets with explicit bitmasks (`(ly * 16u) & 0x7fu`,
  `(lx * 16u) & 0x3fu`) before adding constant stage offsets so the Mesa NIR
  intermediate representation proves no-unsigned-wrap and
  `sdk/mesa/pco-shared-offsets.patch` folds stage reads directly into
  `cfN[idx0]` coefficient operands.
- **Vector `st.2` output epilogues.** FP32 kernels issue two 64-bit `st.2`
  stores per 4-column row (`nir_dma_st_pco(0, addr, u.x, u.y)`) whenever all
  four columns lie in bounds, halving scattered output store transactions on
  short-depth ($K$) shapes compared with four scalar `st.1` stores.

### Throughput model

With the measured BXM-4-64 hardware constants fixed and two fitted stall
coefficients ($c_{\text{raw}} = 1.04$, $c_{\text{wdf}} = 13.12$, fitted on
non-`int8` board runs with 5.04% root-mean-square (RMS) error across the nine
fixed-overlay kernels and 5.08% RMS across all fourteen layout runs, predicting
unpipelined `gemm_i8` within 1.7% blind), net per-64-MAC execution time on one
cluster at 1008 MHz ($1032.192\text{ GMAC/s}\cdot\text{eqGrp}$) is bounded by

$$\text{eq}_{\text{alu}} = \left(G_{\text{dyn},64} + U_{64} + 0.21\,F_{2,64} + 0.38\,B_{\text{bank},64} + 1.04\,R_{1..4,64}\,\frac{\max(0,\,11 - T)}{T}\right) I_{\text{ic}} + 13.12\,W_{\text{win},64}$$

$$\text{eq}_{\text{mem}} = 4.77\,D_{64} + \frac{450.0\,B_{16,64}}{T}$$

$$t_{\text{job}} = \frac{\text{MACs}_{\text{job}}}{1032.192\times 10^3 / \max(\text{eq}_{\text{alu}},\,\text{eq}_{\text{mem}})} + 103.0\;\mu\text{s} + t_{\text{epi}}$$

Every symbol is normalized per 64 MACs unless stated otherwise.

- $G_{\text{dyn},64}$ is the dynamic instruction-group count (hot-loop body,
  loop-control groups, and amortized prologue, outer-loop, and chunk-fold
  groups).
- $U_{64}$ is the extra issue slot per `repeat 2` `unpck.f16f16` group (one
  extra group per `unpck`).
- $F_{2,64}$ is the count of dual-issue Phase-0 plus Phase-1 FP32 `fmad` groups
  (`0.21` fixed dual-issue overhead measured on conflict-free `fp32-alu` at
  24.61 GMAC/s).
- $B_{\text{bank},64}$ is the count of modulo-8 unified-store read bank
  conflicts among distinct `s0`–`s5` sources in dual-issue `fmad` groups
  (`0.38 eqGrp` per conflict, derived from `fp32-alu` at 19.21 versus 24.61
  GMAC/s).
- $R_{1..4,64}$ is the count of hot-loop groups with a read-after-write
  dependency of distance 1 to 4 groups, incurring pipeline stalls whenever
  resident task occupancy $T < 11$.
- $I_{\text{ic}}$ is the instruction-cache factor (`1.36` when hot-loop code
  size exceeds 8,192 bytes, `1.0` otherwise).
- $W_{\text{win},64}$ is the count of unhidden `wdf` wait windows (consecutive
  `wdf` groups form one window, and any window whose `ld` to `wdf` distance is
  at least 10 ALU groups is hidden behind ALU issue at $T \ge 9$ and
  contributes `0`).
- $D_{64}$ is the count of 32-bit words returned per lane (`4.77 eqGrp/word`,
  matching the 12.43 GB/s measured `bw_ld4_slc` ceiling, 13.46 GB/s net).
- $B_{16,64}$ is the count of replicated `ld.16` bursts per 64 MACs
  (`450.0 / T` `eqGrp`, matching the 7.37 GB/s USC / 1.84 GB/s unique
  `bw_ld16_rep` measurement at $T = 14$).
- $t_{\text{epi}}$ is the output-store epilogue duration measured from
  `gemm_f32` at $K = 512$ versus $K = 128$ (`160.3 µs` for 65,536 FP32 outputs
  written as 32,768 `st.2` stores totaling 256 KiB, and `320.7 µs` for 65,536
  `int64_t` outputs written as 65,536 `st.2` stores totaling 512 KiB).

## Native operand layouts remove inner-loop unpacking

Applications convert static weights once at model load or registration time and
convert dynamic activations once before dispatch using the freestanding C11
helpers in [sunstone_gpu_layout.h](../../include/sunstone_gpu_layout.h) and
[sunstone_gpu_layout.c](../../sdk/gpu-layout/sunstone_gpu_layout.c). The
library performs no heap allocation and depends only on `<stddef.h>`,
`<stdint.h>`, and `<limits.h>`. All planning and packing functions return
`SS_GPU_LAYOUT_OK` (`0`) on success or a negative error code
(`SS_GPU_LAYOUT_INVALID`, `SS_GPU_LAYOUT_TOO_SMALL`, or
`SS_GPU_LAYOUT_OVERFLOW`), leaving caller buffers owned by the caller.

| Workload | Recommended format (also supported) | Padding rule | Layout geometry |
| --- | --- | --- | --- |
| FP16 GEMM / exact `int8` GEMM | `F16_PACKED` (`LMEM_32X32_F16_PACKED`, `LMEM_16X32_F16_PACKED`) | $M \to 16$, $N \to 32$, $K \to 16$ | 64-byte `[blk][K/8][8_k][2_pair]` packed binary16 panels (`exact_i64_output=1` for `int8`) |
| FP32 GEMM | `LMEM_32X32_F32` (`LMEM_F32`, `F32`) | $M \to 32$, $N \to 32$, $K \to 8$ | 512-byte coalesced workgroup tiles `[wg][K/4][4_k][32]` |
| Exact `int16 × int8` GEMM | `LMEM_16X32_I32` (`I32`) | $M \to 16$, $N \to 32$, $K \to 8$ | 512-byte A tiles and 1024-byte B tiles aligned to coalesced 16-byte lane loads |
| Direct Conv2D / Conv1D (`NHWC` / `OHWI`) | `LMEM_F32`, `LMEM_16X32_I32`, `LMEM_16X32_F16_PACKED` (`LMEM_32X32_F32`, `F32`/`I32`/`F16_PACKED`) | Spatial halo $(H+2P_h)\times(W+2P_w)$, $C_{\text{in}} \to 8$, $C_{\text{out}} \to 32$ | Padded `NHWC` input and `[C_out/32][K_h][K_w][C_in/8]` coalesced filter tiles (1024 B for 32-bit, 512 B for FP16) |
| Implicit-GEMM Conv2D / Conv1D | `LMEM_F32` → `LMEM_32X32_F32`, `LMEM_16X32_F16_PACKED` → `F16_PACKED`, `LMEM_16X32_I32` | $M = H_{\text{out}} W_{\text{out}}$, $N = C_{\text{out}}$, $K = K_h K_w C_{\text{in}}$ | Fused single-pass image-to-column (im2col) lowering directly into the fastest GEMM layout |
| Elementwise (`y = a x + b`) | `F32`, `I32`, `F16_PACKED` | Count padded to 256 (`512` for FP16) | Contiguous 32-byte (8-element) lane bursts |
| Row-wise reduction (`SUM`, `MAX`) | `F32`, `I32`, `F16_PACKED` | Columns padded to 128 with operator identity (`0`, `-FLT_MAX`, `-65504`, `INT32_MIN`) | Contiguous 128-element row chunks |

Here `NHWC` orders tensor axes as batch, height, width, and channels, while
`OHWI` orders convolution filters as output channels, kernel height, kernel
width, and input channels. Source conversion accepts `float`, `int16_t`,
`int8_t`, and `int32_t`, with an optional floating-point scale factor. Packed
binary16 conversion uses freestanding round-to-nearest-even software routines
(`ss_gpu_f32_to_f16`, `ss_gpu_f16_to_f32`, `ss_gpu_pack_f16x2`) that match
IEEE-754 across all 65,536 half-precision bit patterns.

### Exact integer accumulation bounds

- **Full-range `int16 × int8` (`gpu_layout_gemm_i32_exact.cl`,
  `gpu_layout_conv2d_i32_exact.cl`).** The largest single product is
  $-32768 \times -128 = 2^{22}$. Inner loops accumulate at most 496 terms
  ($62 \times 8$, giving a worst-case sum of $2{,}080{,}374{,}784 < 2^{31}$)
  per chunk before folding signed 32-bit partial sums into exact 64-bit
  `(low, high)` sums.
- **Exact `int8 × int8` via packed binary16 and FP32 dual-issue
  (`gpu_layout_gemm_i8_f32_exact.cl`).** Every signed `int8` value in
  $[-128, +127]$ converts without rounding to IEEE-754 binary16 (whose exact
  integer range is $[-2048, +2048]$). Every unpacked product and sum of up to
  1,024 terms ($1024 \times 128^2 = 2^{24}$) is exact in the 24-bit FP32
  significand. Accumulating 1,024-term chunks ($64 \times 16$) across both FP32
  FMAD phases and folding each chunk with `convert_int4` into signed 64-bit
  integers matches CPU `int64_t` arithmetic for arbitrary $K$.

## Static compiler measurements

All ten compute shaders and both bandwidth probes compile with zero spills and
zero private scratch under `tools/gpu-program-compile.py` on both pristine Mesa
`86c7176d` and the repository's SDK PCO overlay (`sdk/mesa/pco-*.patch`). Every
overlay compute shader fits inside the 8 KiB L0 USC instruction cache
(`hotB <= 3,786 B`).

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

## Board measurements

Port 3-1 ran `gpu-layout-bench` across pristine and overlay compiler builds
with exact CPU output verification on every kernel
([GPU evidence](../evidence/gpu.jsonl)).

| Record | Build | Highlighted measurements |
| --- | --- | --- |
| `1797019104045361102-25adb198` | Pristine Mesa baseline | `gemm_f32` 2.42 GMAC/s, `gemm_f16` 7.67 GMAC/s, `gemm_i8_f32_exact` 5.07 GMAC/s, `gemm_i32_exact` 2.72 GMAC/s, `conv2d_f32` 2.64 GMAC/s |
| `1797019063711300153-8651211d` | SDK overlay initial suite | `gemm_f32` 6.62 GMAC/s, `gemm_f16` 7.77 GMAC/s, `gemm_i8_f32_exact` 5.58 GMAC/s, `gemm_i32_exact` 4.69 GMAC/s, `gemm_f32_local` 5.64 GMAC/s, `conv2d_f32` 5.08 GMAC/s, `conv2d_i32_exact` 3.55 GMAC/s, `conv2d_f16` 5.5 GMAC/s, `gpu_slc_read` 10.78 GB/s, `gpu_dram_stream` 5.05 GB/s |
| `1797057668141702478-fbaf4f9f` | SDK overlay tuned | `gemm_i8_f32_exact` 7.173 GMAC/s (66,048 exact sums), `gemm_f32` 9.132 GMAC/s, `gemm_i32_exact` 6.213 GMAC/s, `conv2d_f16` 7.142 GMAC/s |
| `1797062579904221309-5d1ac21a` | SDK overlay with `wdf` sinking | `gemm_i8_f32_exact` 8.078 GMAC/s (66,048 exact sums), `gemm_f32` 9.158 GMAC/s, `gemm_f32_local` 7.532 GMAC/s |

### Remaining compiler limitation

Pinned Mesa `86c7176d` reserves `F16SOP` (`0b0100`) in `F_SNGL_OP` without
defining its binary bitfield layout ([gpu-pco-coissue.md](gpu-pco-coissue.md)).
Replacing `repeat 2` `unpck.f16f16` plus dual-issue FP32 FMADs with native
packed FP16 sum-of-products remains blocked until an open upstream Mesa
encoding exists.

## Verification

- **[gpu-compute-layout.py](../../checks/gpu-compute-layout.py) (host).**
  Compiles the SDK library for freestanding AArch64 and builds all twelve
  unchanged `.cl` shaders with Clang OpenCL C 2.0 (`-x cl -cl-std=CL2.0`) under
  AddressSanitizer and UndefinedBehaviorSanitizer. Verifies all 65,536 binary16
  round-trips, plan refusal paths, non-multiple tiles, guard bands, 32-thread
  `pthread_barrier_t` synchronization for every cooperative local-memory
  shader, full-range `+2^31` / `+2^32` (`int16 × int8`) and `2^24`
  (`int8 × int8`) boundaries, direct Conv2D and Conv1D, fused im2col-to-GEMM
  Conv2D, and both bandwidth probes against scalar CPU references.
- **[gpu-compute-layout-static.py](../../checks/gpu-compute-layout-static.py)
  (host).** Decodes the raw USC binaries and PCO final intermediate
  representation of all ten compute shaders and both bandwidth probes across
  pristine Mesa and the SDK overlay, verifying zero spills, zero scratch, exact
  paired-FMAD binary encodings, 8 KiB L0 instruction-cache fit
  (`hot_bytes <= 8192`) on overlay builds, and groups-per-64-MAC bounds.
- **[gpu-layout-bench](../../apps/gpu-layout-bench/README.md) (board).**
  Returning native AArch64 application linking the SDK library and ten compiled
  programs across twelve measured slots (eight compute kernels plus four
  diagnostic probes: `gemm_f32_k128`, `bw_ld4_slc`, `bw_ld4_dram`, and
  `bw_ld16_rep`). Passes `tools/sunstone-image-link.py`, offline
  `tools/board.py check`, and the port 3-1 runs listed above.
