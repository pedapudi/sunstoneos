# GPU linear layers in recorded Mimus recognition

The [pinned application](../../apps/mimus/source.json) uses the
[generic GPU queue](../gpu-mimus-service.md). Eight workers on port 3-1
completed a checked 512-frame recognition with the CPU reference text and
checksums. The [matched comparison](../status/mimus.md) measures the full
checked path. Its timing includes recomputing GPU sums on the CPU.

## Data flow and ownership

Mimus reads the base and overlay files into separate allocations, reserves
an arena for activations and allocates an output block. The four leases
below belong to one queue context. Use the addresses returned by
`ss_memory_acquire` and check the leases at open. See
[application memory](../application-guide.md) and the pinned
`sunstoneos/apps/mimus/gpu_linear.c`.

| Buffer | Access and lifetime |
| --- | --- |
| Base and overlay weights | GPU reads immutable weights. The first accepted job for each model requests a clean of the model data. |
| Activation arena | CPU workers finish writing the codes before the GPU reads them. Each job covers its own strided range. |
| Output block | The GPU writes sequence tags and sums. The CPU mapping is read-only. The next job can reuse the block once all readers finish. |

The 2 MiB output block reserves 64 KiB for tags. Matching the sequence and
every expected tag protects against reusing an earlier result. The application
also compares each sum with an independent scalar int64 calculation before
exposing the output to the engine. A completion alone cannot prove numerical
correctness.

## Engine requirements

The [Mimus source and engine pins](../mimus.md) select the exact-sum hook
in `firmware/components/asr/include/mimus/asr/exact_sum_hook.h`. An ordinal
selects a row in the [placement table](../recognition-dispatch.md). Before
submitting work the application checks the actual weight pointer, dimensions,
strides and activation bounds against the admitted tensor. This matters
because two layers can have the same shape and different weights.

The hook returns the number of leading channels assigned to the GPU. The
CPU computes the remaining channels. Each completed batch exposes a row
range, stride and sum width. The engine applies its own scaling and output
operations. Readers join before the next call to Finish can reuse the buffer.
[Eight-worker readout](gpu-eight-workers.md)

## Failure classes

A refused submission leaves that work to the CPU. If a sequence, tag or sum
check fails, the hook withholds the output, requests acknowledged close and
disables placement. A timeout or loss of device ownership ends recognition.
The service must establish quiescence before releasing the buffers.
[Queue lifecycle](../gpu-mimus-service.md#lifecycle-and-power-limits)

## Qualified figures

The [board record](../evidence/mimus.jsonl) `1797902839046937469-d62f16fa`
confirms 336 GPU jobs and GPU power-off. The [host and application records](../evidence/gpu-recognition.jsonl)
contain the arithmetic fixtures, modeling assumptions and separate
cooperative-program result. Use the board job count for actual queue activity.
The placement model cannot predict how many outputs the engine accepted.

## Open work

Expose consumed rows and fallback counts in the application result. Check
cache visibility across producers, read-only enforcement, fault retirement
and repeated cold and warm starts before relying on an unchecked timing.
Measure queue waits and CPU verification separately when comparing shaders.
