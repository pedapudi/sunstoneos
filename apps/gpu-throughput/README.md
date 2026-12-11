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

Use `checks/pvr-compute-fp32.cl` for `fp32-baseline` and `fp32-grouped`.
Add `--inline-arguments` for these variants so the kernel sees the input
pointer directly in unified registers 0–1.
Use `sunstoneos/shaders/pvr_mimus_linear.cl` from mimus revision
`f0f39344788c656ed0e5c20818e00b1bd054db84` for `integer-baseline` and
`integer-grouped` with the grid argument record. The `*-baseline` variants use the pinned build and the
`*-grouped` variants use the overlay. Keep the emitted binaries, manifests
and headers in the local build cache.

For the straight-line FP32 comparison, use the grouped build of
`checks/pvr-compute-fp32.cl` as the control and compile
`checks/pvr-compute-fp32-dense.cl` with the same compiler and ABI. Put the two
headers in the `fp32-baseline` and `fp32-grouped` slots. Pass the new capture
directory as `--dense-fp32` to `checks/pvr-compute-throughput.py` alongside
the original comparison captures to verify the straight-line group sequence.

Configure `SUNSTONE_APPLICATION=gpu-throughput`, `SUNSTONE_A733_OS_GPU=ON` and
`SUNSTONE_GPU_THROUGHPUT_PROGRAMS` set to the directory containing the four
variant directories. Build `sunstone-a733-os-gpu-throughput`. The returning
session uses `--device gpu --clock-grant --result-bytes 128` and
`apps/gpu-throughput/host.py` as its application decoder. The result reports
mean, median, minimum and maximum kick-to-completion intervals and derives
GMAC/s from the total MAC count and total measured time.
