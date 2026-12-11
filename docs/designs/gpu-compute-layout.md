# Pre-tiled operand layouts and compute shaders

**Status: implemented and host-tested; board qualification open.** The SDK
layout library (`include/sunstone_gpu_layout.h`,
`sdk/gpu-layout/sunstone_gpu_layout.c`), ten compute shaders plus two memory
bandwidth probes (`shaders/gpu_layout_*.cl`), and the returning benchmark
application (`apps/gpu-layout-bench/`) build and pass host exact-output and
static compiler checks.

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
The unified register store provides 1,792 words per pipeline (896 words per
32-lane task) after hardware reserves (`rogue_hw_utils.h`), allocated in
four-register increments alongside the eight CDM vertex-in registers
configured by `drivers/gpu/pvr_compute_job.c`. The compute common store
provides 4,096 words per cluster in 16-word blocks. A shader using $R$
temporary registers per lane and $L$ local words plus three system
coefficients admits

$$T = \min\!\left(\left\lfloor\frac{896}{\lceil R / 4 \rceil \cdot 4 + 8}\right\rfloor,\; \left\lfloor\frac{4096}{\lceil (3 + L) / 16 \rceil \cdot 16}\right\rfloor,\; 64\right)$$

resident 32-lane tasks.

### Cooperative common-store staging and coalesced bursts

On BXM-4-64 MC1, `nir_dma_ld_pco` emits vector loads followed immediately by
blocking `wdf` fences (`sdk/mesa/pco-prefetch.patch` skips vector loads whose
result is consumed by `pco_comp` extracts). Replicated non-coalesced 16-word
bursts (`ld.16`) across distinct cache lines serialize on the memory-control
unit (MCU) return path and expose unhidden load latency proportional to
$1 / T$, capping throughput well below both the 16.32 GB/s DRAM roof and the
USC ALU issue rate.

All eight primary GEMM and Conv2D shaders therefore use cooperative
workgroup staging in per-workgroup common store (`__local`) with fully
coalesced 16-byte (`ld.4`) or 8-byte (`ld.2`) global loads and zero `ld.16`
bursts:

- **32×32 FP32 and FP16 GEMM (`gpu_layout_gemm_f32.cl`,
  `gpu_layout_gemm_f16.cl`):** $4 \times 8$ workgroups (32 lanes), each lane
  computing a $4 \times 8$ output micro-tile (32 FP32 accumulators per lane,
  $32 \times 32$ outputs per workgroup) with 512 common-store words
  ($T_K = 8$ FP32, $T_K = 16$ packed FP16, $T = 7$ resident tasks). Every
  lane loads 16 bytes contiguously (`lane * 16`) across the workgroup's 512-byte
  operand tile, reducing global loads to **4.0 words per 64 MACs** (FP32,
  $4.00\text{ MAC/byte}$ unique DRAM intensity) and **2.0 words per 64 MACs**
  (FP16, $8.00\text{ MAC/byte}$).
- **16×32 exact integer and control GEMMs (`gpu_layout_gemm_i32_exact.cl`,
  `gpu_layout_gemm_i8_f32_exact.cl`, `gpu_layout_gemm_f32_local.cl`):**
  $8 \times 4$ workgroups (32 lanes), each lane computing a $4 \times 4$
  output micro-tile (16 accumulators per lane, $16 \times 32$ outputs per
  workgroup) with 384 common-store words ($T = 7\text{–}9$ resident tasks),
  loading 3.0–6.0 words per 64 MACs with coalesced `ld.4` bursts.
- **Direct cooperative Conv2D (`gpu_layout_conv2d_f32.cl`,
  `gpu_layout_conv2d_i32_exact.cl`, `gpu_layout_conv2d_f16.cl`):**
  $4 \times 8$ ($32 \times 32 \times 4$, 256 local words) for FP32 and
  $8 \times 4$ ($16 \times 32 \times 4$ INT32 / $16 \times 32 \times 8$ FP16,
  192 local words) for INT32 and FP16, reading padded `NHWC` activations with
  coalesced `ld.4`/`ld.2` bursts and pre-tiled `OHWI` filters with coalesced
  `ld.4` bursts.
