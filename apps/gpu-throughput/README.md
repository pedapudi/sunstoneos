# Measure PowerVR compiler throughput

The application runs the pinned Mesa and SunstoneOS PCO versions of two
programs. Each program warms twice and runs sixteen measured jobs. The CPU
checks every final output, and the GPU receipt counts all 72 jobs. See the
[measurement design](../../docs/designs/gpu-compute-throughput.md).

Use the [paired native compiler builds](../../sdk/mesa/README.md#powervr-compute-code-generation)
from Mesa `86c7176d` and the SDK's PCO overlay. Run the same command for each
combination of sources and compiler build directories.

```sh
python3 -B apps/gpu-program/compile.py compile --profile 3 --session --queue-program \
  --source "$source" --mesa "$mesa" --build "$native_build" \
  --ninja "$ninja" --output "$programs/$variant"
```

Use `checks/pvr-compute-fp32-alu.cl` (profile 3 with `--inline-arguments`) for
`fp32-baseline` and `fp32-grouped`; each lane runs 4,096 register-resident
multiply-adds across eight independent accumulators so dispatch and memory cost
remain small relative to ALU execution. Use `checks/pvr-compute-integer-local.cl`
(profile 4) for `integer-baseline` and `integer-grouped` with the local-memory
ABI and full-range boundary verification. The `*-baseline` variants use the
pinned build and the `*-grouped` variants use the overlay. Keep the emitted
binaries, manifests and headers in the local build cache.

Configure `SUNSTONE_APPLICATION=gpu-throughput`, `SUNSTONE_A733_OS_GPU=ON` and
`SUNSTONE_GPU_THROUGHPUT_PROGRAMS` set to the directory containing the four
variant directories. Build `sunstone-a733-os-gpu-throughput`. The application
runs on core 6, waits for `ss_clock_ready() && !ss_throttled()` before creating
its first GPU context, and uses a 4 s context-create wait. The returning
session uses `--device gpu --clock-grant --result-bytes 128` and
`apps/gpu-throughput/host.py` as its application decoder. The result reports
mean, median, minimum and maximum kick-to-completion intervals, GMAC/s, and
grouped-over-baseline speedups.
