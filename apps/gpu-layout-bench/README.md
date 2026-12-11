# Benchmark pre-tiled GPU operand layouts and diagnostic probes

`gpu-layout-bench` exercises the SDK operand layout library
(`include/sunstone_gpu_layout.h`, `sdk/gpu-layout/sunstone_gpu_layout.c`) and
ten compiled GPU compute programs across twelve measured slots on the A733
BXM-4-64 MC1:

1. `gemm_f32`: cooperative local-memory `32×32×8` FP32 GEMM (`256×256×512`, `st.2` epilogue).
2. `gemm_i32_exact`: cooperative local-memory `16×32×8` exact `int16 × int8 → int64`
   GEMM (`T=8`) plus a full-range `+2^31` / `+2^32` boundary verification job (`K = 1040`).
3. `gemm_i8_f32_exact`: direct `ld.4` pre-tiled `16×32×16` exact `int8 × int8 → int64`
   GEMM (`SS_GPU_LAYOUT_F16_PACKED`, zero barriers, `T=8`) plus a `K = 1040` boundary job.
4. `gemm_f16`: direct `ld.16` pre-tiled `16×32×16` packed FP16 GEMM (`SS_GPU_LAYOUT_F16_PACKED`,
   zero barriers, `T=9`, `<4 KiB` hot loop, `256×256×512`).
5. `gemm_f32_local`: cooperative local-memory `16×32×8` FP32 GEMM (`T=10`, `st.2` epilogue,
   `256×256×512`) serving as a `16×32` vs `32×32` control against `gemm_f32`.
6. `conv2d_f32`: direct cooperative local-memory `16×32×8` FP32 Conv2D (`T=8`, `st.2` epilogue,
   `32×32×32 → 64`, `3×3`, stride 1, pad 1).
7. `conv2d_i32_exact`: direct cooperative local-memory `16×32×8` exact
   `int16 × int8 → int64` Conv2D (`C_in=8` stage).
8. `conv2d_f16`: direct cooperative local-memory `16×32×8` packed FP16 Conv2D (`T=8`, `st.2` epilogue).
9. `gemm_f32_k128`: `gemm_f32` at `K = 128` (`256×256×128`, 256 KiB working set)
   to separate `K`-depth / SLC fit from fixed dispatch and output-store overhead.
10. `bw_ld4_slc`: coalesced `ld.4` bandwidth probe over a 64 KiB SLC-resident
    buffer (`16 MiB` USC reads per job).
11. `bw_ld4_dram`: coalesced `ld.4` bandwidth probe streaming sequentially across
    an 8 MiB DRAM buffer (`8 MiB` unique reads per job).
12. `bw_ld16_rep`: replicated `lx × 8192` `ld.16` probe matching the 8 KiB
    power-of-two stride pattern (`32 MiB` USC reads / `8 MiB` unique reads).

Each slot warms twice, measures eight jobs from kick to interrupt completion,
records CPU packing time on Cortex-A76, and verifies every output element
against CPU reference arithmetic.

Configure with `SUNSTONE_A733_OS=ON`, `SUNSTONE_A733_OS_GPU=ON`,
`SUNSTONE_APPLICATION=gpu-layout-bench`, and
`SUNSTONE_GPU_LAYOUT_BENCH_PROGRAMS` pointing to the directory containing the
ten compiled program subdirectories (`gemm-f32/program.h`, ...,
`bw-probe-ld16/program.h`). Build `sunstone-a733-os-gpu-layout-bench`. The
returning session uses `--device gpu --clock-grant --result-bytes 400` and
`apps/gpu-layout-bench/host.py` as its decoder.
