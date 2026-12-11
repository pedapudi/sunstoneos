# Pre-tiled operand layouts and compute shaders

**Status: implemented and host-tested; board timing open.** The SDK layout
library (`include/sunstone_gpu_layout.h`,
`sdk/gpu-layout/sunstone_gpu_layout.c`), ten compute shaders
(`shaders/gpu_layout_*.cl`), and the returning benchmark application
(`apps/gpu-layout-bench/`) build and pass host exact-output and static
compiler checks. Physical GMAC/s qualification on the A733 remains open.

## Hardware bounds determine the tile geometry

The Allwinner A733 integrates an Imagination PowerVR BXM-4-64 MC1 GPU
(BVNC `36.56.104.183`) with one cluster and 16 ALU pipelines running at
1008 MHz (`include/a733_gpu_opp.h`). Each pipeline executes two FP32
multiply-add phases per clock, one signed 32-bit integer multiply-add in
phase 0, and up to four FP16 multiply-adds per clock when the compiler emits
packed FP16 instructions. The 32-bit DRAM interface at 2040 MHz has a pin
bandwidth ceiling of 16.32 GB/s, and the system-level cache (SLC) uses
512-bit (64-byte) lines.

| Arithmetic mode | Peak rate (GMAC/s) | Ridge point at 16.32 GB/s (MAC/byte) |
| --- | ---: | ---: |
| Signed 32-bit integer (phase 0) | 16.128 | 0.99 |
| FP32 single-issue (pinned Mesa `86c7176d`) | 16.128 | 0.99 |
| FP32 dual-issue (phases 0 and 1) | 32.256 | 1.98 |
| FP16 packed dual-issue | 64.512 | 3.95 |

Each hardware compute task executes 32 lanes (two 16-lane instance groups).
The unified register store provides 1,792 words per pipeline after hardware
reserves (`rogue_hw_utils.h`), allocated per task in four-register increments.
A shader using $T$ temporary registers per lane admits
$\lfloor 896 / \lceil T / 4 \rceil \cdot 4 \rfloor$ resident 32-lane tasks.
The compute common store provides 4,096 words per cluster in 16-word blocks;
a shader using $L$ local words plus three system coefficients admits
$\lfloor 4096 / \lceil (3 + L) / 16 \rceil \cdot 16 \rfloor$ resident tasks.

To stay ALU-bound above every ridge point while keeping high task residency,
the primary GEMM and convolution shaders use an $8 \times 4$ workgroup
(32 lanes) in which each lane computes a $4 \times 4$ output micro-tile
(16 independent accumulators per lane, covering $T_M = 16$ output rows by
$T_N = 32$ output columns per workgroup):

- **Unique DRAM arithmetic intensity (32-bit FP32 and INT32):** across a
  four-deep step ($T_K = 4$), a workgroup reads $16 \times 4 = 64$ words of $A$
  and $32 \times 4 = 128$ words of $B$ (768 unique bytes) to execute
  $16 \times 32 \times 4 = 2048$ multiply-accumulates, giving
  $2048 / 768 = 2.67\text{ MAC/byte}$. This exceeds both the 16.128 GMAC/s
  ridge point ($2.70\times$) and the 32.256 GMAC/s FP32 dual-issue ridge point
  ($1.35\times$).
- **Unique DRAM arithmetic intensity (packed FP16):** across an eight-deep
  step ($T_K = 8$), a workgroup reads $16 \times 8 = 128$ halfs of $A$ and
  $32 \times 8 = 256$ halfs of $B$ (768 unique bytes) for
  $16 \times 32 \times 8 = 4096$ multiply-accumulates, giving
  $4096 / 768 = 5.33\text{ MAC/byte}$. This exceeds the 64.512 GMAC/s FP16
  ridge point ($1.35\times$).
- **Cache-line alignment and SLC broadcast:** each $4 \times 4$ 32-bit
  micro-panel (16 words) and each $4 \times 8$ packed FP16 micro-panel
  (16 words of two halfs each) occupies 64 bytes, matching one SLC line and
  one 16-word `nir_dma_ld_pco(16, ...)` burst. All eight `lx` lanes in the
  same `ly` row group read the same 64-byte $A$ line (8$\times$ SLC
  broadcast), and all four `ly` lanes in the same `lx` column group read the
  same 64-byte $B$ line (4$\times$ SLC broadcast). Eleven resident workgroups
  hold an active tile working set of $11 \times 768\text{ B} = 8.4\text{ KiB}$.