- **Masked byte-offset `cfN[idx0]` folding:** dynamic common-store offsets
  are bounded with explicit bitmasks (`(ly * 16u) & 0x7fu`, `(lx * 16u) &
  0x3fu`) before adding constant stage offsets. This allows NIR's unsigned
  upper-bound analysis to prove no-unsigned-wrap (`nuw`) so `nir_opt_offsets`
  and `sdk/mesa/pco-shared-offsets.patch` fold every stage read into direct
  `cfN[idx0]` operands with zero `imadd32` or `bbyp0bm_imm32` offset
  materialization inside the inner loop.

### Throughput model

Net per-64-MAC execution time on one cluster at 1008 MHz
($1\text{ instruction group} = 2\text{ GPU clocks}$,
$1032.192\text{ GMAC/s}\cdot\text{group}$) is bounded by the larger of the
ALU/synchronization issue term and the memory return term:

$$\text{eq}_{\text{alu}} = G_{64} + 23.0 \cdot W_{64} + 10.0 \cdot \mathbb{I}_{L>0}, \qquad \text{eq}_{\text{mem}} = 3.2 \cdot D_{64} + \frac{740.0 \cdot B_{16,64}}{T}$$

where $G_{64}$ is inner-loop instruction groups per 64 MACs per lane, $W_{64}$
is blocking `wdf` fences per 64 MACs (23 equivalent groups $\approx 46$ GPU
clocks per blocking wait), $10.0\text{ eqGrp}$ is common-store barrier and
addressing overhead, $D_{64}$ is 32-bit words returned per lane per 64 MACs
($3.2\text{ eqGrp/word} \approx 20.16\text{ GB/s}$ MCU→USC return bus), and
$B_{16,64}$ is non-coalesced `ld.16` bursts per 64 MACs (zero in all eight
cooperative kernels). End-to-end job time adds the fixed ~103 µs queue
dispatch overhead: $t_{\text{job}} = M_{\text{job}} / (1032.192 / \max(\text{eq}_{\text{alu}}, \text{eq}_{\text{mem}}) \cdot 10^3) + 103\;\mu\text{s}$.

## Native operand layouts remove inner-loop unpacking

Applications convert weights once at model load or registration time and
convert activations once before dispatch using the freestanding C11 helpers in
[sunstone_gpu_layout.h](../../include/sunstone_gpu_layout.h) and
[sunstone_gpu_layout.c](../../sdk/gpu-layout/sunstone_gpu_layout.c). The
library performs no heap allocation and depends only on `<stddef.h>`,
`<stdint.h>`, and `<limits.h>`.

| Workload | Native formats | Padding rule | Layout geometry |
| --- | --- | --- | --- |
| Cooperative 32×32 GEMM | `LMEM_32X32_F32`, `LMEM_32X32_F16_PACKED` | $M \to 32$, $N \to 32$, $K \to 8$ (`16` for FP16) | 512-byte coalesced WG tiles (`[wg][K/4][4_k][32]` F32; `[wg][K/8][128_u32]` F16) |
| Cooperative 16×32 GEMM | `LMEM_F32`, `LMEM_16X32_I32`, `LMEM_16X32_F16_PACKED` | $M \to 16$, $N \to 32$, $K \to 8$ (`16` for F16/i8) | 512-byte A tiles and 1024-byte B tiles aligned to coalesced 16-byte lane loads |
| Direct pre-tiled GEMM (SDK) | `F32`, `I32`, `F16_PACKED` | $M \to 16$, $N \to 32$, $K \to 16$ | 64-byte `[blk][K/4][4_k][4]` (32-bit) or `[blk][K/8][8_k][2_pair]` (FP16) panels |
| Direct Conv2D / Conv1D (`NHWC` / `OHWI`) | `LMEM_32X32_F32`, `LMEM_16X32_I32`, `LMEM_16X32_F16_PACKED` (plus direct `F32`/`I32`/`F16_PACKED`) | Spatial halo $(H+2P_h)\times(W+2P_w)$, $C_{\text{in}} \to 4$ (`8` for FP16), $C_{\text{out}} \to 32$ | Input padded `NHWC`; filter `[C_out/32][K_h][K_w][C_in/B]` 512-byte coalesced WG tiles |
| Implicit-GEMM Conv2D / Conv1D | Same as GEMM (`LMEM_16X32_F16_PACKED` targets `LMEM_32X32_F16_PACKED` GEMM) | $M = H_{\text{out}} W_{\text{out}}$, $N = C_{\text{out}}$, $K = K_h K_w C_{\text{in}}$ | Fused single-pass im2col directly into GEMM `A_tiled` and `B_tiled` |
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
  ($62 \times 8$, worst-case sum $2{,}080{,}374{,}784 < 2^{31}$) in GEMM and
  508 terms ($127 \times 4$) per tap chunk in Conv2D before folding signed
  32-bit partial sums into exact 64-bit `(low, high)` sums.
