# Benchmark pre-tiled GPU operand layouts and compute shaders

`gpu-layout-bench` exercises the SDK operand layout library
(`include/sunstone_gpu_layout.h`, `sdk/gpu-layout/sunstone_gpu_layout.c`) and
eight compiled GPU compute programs on the A733 BXM-4-64 MC1:

1. `gemm-f32`: pre-tiled `ld.16` FP32 GEMM (`256 × 256 × 512`).
2. `gemm-i32-exact`: pre-tiled `ld.16` exact `int16 × int8 → int64` GEMM plus a
   full-range `+2^31` / `+2^32` boundary verification job (`K = 1040`).
3. `gemm-i8-f32-exact`: pre-tiled `ld.16` exact `int8 × int8 → int64` GEMM via
   FP32 dual-issue 1,024-term chunks plus a `K = 1040` multi-chunk boundary job.
4. `gemm-f16`: pre-tiled `ld.16` packed FP16 GEMM (`256 × 256 × 512`).
5. `gemm-f32-local`: cooperative `__local` 16×32×8 FP32 GEMM control.
6. `conv2d-f32`: direct tiled FP32 Conv2D (`32×32×32 → 64`, `3×3`, stride 1, pad 1).
7. `conv2d-i32-exact`: direct tiled exact `int16 × int8 → int64` Conv2D.
8. `conv2d-f16`: direct tiled packed FP16 Conv2D.

Each kernel warms twice, measures eight jobs from kick to interrupt completion,
records CPU layout packing time on Cortex-A76, and verifies every output element
against CPU reference arithmetic.

Configure with `SUNSTONE_A733_OS=ON`, `SUNSTONE_A733_OS_GPU=ON`,
`SUNSTONE_APPLICATION=gpu-layout-bench`, and
`SUNSTONE_GPU_LAYOUT_BENCH_PROGRAMS` pointing to the directory containing the
eight compiled program subdirectories (`gemm-f32/program.h`, etc.). Build
`sunstone-a733-os-gpu-layout-bench`. The returning session uses
`--device gpu --clock-grant --result-bytes 272` and `apps/gpu-layout-bench/host.py`
as its decoder.
