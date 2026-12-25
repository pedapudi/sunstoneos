# Choosing the GPU share of an integer linear layer

[Application dispatch](../recognition-dispatch.md) chooses how many output channels of each integer linear layer run on the graphics processing unit (GPU). SunstoneOS owns the [GPU compute queue and buffer lifetime](../gpu-mimus-service.md). Board timing on the [512-frame recording](../status/mimus.md) favors central processing unit (CPU) execution over the checked GPU path, and the neural processing unit (NPU) build uses a separate quantized encoder.

## The placement table

Consider a linear layer with input depth `K` (inner dot-product length) and `N` output channels. For a split parameter `n` (`0 <= n <= N`), the GPU computes the first `n` output channels and the CPU computes the remaining `N - n` channels in groups of 16. At build time, the pinned generator (`sunstoneos/apps/os/placement.py` in Mimus) evaluates every legal split using a time model covering CPU compute, GPU compute, cache maintenance, submission dispatch, and CPU readout. It selects the split with the shortest modeled duration and breaks ties toward fewer GPU channels. Unsupported tensor shapes and layers that the recording workload never invokes receive `n = 0`.

For any positive `n`, the maximum activation rows per GPU job (`job_rows`) is bounded by three fixed hardware and buffer limits. One PowerVR compute workgroup covers 32 activation rows by 16 output channels using 32 lanes. Each lane writes one four-byte sequence tag into a dedicated 64 KiB tag area, which fits at most 512 workgroups (`65,536 / (32 × 4)`). The remaining `2 MiB - 64 KiB` of the 2 MiB output block stores integer sums of width `w` bytes, where `w = 4` when `K <= 512` (so int16 × int8 sums fit in signed 32-bit integers) and `w = 8` otherwise. The shader also caps each job at 2²⁶ multiply-accumulate operations to bound per-job execution time. The row limit is therefore the smallest of these three counts.

- `⌊2²⁶ / (K × n)⌋` rows from the per-job arithmetic limit.
- `⌊(2 MiB - 64 KiB) / (w × n)⌋` rows from the output sum buffer capacity.
- `32 × ⌊512 / ⌈n / 16⌉⌋` rows from the 512-workgroup tag buffer capacity.

The generator rounds the minimum down to a multiple of 32 (one workgroup height). A result of zero rules out that split. At runtime, the hook may issue a shorter final job for the remaining rows of a layer, and `sunstoneos/apps/mimus/gpu_linear_job.h` enforces the same three bounds before submission.

## What the model can predict

The current build configures the generator for the two-core Cortex-A76 pair and its default 222-frame bench workload. That host model assumes two CPU workers overlapping one GPU job plus CPU readout. Running eight CPU workers on a 512-frame recording changes both the layer call sizes and CPU concurrency, and the board hook also recomputes every GPU sum on the CPU for verification. Use the generator to size legal jobs, and rely on board measurements for actual latency. See [model records](../evidence/recognition-dispatch.jsonl).

## Open work

Measure GPU sum verification separately from queue waits and device execution across shapes. Add CPU-only execution as an explicit candidate when choosing each layer's split, and evaluate placement choices on held-out recordings. Compare accepted, refused, and recomputed row counts before tuning the table further.