- **Exact `int8 × int8` via packed binary16 + FP32 dual-issue
  (`gpu_layout_gemm_i8_f32_exact.cl`):** every signed `int8` value in
  $[-128, +127]$ is represented without rounding in IEEE-754 binary16 (exact
  integer range $[-2048, +2048]$), halving global and common-store bandwidth
  to 3.0 words per 64 MACs. Every unpacked product and sum of up to 1,024
  terms ($1024 \times 128^2 = 2^{24}$) fits exactly in the 24-bit FP32
  significand. Accumulating 1,024-term chunks ($64 \times 16$) on both FP32
  FMAD phases and folding each chunk with `convert_int4_rte` into exact
  64-bit integers matches CPU `int64_t` arithmetic for arbitrary $K$.

## Static compiler measurements

All ten compute shaders and both diagnostic bandwidth probes compile with zero
spills and zero private scratch under `apps/gpu-program/compile.py` against
both pristine Mesa `86c7176d` and the repository's SDK PCO overlay
(`sdk/mesa/pco-*.patch`).

| Shader | Profile | Compiler | Temps | Local words | Resident tasks $T$ | Hot groups / ops | Groups per 64 ops | Dual FMAD pairs | Model net / job GMAC/s |
| --- | ---: | --- | ---: | ---: | ---: | --- | ---: | ---: | ---: |
| `gpu_layout_gemm_f32` | 4 | Pristine | 112 | 512 | 7 | 888 / 256 | 222.00 | 0 | 4.05 / 4.00 |
| `gpu_layout_gemm_f32` | 4 | Overlay | 109 | 512 | 7 | 398 / 256 | 99.50 | 96 | 7.79 / 7.61 |
| `gpu_layout_gemm_i32_exact` | 4 | Pristine | 106 | 384 | 7 | 546 / 128 | 273.00 | 0 | 3.25 / 3.22 |
| `gpu_layout_gemm_i32_exact` | 4 | Overlay | 105 | 384 | 7 | 282 / 128 | 141.00 | 0 | 5.56 / 5.47 |
| `gpu_layout_gemm_i8_f32_exact` | 4 | Pristine | 111 | 384 | 7 | 737 / 256 | 184.25 | 0 | 4.88 / 4.81 |
| `gpu_layout_gemm_i8_f32_exact` | 4 | Overlay | 109 | 384 | 7 | 362 / 256 | 90.50 | 112 | 8.77 / 8.54 |
| `gpu_layout_gemm_f16` | 4 | Pristine | 106 | 512 | 7 | 1240 / 512 | 155.00 | 0 | 5.85 / 5.74 |
| `gpu_layout_gemm_f16` | 4 | Overlay | 101 | 512 | 7 | 634 / 512 | 79.25 | 224 | 10.25 / 9.93 |
| `gpu_layout_gemm_f32_local` | 4 | Pristine | 85 | 384 | 9 | 546 / 128 | 273.00 | 0 | 3.25 / 3.22 |
| `gpu_layout_gemm_f32_local` | 4 | Overlay | 85 | 384 | 9 | 230 / 128 | 115.00 | 48 | 6.47 / 6.35 |
| `gpu_layout_conv2d_f32` | 4 | Pristine | 128 | 256 | 6 | 473 / 128 | 236.50 | 0 | 3.83 / 3.75 |
| `gpu_layout_conv2d_f32` | 4 | Overlay | 127 | 256 | 6 | 247 / 128 | 123.50 | 32 | 6.60 / 6.37 |
| `gpu_layout_conv2d_i32_exact` | 4 | Pristine | 122 | 192 | 6 | 289 / 64 | 289.00 | 0 | 2.99 / 2.94 |
| `gpu_layout_conv2d_i32_exact` | 4 | Overlay | 121 | 192 | 6 | 166 / 64 | 166.00 | 0 | 4.65 / 4.53 |
| `gpu_layout_conv2d_f16` | 4 | Pristine | 98 | 192 | 8 | 385 / 128 | 192.50 | 0 | 4.58 / 4.47 |
| `gpu_layout_conv2d_f16` | 4 | Overlay | 96 | 192 | 8 | 220 / 128 | 110.00 | 42 | 7.22 / 6.94 |
| `gpu_layout_elemwise_fma_f32` | 3 | Overlay | 44 | 0 | 17 | 49 / 8 | 392.00 | 4 | DRAM-bound (1.02 Gelem/s) |
| `gpu_layout_reduce_sum_f32` | 4 | Overlay | 19 | 32 | 32 | 25 / 4 | 400.00 | 0 | DRAM-bound (4.08 Gelem/s) |
| `gpu_layout_bw_probe` | 3 | Overlay | 26 | 0 | 24 | 26 / 2 `ld.4` | — | 0 | Diagnostic bandwidth probe |
| `gpu_layout_bw_probe_ld16` | 3 | Overlay | 51 | 0 | 14 | 29 / 2 `ld.16` | — | 0 | Diagnostic `ld.16`/stride probe |

