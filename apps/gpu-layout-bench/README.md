# Benchmark pre-tiled GPU operand layouts and diagnostic probes

`gpu-layout-bench` benchmarks the freestanding GPU operand layout library
([sunstone_gpu_layout.h](../../include/sunstone_gpu_layout.h),
[sunstone_gpu_layout.c](../../sdk/gpu-layout/sunstone_gpu_layout.c)) and ten
compiled PowerVR compute programs across twelve measured slots on the Allwinner
A733 BXM-4-64 MC1 GPU. See
[gpu-compute-layout.md](../../docs/designs/gpu-compute-layout.md) for hardware
ceilings, static compiler metrics, and port 3-1 board measurements.

## Measured slots

Each slot runs two warmup jobs followed by eight timed jobs measured from
firmware KICK to interrupt completion, records Cortex-A76 CPU operand packing
time, and verifies every output element against CPU reference arithmetic.

1. **`gemm_f32`.** Cooperative local-memory `32×32×8` 32-bit floating-point
   (FP32) matrix multiplication (`256×256×512`, 64-bit `st.2` output epilogue).
2. **`gemm_i32_exact`.** Cooperative local-memory `16×32×8` exact signed
   `int16 × int8 → int64` GEMM plus a `16×32×1040` full-range `+2^31` / `+2^32`
   boundary verification job.
3. **`gemm_i8_f32_exact`.** Direct software-pipelined `ld.4` pre-tiled
   `16×32×16` exact signed `int8 × int8 → int64` GEMM using
   `SS_GPU_LAYOUT_F16_PACKED` with zero barriers, plus a `16×32×1040` boundary
   verification job crossing `2^24`.
4. **`gemm_f16`.** Direct `ld.16` pre-tiled `16×32×16` packed 16-bit
   floating-point (FP16) GEMM using `SS_GPU_LAYOUT_F16_PACKED` with zero
   barriers (`256×256×512`).
5. **`gemm_f32_local`.** Cooperative local-memory `16×32×8` FP32 GEMM (`st.2`
   epilogue, `256×256×512`), providing a `16×32` versus `32×32` tile control
   against `gemm_f32`.
6. **`conv2d_f32`.** Direct cooperative local-memory `16×32×8` FP32 2D
   convolution (`32×32×32 → 64`, `3×3` filter, stride 1, pad 1, `st.2`
   epilogue).
7. **`conv2d_i32_exact`.** Direct cooperative local-memory `16×32×8` exact
   `int16 × int8 → int64` Conv2D (`C_in = 8` staging).
8. **`conv2d_f16`.** Direct cooperative local-memory `16×32×8` packed FP16
   Conv2D (`st.2` epilogue).
9. **`gemm_f32_k128`.** `gemm_f32` at depth `K = 128` (`256×256×128`, 256 KiB
   working set) to separate System-Level Cache (SLC) fit from fixed dispatch
   and output-store overhead.
10. **`bw_ld4_slc`.** Coalesced `ld.4` bandwidth probe reading a 64 KiB
    SLC-resident buffer (16 MiB Unified Shading Cluster (USC) reads per job).
11. **`bw_ld4_dram`.** Coalesced `ld.4` bandwidth probe streaming sequentially
    across an 8 MiB DRAM buffer (8 MiB unique reads per job).
12. **`bw_ld16_rep`.** Replicated `lx × 8192` `ld.16` stride probe matching an
    8 KiB power-of-two stride (32 MiB USC reads, 8 MiB unique reads).

## Build and decode

Configure with `SUNSTONE_A733_OS=ON`, `SUNSTONE_APPLICATION=gpu-layout-bench`,
and `SUNSTONE_GPU_LAYOUT_BENCH_PROGRAMS` pointing to the directory holding the
ten compiled program subdirectories (`gemm-f32`, `gemm-i32-exact`,
`gemm-i8-f32-exact`, `gemm-f16`, `gemm-f32-local`, `conv2d-f32`,
`conv2d-i32-exact`, `conv2d-f16`, `bw-probe`, and `bw-probe-ld16`, each with
`program.h`). Build target `sunstone-a733-os-gpu-layout-bench`. The application
takes no input files, declares its 400-byte result (`ss_result_bytes`), and is
decoded by `apps/gpu-layout-bench/host.py`.
