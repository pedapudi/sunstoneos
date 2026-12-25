# GPU linear layers in recorded Mimus recognition

The [pinned Mimus application](../../apps/mimus/source.json) submits exact-sum
linear layers through the [generic GPU compute queue](../gpu-mimus-service.md).
With eight CPU workers on port 3-1, the checked GPU build completed a 512-frame
speech recording matching the CPU reference text and checksums across 336 GPU
jobs ([status/mimus.md](../status/mimus.md)). Because that qualification build
recomputes every GPU sum on the CPU to verify numerical parity, its wall time
includes verification overhead, while CPU-only execution remains faster overall
([status/gpu.md](../status/gpu.md)).

## Data flow and ownership

At startup, Mimus reads the base and overlay model weight files into separate
memory allocations, reserves an activation arena, and allocates a 2 MiB output
block. All four buffers are acquired via `ss_memory_acquire` and bound as
leases on one GPU queue context. See
[application-guide.md](../application-guide.md) and
`sunstoneos/apps/mimus/gpu_linear.c` in the pinned Mimus checkout.

| Buffer | Access and lifetime |
| --- | --- |
| Base and overlay weights | GPU reads immutable weights. The first accepted job for each model cleans the model buffer to DRAM. |
| Activation arena | CPU workers finish writing activation codes before submission. Each job specifies its own strided clean extent. |
| Output block | GPU writes lane sequence tags and exact sums. The CPU mapping is read-only. The next job reuses the block only after all reader workers finish. |

The first 64 KiB of the 2 MiB output block hold per-lane sequence tags.
Requiring both the returned completion sequence and every expected lane tag to
match prevents stale results from an earlier job from being consumed. In
qualification builds, Mimus also checks every returned sum against independent
scalar or NEON `int64` CPU arithmetic before exposing the buffer to the
recognition engine, because a hardware completion interrupt alone does not
prove numerical correctness.

## Engine requirements

The [Mimus integration summary](../mimus.md) binds the exact-sum hook defined
in `firmware/components/asr/include/mimus/asr/exact_sum_hook.h` (in Mimus). A
tensor ordinal indexes a row of the placement table
([recognition-dispatch.md](../recognition-dispatch.md)). Before submitting any
job, the adapter verifies the live weight pointer, dimensions, strides, and
activation bounds against the admitted tensor descriptor, because distinct
layers can share identical shapes while using different weights.

The hook returns `n_gpu`, the count of leading output channels assigned to the
GPU, while CPU workers compute the remaining channels. Each completed batch
exposes its row range, stride, and sum width (`int32` or `int64`) so the engine
can apply its own scaling, bias, and residual read-out across workers
([gpu-eight-workers.md](gpu-eight-workers.md)). All reader workers join before
the next `Finish` call reuses the output buffer.

## Failure classes

A refusal returned before submission leaves that layer on the CPU while keeping
the GPU context open. If a sequence number, lane tag, or verification sum fails
to match, the hook withholds the output, requests an acknowledged close, and
disables GPU placement for the rest of the run. A job timeout or loss of device
ownership stops recognition, and the GPU service must prove hardware quiescence
and isolation before releasing any buffer leases
([gpu-mimus-service.md](../gpu-mimus-service.md#lifecycle-and-power-limits)).

## Qualified figures

Port 3-1 record `1797902839046937469-d62f16fa` in
[mimus.jsonl](../evidence/mimus.jsonl) confirms 336 completed GPU jobs, exact
transcript and checksum matches, and clean GPU power-off (4,834.654 ms total
with scalar CPU checks). Companion port 3-1 record
`1797953739886818932-393459e1` with NEON verification completed all 109,552
rows across 336 jobs with zero fallback rows in 2,662.676 ms (656.125 ms spent
verifying sums and 1,529.296 ms waiting on the queue). Additional arithmetic
fixtures, modeling assumptions, and cooperative-shader records live in
[gpu-recognition.jsonl](../evidence/gpu-recognition.jsonl). Always use board
job counts for actual queue activity, because placement models cannot predict
how many outputs the runtime engine accepted.

## Open work

1. Report consumed GPU row counts and CPU fallback counts directly in the
   pinned application's result structure.
2. Qualify multi-producer cache visibility, production read-only enforcement,
   mid-inference fault retirement, and repeated cold and warm starts before
   relying on unchecked GPU recognition timings.
3. Measure queue wait time separately from CPU verification when comparing
   alternate compute shaders.
