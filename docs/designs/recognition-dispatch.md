# Choosing the GPU share of an integer linear layer

[Application dispatch](../recognition-dispatch.md) owns the split. The OS
owns the [queue and buffer lifetime](../gpu-mimus-service.md). Timing on
the [512-frame recording](../status/mimus.md) favors the CPU over the checked
GPU path. The NPU-assisted build uses a separate quantized encoder.

## The placement table

For a layer with input depth K and N output channels, the GPU takes the
first n channels. The CPU handles the remaining N − n in groups of 16.
The pinned generator evaluates legal splits with its model of CPU work,
GPU work, cache maintenance, dispatch and readout. It chooses the shortest
modeled call, preferring fewer GPU channels on a tie. It skips unsupported
tensors and calls the recording model never reaches.

The row limit comes from three independent capacities. A workgroup covers
32 rows by 16 channels. Its 32 lanes each write a four-byte tag, so 64 KiB
holds 512 workgroups. The rest of the 2 MiB output block stores sums with
width w of four bytes for K ≤ 512, eight otherwise. The shader also limits
each job to 2²⁶ multiply-accumulates. For n greater than zero the limit is
the smallest of

- ⌊2²⁶ / (K × n)⌋ rows of arithmetic
- ⌊(2 MiB − 64 KiB) / (w × n)⌋ rows of output
- 32 × ⌊512 / ⌈n / 16⌉⌋ rows of workgroups

The generator rounds down to a multiple of 32. Zero rules out that split.
The hook can issue a shorter final job. The application checks the same
limits in `sunstoneos/apps/mimus/gpu_linear_job.h`.

## What the model can predict

The build selects the A76 pair and the generator's default 222-frame
workload. The model overlaps two CPU workers with a single GPU job and
accounts for readout. An eight-worker run on 512 frames changes the calls
and CPU scheduling. The real hook also recomputes every offered sum for
verification. Use the model to size work, and use the application result
for latency. [Model records](../evidence/recognition-dispatch.jsonl)

## Open work

Measure the time spent checking sums separately from queue waits and
engine work. Include CPU-only execution as a candidate when selecting a
split, and check the decision on held-out recordings. Compare how many
rows were accepted, refused or recomputed before adjusting placement.
