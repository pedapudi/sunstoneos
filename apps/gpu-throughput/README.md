# Measure PowerVR compiler throughput

`gpu-throughput` compares PowerVR Unified Shading Cluster (USC) code generated
by pristine pinned Mesa `86c7176d` against the SunstoneOS PowerVR Compiler
(PCO) overlay across two matched workloads (four compiled programs total). Each
program runs two warmup jobs followed by sixteen timed jobs measured from
firmware KICK to interrupt completion, the CPU checks every output word against
reference arithmetic, and the GPU retirement receipt counts all 72 jobs. See
[gpu-compute-throughput.md](../../docs/designs/gpu-compute-throughput.md) for
the measurement design and port 3-1 results.

## Compile the four program variants

Using the paired native host compilers built from pristine Mesa `86c7176d` and
the SDK's PCO overlay ([sdk/mesa/README.md](../../sdk/mesa/README.md#powervr-compute-code-generation)),
compile four variants into subdirectories `fp32-baseline`, `fp32-grouped`,
`integer-baseline`, and `integer-grouped` under one parent directory in the
local build cache.

```sh
python3 -B tools/gpu-program-compile.py compile --profile 3 --session --queue-program \
  --source "$source" --mesa "$mesa" --build "$native_build" \
  --ninja "$ninja" --output "$programs/$variant"
```

- **`fp32-baseline` and `fp32-grouped`.** Compile
  `checks/pvr-compute-fp32-alu.cl` with `--profile 3 --session --queue-program --inline-arguments`.
  Each lane runs 4,096 register-resident 32-bit floating-point (FP32)
  multiply-adds across eight independent accumulators so Arithmetic Logic Unit
  (ALU) execution dominates dispatch and memory latency.
- **`integer-baseline` and `integer-grouped`.** Compile
  `checks/pvr-compute-integer-local.cl` with `--profile 4 --session --queue-program`
  for cooperative on-chip local-memory staging and full-range signed 64-bit
  boundary verification.

Build `*-baseline` with pristine Mesa `86c7176d` and `*-grouped` with the SDK
PCO overlay. Keep emitted binaries, manifests, and generated `program.h`
headers inside the local build cache.

## Build and decode

Configure with `SUNSTONE_A733_OS=ON`, `SUNSTONE_APPLICATION=gpu-throughput`,
and `SUNSTONE_GPU_THROUGHPUT_PROGRAMS` pointing to the directory containing all
four variant subdirectories, then build `sunstone-a733-os-gpu-throughput`.

The application pins its main task to Cortex-A76 core 6, waits for
`ss_clock_ready() && !ss_throttled()` before creating its first GPU context,
and uses a 4-second context-create wait. It takes no input files, declares its
128-byte result (`ss_result_bytes`), and is decoded by
`apps/gpu-throughput/host.py`, which reports mean, median, minimum, and maximum
kick-to-completion intervals, billion multiply-accumulates per second (GMAC/s),
and grouped-over-baseline speedups.
