# Mimus application acceptance

**Recorded speech works on the board.** Port 3-1 ran Mimus `d68b38932` on SunstoneOS `2cea4abaa` with eight workers. CPU and NPU runs used the same 32 recordings. The checked GPU path used one 20.46 s clip. Live microphone input and Bluetooth delivery remain unverified.

**Source-built encoder.** [The toolkit](../../tools/npu/README.md) rebuilt
the current graph pack and layer table byte for byte from the two source
models and exported calibration. Replaying the 32 recordings through Mimus
with the host emulator matched the deployed board run below, including the
five differences from the CPU.

**Fresh calibration.** Nine training windows were separate from the 32
recordings. [Run 1798519744828082808-fbdf4e6c](../evidence/mimus.jsonl)
measured ranges on real speech rows, excluding the discarded tail of
each tile. It kept the 15 zero rows on each side of the temporal
convolution. Using the same OS and application, all 9,858 NPU jobs
completed. All feature and log-probability checksums, saturation counts
and formatted text matched the new emulator. Only clips 14, 23 and 30
differed from CPU text. The deployed pack remains unchanged.

| Calibration on 3-1 | Recognition for 260.504 s | Exact CPU text | Run |
| --- | ---: | ---: | --- |
| Deployed | 3,432.660 ms | 27/32 | 1798479020149146525-96c59035 |
| Fresh, including unused rows | 3,439.654 ms | 28/32 | 1798496320835958096-c8f24d54 |
| Fresh, valid rows only | 3,439.490 ms | 29/32 | 1798519744828082808-fbdf4e6c |

The small timing differences lack an NPU clock trace and cannot establish
a sustained performance change. CPU agreement measures reproducibility.
It does not establish recognition accuracy against a human transcript.

Host replay isolated the first differing decisions on clips 14 and 30
to frames 47 and 303. The CPU score margins were only 0.016 and 0.011.
Clip 23 switched between blank and a token at frame 191 when the NPU
prefix reached layer 13. Substituting an exact inverse square root in
the host normalization restored clip 23 alone. That experiment helps
locate the error. The device still uses a piecewise linear approximation.

**Attention scheduling.** The [pinned application](../../apps/mimus/source.json)
reuses keys, skips empty query blocks and starts attention when both
inputs are ready. The [schedule runs](../evidence/mimus.jsonl) used the same fresh
valid-row calibration and 260.504 s of audio on 3-1.