Because cooperative local-memory staging eliminates `ld.16` MCU serialization,
all eight compute kernels are ALU-issue limited (`eq_alu > eq_mem`) on both
compilers, giving a 1.54×–1.97× overlay speedup over pristine Mesa.

### Expected gains with Stream B compiler work

Three targeted compiler passes in Stream B amplify these shaders with zero
layout or ABI changes:

1. **Vector-load `drc0`/`drc1` overlap (`pco-prefetch.patch`):** allowing
   `pco-prefetch` to advance past `pco_comp` extracts and schedule two
   independent `ld.4` bursts before `wdf` halves blocking `wdf` stalls
   (recovering 11–18 eqGrp/64 MACs on all eight cooperative kernels).
2. **Loop-boundary accumulator coalescing:** eliminating the 32 loop-edge
   accumulator copies (`mbyp`) and pairing the first K-step's 32 unpaired
   FMADs lowers `gpu_layout_gemm_f32` from 99.5 to ~78 groups/64 MACs
   (~10.5 GMAC/s) and `gpu_layout_gemm_f16` from 79.3 to ~70 groups/64 MACs.
3. **Packed FP16 `F16SOP` lowering:** replacing `nir_unpack_half_2x16` and
   paired FP32 FMADs with packed FP16 dual-issue lifts `gpu_layout_gemm_f16`
   and `gpu_layout_gemm_i8_f32_exact` above 16–22 GMAC/s.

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
  zero spills, zero scratch, exact paired-FMAD binary encodings, and
  groups-per-64-MAC bounds.
- [gpu-layout-bench](../../apps/gpu-layout-bench/README.md): returning native
  AArch64 application linking the SDK library and ten compiled programs across
  twelve measured slots (eight compute kernels plus four diagnostic probes:
  `gemm_f32_k128`, `bw_ld4_slc`, `bw_ld4_dram`, `bw_ld16_rep`). Passes
  `tools/sunstone-image-link.py`, offline EL3 session admission
  (`tools/session.py check --admit`), and offline `tools/board.py check`.