Direct `ld.16` pre-tiling avoids the common-store scalar `mbyp` copies and
index-register reloads observed in [operand-layout analysis](gpu-operand-layout.md).
A cooperative local-memory FP32 GEMM (`shaders/gpu_layout_gemm_f32_local.cl`,
384 common-store words, 10 resident tasks) stays alongside it to measure
on-chip common-store staging against SLC broadcast on hardware.

## Native operand layouts remove inner-loop unpacking

Applications convert weights once at model load or registration time and
convert activations once before dispatch using the freestanding C11 helpers in
[sunstone_gpu_layout.h](../../include/sunstone_gpu_layout.h) and
[sunstone_gpu_layout.c](../../sdk/gpu-layout/sunstone_gpu_layout.c). The
library performs no heap allocation and depends only on `<stddef.h>`,
`<stdint.h>`, and `<limits.h>`.

| Workload | Native formats | Padding rule | Layout geometry |
| --- | --- | --- | --- |
| GEMM (`C[M, N] = A[M, K] B^T`) | `F32`, `I32`, `F16_PACKED`, `LMEM_F32` | $M \to 16$, $N \to 32$, $K \to 16$ (`8` for `LMEM_F32`) | 32-bit: `[blk][K/4][4_k][4_elem]`; FP16: `[blk][K/8][8_k][2_pair]` |
| Direct Conv2D / Conv1D (`NHWC` / `OHWI`) | `F32`, `I32`, `F16_PACKED` | Spatial halo $(H+2P_h)\times(W+2P_w)$, $C_{\text{in}} \to 4$ (`8` for FP16), $C_{\text{out}} \to 32$ | Input padded `NHWC`; filter `[C_out/4][K_h][K_w][C_in/B][B][4]` |
| Implicit-GEMM Conv2D / Conv1D | `F32`, `I32`, `F16_PACKED` | $M = H_{\text{out}} W_{\text{out}} \to 16$, $N = C_{\text{out}} \to 32$, $K = K_h K_w C_{\text{in}} \to 16$ | Fused single-pass im2col into GEMM `A_tiled` and `B_tiled` |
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
  ($31 \times 16$, worst-case sum $2{,}080{,}374{,}784 < 2^{31}$) in GEMM and
  508 terms ($127 \times 4$) per tap chunk in Conv2D before folding signed
  32-bit partial sums into exact 64-bit `(low, high)` sums.
- **Exact `int8 × int8` via FP32 dual-issue (`gpu_layout_gemm_i8_f32_exact.cl`):**
  every `int8` operand is exactly representable in FP32, and the worst-case
  sum of 1,024 products is $1024 \times 128^2 = 2^{24}$, which fits in the
  24-bit FP32 significand without rounding. Accumulating 1,024-term chunks
  ($64 \times 16$) in FP32 and converting each chunk with `convert_int4_rte`
  into exact 64-bit integer sums runs on both FP32 multiply-add phases while
  matching CPU `int64_t` arithmetic for arbitrary $K$.

## Static compiler measurements

All ten shaders compile cleanly with zero spills and zero private scratch
under `apps/gpu-program/compile.py` against both pristine Mesa `86c7176d`
and the repository's SDK PCO overlay (`sdk/mesa/pco-*.patch`). The inner
loops unroll four 64-byte micro-panels ($T_K = 16$, 256 MACs per lane per
iteration in GEMM) so loop-boundary register copies amortize over 16 K-steps
and independent accumulators pair into dual-issue `p0: fmad; p1: fmad` groups
with eight groups between writes to each accumulator.