| Mimus | NPU jobs | Recognition | Time copying attention inputs | Run |
| --- | ---: | ---: | ---: | --- |
| Key reuse | 9,858 | 3,432.775 ms | 488.118 ms | 1798530097987848851-0c8b155c |
| Skip empty queries | 9,330 | 3,305.090 ms | 415.062 ms | 1798530773911908584-9e0f54a2 |
| Same application, [native layout](../npu-conformance.md#encoder-layout) | 9,330 | 3,115.847 ms | 414.563 ms | 1798534419265515898-03e5a4b0 |
| Shared projection input and direct head transfers | 9,330 | 3,026.096 ms | 414.733 ms | 1798540026056471103-558019f5 |
| Direct position scores and row factors | 9,330 | 2,798.171 ms | 422.618 ms | 1798542878515646254-1bca8609 |
| Overlap the last entry transfer with attention | 9,330 | 2,736.210 ms | 430.261 ms | 1798544290415947915-e66b2eaf |
| Keep the rounded maximum in SRAM | 9,330 | 2,705.925 ms | 429.043 ms | 1798546106909517492-55ca888d |
| Reuse tile buffers after the last reader | 9,330 | 2,689.963 ms | 421.626 ms | 1798555582739721534-93309b10 |
| [Keep all query kernels resident and remove unit-scale copies](../npu-conformance.md#matching-matrix-tiles-to-the-accumulator) | 9,330 | 2,601.253 ms | 420.517 ms | [1798560671093345419-693f6a5b](../evidence/npu.jsonl) |

The last change saved 88.710 ms across 32 recordings. Every recording
was faster with identical feature and probability checksums, saturation
counts and formatted text. Warm recognition took 0.009985× audio duration
in aggregate. Thirteen clips exceeded 0.01×, with a worst case of
0.01281×. Loading took 184.608 ms separately.

On a [second development batch](../evidence/npu.jsonl) (`1798547991285485277-5877fa52`),
32 different speakers supplied 284.655 s of uncut 6–16 s recordings.
The selection excluded the earlier speakers, calibration speaker and
600 replay utterances. Recognition took 2.820 s (0.00991×) after 185 ms
of loading. The slowest clip took 0.01145×. All 9,561 jobs preserved the
unoptimized emulator's probability checksums and saturation counts at
the same calibration. All formatted results matched host CPU inference.
The native device, host CPU and emulated SDK pack made 22 word errors
in 470 dev-clean words and 15 in 327 dev-other words. The SDK pack differed
on one capitalization. This checks new inputs to the port. Neither split
is independent of model development.

Key reuse freed 47,104 static bytes. Its 6.715 ms difference from the
original schedule is too small to establish a speedup. Skipping 528 jobs
saved 127.685 ms over key reuse alone. All 13 affected recordings ran
faster, accounting for 124.759 ms of that difference. All 32 probability
checksums, saturation counts and formatted results stayed identical.
The compiler then removed redundant transposes and folded pointwise
tiles, saving 189.243 ms at the same job count. Keeping the normalized
input in SRAM across all three attention projections and changing head
layout during transfers saved a further 89.751 ms. Reading position
scores and row factors in place saved another 227.925 ms. Each compiler
change made all 32 recordings faster with identical checksums, saturation
counts and formatted text.

Mimus `b650ab601` can run the first query against the first key while
the CPU collects the last entry tile. All 22 multi-tile clips ran faster
and saved 62.040 ms together. The ten single-tile clips took 0.079 ms
more in total. Sharing the rounded maximum then saved 30.285 ms across
all 32 clips. Mimus `d1055cfb0` then shared storage between tensors
with disjoint lifetimes. At 512 frames the encoder workspace fell from
1,637,376 to 1,104,256 bytes. The 15.962 ms difference is a single
comparison. All outputs and saturation counts agreed. Recognition took
0.01033× audio duration excluding model load and preparation. Copy time
overlaps device execution.
The fresh and deployed packs both made 62 word errors on 551 development
words, despite their different levels of agreement with CPU text.

**Why the reciprocal changed.** The initial fresh pack
(`1798494708382829829-a4e3c4b1`) missed 29 probability checksums.
On clip 28, `1798495291618616061-5f03b4b2` isolated the first mismatch
to job 12. [One attention job](../evidence/npu.jsonl)
(`1798495445109528111-19bdb748`) reproduced it. Only 24 context codes
in one row differed. For the row sum 819 in Q8, 2²³/819 is 10242.50061.
The [new shader](../../tools/npu/division.c) compares the midpoint times
the denominator with the numerator. All 16 revised graphs matched the SDK
and emulator on live tiles (376,832 bytes). They use the same number of
pack pages and temporaries as before.

[Run 1798479020149146525-96c59035](../evidence/mimus.jsonl) changed only the
graph pack from run `1798352996039277303-e6fbba92`. Sharing 16 identical
attention graphs reduced storage by 704 KiB, from 16,490,496 to 15,769,600
bytes. All 145 slot identities remained distinct. All 32 NPU records matched
the baseline on both checksums, text, formatting and saturation counts
across 9,858 jobs. The old decoder counted the idle line as an extra report.
The same five clips still differ from the CPU. These graphs came from
the reference compiler. The comparison establishes storage savings only.

## Recorded speech on the board

Real-time factor (RTF) is the ratio of recognition time to audio duration. Lower values are faster, and the accepted warm target is at most 0.05×.

| Path | Demonstrated scope | Evidence |
| --- | --- | --- |
| CPU, boot core only | The 3.59 s recording (90 frames) matches the reference and returns normally. Waveform Audio File Format (WAV) parsing through final formatting takes 135.715 ms (0.03780× audio duration), including 135.673 ms of recognition compute. Model loading and packing take 92.095 ms separately. | `1793516356151336408-cac6790a` in [mimus.jsonl](../evidence/mimus.jsonl) |
| CPU, eight workers | The 20.46 s recording (512 frames) matches the CPU reference checksums and formatted text. WAV parsing through final formatting takes 537.503 ms (0.02627×), including 537.444 ms of compute. Model load took 184.639 ms separately. | `1797902255518035161-46867fda` in [mimus.jsonl](../evidence/mimus.jsonl) |
| CPU, 32 warm recordings | Model load took 184.652 ms. All 32 transcripts and checksums matched. Recognition took 6,459.203 ms (0.024795×), with a worst clip of 0.029169×. | [CPU qualification](mimus-cpu.md) · [Record](../evidence/mimus.jsonl) `1798352849303623999-99101e0b` |
| NPU, 32 warm recordings | Model load took 184.626 ms. Recognition took 3,433.517 ms (0.013180×), with a worst clip of 0.017905×. All 32 matched the earlier NPU run. Only 27 transcripts matched the CPU. | [Record](../evidence/mimus.jsonl) `1798352996039277303-e6fbba92` |
| CPU, paced replay | Six fresh sessions replay the 3.59 s clip with exact segmented output and normal return. Compute ranges from 92.585 to 92.719 ms. | `mimus-acceptance-summary` in [mimus.jsonl](../evidence/mimus.jsonl) |
| NPU subsampling and encoder, CPU front end and decoding | The same 512-frame clip takes 249.164 ms from WAV parsing through formatting (0.01218×), including 249.102 ms of compute. The 145-graph pack completes 772 jobs. Formatted text and feature checksum match the CPU reference, and the log-probability checksum matches the NPU simulator chain. Model load and graph preparation took 184.593 ms and 43.684 ms respectively, outside the recognition interval. | `1797917407238779442-fcf738b1` in [mimus.jsonl](../evidence/mimus.jsonl) |
| NPU, 1,024 frames | After a 90-frame warmup, 40.92 s of audio took 737.111 ms from WAV parsing through formatting (0.01801×). One model load took 184.553 ms separately. The clip repeats the 512-frame recording twice. Text, punctuation, capitalization, and both checksums matched. | [Record](../evidence/mimus.jsonl) `1797922275709117299-090b2107` |
| GPU linear layers | Recognition took 2,666.900 ms (0.13035×) for 512 frames with CPU verification. Model load took 184.648 ms. All 336 jobs completed with 109,552 verified rows and no fallback. Text and both checksums matched CPU recognition. | [Record](../evidence/mimus.jsonl) `1798352936805835046-66ababbf` |

The [0.05× performance goal](../goal.md#run-mimus) covers warm recognition from audio parsing through formatted text. Both CPU and NPU met 0.05× on every clip in the 260.504 s batch. Batch totals exclude model loading and graph preparation, paced replay reports compute only, and none of these runs measures live end-of-speech latency.

### Reusing attention queries

Mimus `c6337f812` kept two attention query blocks resident in their NPU graph slots across key tiles. All 32 clips reproduced the previous NPU checksums, saturation counts, and formatted outputs. CPU step-copy time fell from 525.842 to 468.591 ms. Because CPU copies overlap device execution, time spent waiting for NPU jobs rose by 61.553 ms, and total batch time fell from 3,428.204 to 3,417.007 ms (0.33%) in one comparison. The [evidence record](../evidence/mimus.jsonl) retains the failed CPU-parity verdict because five transcripts still differ from CPU recognition.

### Transcript differences

Mimus `84f1301cf` completed 9,858 NPU jobs across the 32 recordings, and clips 10, 14, 23, 25, and 30 differed from CPU recognition. Clip 30 also differed in punctuation and capitalization. Running the offline software development kit (SDK) simulator over the frozen subsampler and all 16 encoder layers, followed by the host decoder and formatter with a final flush, reproduced the board output on all five clips. Frame counts, feature and log-probability checksums, raw text, punctuation marks, capitalization, formatted text, and saturation counts matched the board, which locates all five differences inside the quantized inference path. That replay covered those five clips only. [Checksums and conditions](../evidence/mimus.jsonl) `1797953611418798776-2e61db15` remain separate from the CPU comparisons.

The CPU encoder preserved all five transcripts with either rounded CPU input or the simulated NPU subsampler's output. Both inputs changed all five log-probability checksums. For clip 14, the simulated encoder also produced the NPU transcript from rounded CPU input.

The host replay ran the simulated subsampler and added one simulated encoder layer at a time. The CPU ran the remaining layers and decoded the result. The first change in each clip reproduced the NPU wording and formatting.

| Clip | First layer to change the transcript (1–16) | CPU wording | NPU wording |
| --- | ---: | --- | --- |
| 10 | 16 | retnin | retin |
| 14 | 16 | fross's | fros's |
| 23 | 13 | lechka | lelechka |
| 25 | 4 | rending | rerending |
| 30 | 15 | matterof | mattero fact |

At each boundary, the CPU ran the same layer on the same input. Rounding its output to the NPU's fixed-point step preserved the CPU transcript in all five cases. Substituting the original CPU reference tensor at that boundary restored each CPU log-probability checksum. Earlier layers may contribute to the change. The individual operations responsible remain unknown.

Against the 551 reference words in the development manifest (lowercased and split on whitespace without formatting), CPU output had 64 word errors and NPU output had 62. Two fewer errors on this set neither establish a general accuracy advantage nor satisfy exact CPU parity.

### Checked GPU path

Because the GPU path recomputes every device sum on the CPU to check numerical parity before returning results to the engine, verification and queue wait dominate its runtime. On the same 512-frame input with eight workers, Mimus `9f2c6df58` (vectorized Arm NEON verification) spent 656.125 ms checking GPU sums and 1,529.296 ms waiting on the queue, finishing recognition in 2,662.676 ms (0.13014×). All 109,552 rows from 336 jobs passed verification with zero fallback rows, and text and both checksums matched the CPU reference. CPU-only recognition remains faster. See [scalar timing control](../evidence/mimus.jsonl) `1797953158711389553-1f283838` and [NEON verification](../evidence/mimus.jsonl) `1797953739886818932-393459e1`.

The current build reports fallback rows separately. It spent 660.227 ms checking sums and 1,531.358 ms waiting on the GPU queue.

### Repeated input

Host and simulator NPU checks span 90, 300, 512, and 1,024 encoder frames. On 12 held-out utterances used for host comparison, CPU and NPU each produce eight word errors in 142 reference words. On port 3-1, the NPU path alternated 90- and 512-frame inputs for 210 transcriptions across eight CPU workers after one 184.613 ms model load. The first pair took 42.006 ms and 249.046 ms. All 104 repeat pairs matched their references across 30.218 s with 3,860 injected worker delays, though only the first pair recorded per-clip timings. See [record](../evidence/mimus.jsonl) `1797920291857289479-556b2ffc` and [NPU status](npu.md) for per-stage results and graph accuracy scope.

### Keyboard wake

On 3-1 the instrumented [Mimus port](../mimus.md) ran without a recording
and reached Bluetooth readiness. An empty “type held text” request woke the
keyboard reader with `SS_BLE_WAKE_LOCAL` in 6 µs in one observation. The
pairing window stayed closed. No host was paired and no text was sent.
[Board record](../evidence/mimus.jsonl) `1798354220782891173-c6986a6d`.

## Open work

1. Evaluate quantized model changes against both CPU and NPU references. Keep the current CPU parity requirement and report word error rates on held-out recordings separately.
2. Extend physical NPU coverage to additional recording lengths and repeated utterances under concurrent CPU, radio, and sensor workloads, with thermal and fault-recovery records for sustained operation.
3. Qualify live Inter-IC Sound (I2S) microphone and Bluetooth headset input through formatted output. Exercise sustained capture, remote-to-local inference fallback, and Bluetooth LE keyboard delivery, including speech arriving while local recognition is busy. Measure live end-of-speech latency separately.

## Evidence

See the [board results](../evidence/mimus.jsonl). The acceptance summary reports 92.670 ms as the upper median of six paced replay runs.
