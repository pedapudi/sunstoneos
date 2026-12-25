# Exact integer sums from the NPU for Mimus linear layers

**Status.** Completed host feasibility study (pinned compiler, Vivante SDK
simulator, native NBG decoder and assembler, retired session host model, and
Unicorn instruction emulation), with full findings in
[npu-mimus-linear.md](../npu-mimus-linear.md) and
[npu-exact-sum.jsonl](../evidence/npu-exact-sum.jsonl). No board ran the exact
digit layer because it failed its cost comparison against the Cortex-A76 CPU
kernel. The study tools live in the
[Mimus repository](https://github.com/pedapudi/mimus/tree/port/sunstoneos-split/sunstoneos).

Three conclusions governed the project's choice.

- **No 32-bit integer (`INT32`) output encoding was found.** None of the eight
  3-bit output type codes returns 32-bit sums in the SDK simulator (a fourth
  type bit, if any exists, was not located, so codes 8–15 remain untested).
- **The 4-digit exact decomposition is bit-identical but too slow.** Every
  simulator partial sum matches `MimusGemmS16FC` exactly on the query
  projection, the first feed-forward linear layer, and the range fixture, but
  costs 13.4 times the Cortex-A76 NEON kernel's CPU cycles on the modeled
  session runtime (and 2.8 times the kernel's wall time even after projected
  runtime reductions).
- **The quantized `INT16` variant passes accuracy criteria and is used.** It
  meets the 32-bit floating-point (`float32`) Word Error Rate (WER) threshold
  on `dev-other`, `dev-clean`, and device replay in simulation, and is the
  variant deployed on hardware ([NPU status](../status/npu.md)).

## Requirements for a bit-exact linear layer

A Mimus linear layer multiplies signed 16-bit (`int16`) activation codes `x`
(`|x| <= 32,767`, one `float32` scale `s` per row) by signed 8-bit (`int8`)
weight codes `w` (one 16-bit floating-point scale `ws[n]` per output channel).
It computes the exact integer dot product `S[n] = sum_k x[k] * w[k, n]` over
reduction length `K`, then evaluates `(float(S[n]) * ws[n]) * s + bias[n]` in
`float32` ([npu-mimus-linear.md](../npu-mimus-linear.md)). Matching this on
the Neural Processing Unit (NPU) requires returning `S` exactly so the CPU can
apply the per-row readout unchanged.

- **Accumulator range.** Because `|S| <= 32,767 * 127 * K = 4,161,409 * K`, a
  signed 32-bit integer holds the sum only for `K <= 516`. Among the benchmark
  model's 92 `int8` layers, 74 have `K = 9` or `K = 176`, while 18 have
  `K = 704`, `1,584`, or `3,520` and accumulate in 64 bits when `|S| >= 2^31`.
- **Per-row scale.** A compiled Network Binary Graph (NBG) fixes one static
  input scale, whereas Mimus assigns a separate scale `s` per row. Passing
  integer codes at unit scale and applying `s` during CPU readout avoids that
  mismatch.

## Three-step evaluation method

Each step ran only when the previous step failed to produce an acceptable
design.

1. **Probe for an `INT32` output encoding.** The SDK refuses `INT32` outputs
   for the query projection and second feed-forward linear layer (verification
   status `-3`). Diffing 192-byte neural descriptors compiled with `UINT8`,
   `INT8`, and `INT16` outputs located the output data-type, post-multiplier,
   and post-shift fields. Patching every unused 3-bit code into a copy of the
   `INT16` graph with repaired checksums and running it in the host simulator
   yielded no exact 32-bit sum. Patched graphs are simulator-only probes and
   never enter board catalogues.
2. **Exact base-16 partial sums in `INT16` at unit scale.** With unit output
   scale and zero bias, an `INT16` output is exact whenever every partial sum
   stays within `[-32,767, +32,767]`.
   - **Balanced base-16 digits.** The CPU splits each activation code into
     `x = d0 + 16*d1 + 256*d2 + 4096*d3`, with `d0`, `d1`, `d2` in `[-8, 7]`
     and remainder `d3` in `[-8, 8]` (reaching `+8` at `x = 32,767`).
   - **Chunked reductions.** Splitting `K` into `C` chunks of `L <= 32` terms
     bounds each partial `P[j, c, n] = sum_{k in chunk c} d_j[k] * w[k, n]` by
     `L * 8 * max|w|`. The builder rejects any weight equal to `-128` or any
     chunk whose bound exceeds `32,767`.
   - **Graph layout and recombination.** Each chunk compiles as one `INT8`
     input of shape `[4R, L]` (four digit rows per activation row `r`), one
     fully connected layer with unit scales, zero points 0, and no bias, and
     one `INT16` output of shape `[4R, N]`. The CPU recombines
     `S[n] = sum_j 16^j * sum_c P[j, c, n]` in `int32` NEON lanes (for
     `K = 176`, peak intermediate magnitude is
     `6 * 30,480 * (1 + 16 + 256 + 4,096) = 799,002,720 < 2^31`) and applies
     each row's `float32` scale and bias.
   - **Query projection sizing.** For `K = N = 176`, six chunks of 29 or 30
     terms produce six inputs, six outputs, and 24 partials per output channel
     (maximum partial `30 * 8 * 127 = 30,480`), fitting within an 8-input and
     8-output layout while performing 4× the multiply-accumulates of a single
     `INT16` layer. Layers with `K >= 704` exceed eight chunks.
3. **Quantized `INT16` variant.** Extending Mimus `train/static_scales.py`
   with integer-rounded per-channel bias and calibrated `INT16` output
   rounding, `train/compare_wer.py` (10,000 bootstrap resamples) confirmed that
   the 95% confidence interval of relative WER change against `float32`
   contains 0 with point estimate at most +1% relative on the held-out
   development sets.

## Cost model and figures

One job evaluates `R = 8` activation rows (one live-stream chunk of eight
encoder frames) on the query projection (`K = N = 176`), compared against the
packed NEON `MimusGemmS16FC` kernel on a Cortex-A76 core (costed as Unicorn
instruction count divided by two, while NPU cycles use the compiler's
`CycleCount` model at 492 MHz). Evidence lives in
[npu-exact-sum.jsonl](../evidence/npu-exact-sum.jsonl).

| Quantity (query projection, 8 rows) | `INT16` layer | 4-digit exact layer | Record |
| --- | --- | --- | --- |
| Readout floats differing from `MimusGemmS16FC` | 1,407 of 1,408 | 0 of 1,408 (0 of 5,632 on first FFN) | `npu-exact-sum-digit-layer` |
| NN multiply-accumulates | 247,808 | 991,232 | same |
| CPU bytes copied in / out | 2,816 / 2,816 | 5,632 / 67,584 | same |
| Cache lines maintained | 192 | 2,688 | same |
| Bytes hashed with SHA-256 (retired session runtime) | 37,064 | 54,120 | same |
| Total CPU cycles (client + worker, retired runtime) | 1,619,380 | 2,231,903 | `npu-exact-sum-cost-comparison` |
| Cortex-A76 NEON kernel baseline | 166,177 cycles (83.0 µs) | 166,177 cycles (83.0 µs) | same |

Even after projecting zero-copy tensor access, range cache maintenance, and
elimination of per-job hashing, the 4-digit layer still required 105,571 CPU
cycles and 230 µs wall time (0.64× cycles but 2.8× wall time of the A76 CPU
kernel), missing the latency criterion.

## Alternatives rejected and limits

- **Shader accumulation.** The SDK supplies no 32-bit or 64-bit shader kernel
  for this layer, and the A733 NPU has a single shader core.
- **High-part plus residual two-pass split.** Blocked by per-channel bias and
  immutable coefficient buffers.
- **FP16 outputs.** An 11-bit significand cannot preserve 32-bit exact integer
  sums.
- **Current direction.** Because the `INT16` quantized encoder graphs meet
  recognition accuracy targets and execute in 249.164 ms total on hardware
  ([NPU status](../status/npu.md), [mimus.md](../mimus.md)), the 4-digit exact
  decomposition remains an archived study with no planned board deployment.