| Shader | Profile | Compiler | Temps | Local words | Resident tasks | Hot groups / ops | Groups per 64 ops | Dual FMAD pairs | Issue ceiling (GMAC/s) |
| --- | ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Baseline int16×int8 (`pvr_mimus_linear`) | 3 | Pristine | 94 | 0 | 9 | 216 / 64 | 216.0 | 0 | 4.78 |
| `gpu_layout_gemm_f32` | 3 | Pristine | 77 | 0 | 11 | 344 / 256 | 86.0 | 0 | 12.00 |
| `gpu_layout_gemm_f32` | 3 | Overlay | 77 | 0 | 11 | 232 / 256 | 58.0 | 112 | 17.80 |
| `gpu_layout_gemm_i8_f32_exact` | 3 | Pristine | 112 | 0 | 8 | 343 / 256 | 85.8 | 0 | 12.04 |
| `gpu_layout_gemm_i8_f32_exact` | 3 | Overlay | 112 | 0 | 8 | 231 / 256 | 57.8 | 112 | 17.87 |
| `gpu_layout_gemm_i32_exact` | 3 | Overlay | 111 | 0 | 8 | 344 / 256 | 86.0 | 0 | 12.00 |
| `gpu_layout_gemm_f16` | 3 | Pristine | 83 | 0 | 10 | 386 / 256 | 96.5 | 0 | 10.70 |
| `gpu_layout_gemm_f16` | 3 | Overlay | 83 | 0 | 10 | 274 / 256 | 68.5 | 112 | 15.07 |
| `gpu_layout_gemm_f32_local` | 4 | Overlay | 59 | 384 | 10 | 296 / 128 | 148.0 | 48 | 6.97 |
| `gpu_layout_conv2d_f32` | 3 | Overlay | 120 | 0 | 7 | 127 / 64 | 127.0 | 17 | 8.13 |
| `gpu_layout_conv2d_i32_exact` | 3 | Overlay | 102 | 0 | 8 | 78 / 32 | 156.0 | 0 | 6.62 |
| `gpu_layout_conv2d_f16` | 3 | Overlay | 125 | 0 | 7 | 218 / 128 | 109.0 | 42 | 9.47 |
| `gpu_layout_elemwise_fma_f32` | 3 | Overlay | 44 | 0 | 20 | 49 / 8 | 392.0 | 4 | 2.63 |
| `gpu_layout_reduce_sum_f32` | 4 | Overlay | 19 | 32 | 44 | 25 / 4 | 400.0 | 0 | 2.58 |

Relative to the 216-group baseline, `gpu_layout_gemm_f32` cuts inner-loop
instruction groups per 64 MACs by $2.51\times$ on pristine Mesa (to 86.0) and
by $3.72\times$ on the SDK PCO overlay (to 58.0). Full-range exact
`int16 × int8` (`gpu_layout_gemm_i32_exact`) cuts groups per 64 MACs by
$2.51\times$ to 86.0 (74.4% of the 16.128 GMAC/s integer issue ceiling).
Elementwise FMA and row reduction are DRAM-bandwidth limited at 16.32 GB/s
(1.02 Gelem/s for 16 bytes/element FMA and 4.08 Gelem/s for 4 bytes/element
reduction).

### Expected gains with Stream B compiler work

Stream B extends PCO to eliminate loop-boundary accumulator register copies
(which currently block pairing on the first and last K-step of each loop
iteration, costing 32 `mbyp` groups and 16 unpaired FMADs per 256 MACs) and
to emit packed FP16 sum-of-products (`F16SOP`, two FP16 MACs per phase):

- **FP32 and exact `int8 × int8` GEMM:** eliminating the 32 loop-boundary
  copies and pairing the remaining 32 edge FMADs reduces `gpu_layout_gemm_f32`
  from 232 to ~184 groups per 256 MACs (46.0 groups per 64 MACs, raising the
  issue ceiling from 17.80 to **22.4 GMAC/s**).
- **Packed FP16 GEMM:** replacing `nir_unpack_half_2x16` (64 `unpck` groups)
  and paired FP32 FMADs with packed FP16 dual-issue reduces `gpu_layout_gemm_f16`
  from 274 to ~134 groups per 256 MACs (33.5 groups per 64 MACs, raising the
  issue ceiling from 15.07 to **30.8 GMAC/s** at $T_K = 16$, and above
  40 GMAC/s with a $2\times$ wider K-unroll).

## Verification

- [gpu-compute-layout.py](../../checks/gpu-compute-layout.py): compiles the
  SDK library for freestanding AArch64 and builds all ten unchanged `.cl`
  shaders with Clang OpenCL C 2.0 (`-x cl -cl-std=CL2.0`) under AddressSanitizer
  and UndefinedBehaviorSanitizer. Verifies all 65,536 binary16 round-trips,
  plan refusal paths, non-multiple tiles, guard bands, 32-thread
  `pthread_barrier_t` synchronization for local-memory shaders, full-range
  `+2^31` / `+2^32` (`int16 × int8`) and `2^24` (`int8 × int8`) boundaries,
  direct Conv2D/Conv1D, and fused im2col-to-GEMM Conv2D against scalar CPU
  references.
- [gpu-compute-layout-static.py](../../checks/gpu-compute-layout-static.py):
  decodes the raw USC binaries and PCO final IR of all ten shaders across
  pristine Mesa and the SDK overlay, verifying zero spills, zero scratch,
  exact paired-FMAD binary encodings, and groups-per-64-MAC bounds.
- [gpu-layout-bench](../../apps/gpu-layout-bench/README.md): returning native
  AArch64 application linking the SDK library and eight compiled programs.
  Passes `tools/sunstone-image-link.py` and offline EL3 session admission
  (`tools/session.py check --admit`).
