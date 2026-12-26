# Mimus application acceptance

**Status** — Implemented and board-measured for recorded speech. The [external Mimus application](../mimus.md) defaults to central processing unit (CPU) recognition and optionally builds with neural processing unit (NPU) or graphics processing unit (GPU) assistance. On port 3-1, the [pinned application](../../apps/mimus/source.json) and engine transcribed the same 512-frame recording across eight CPU workers in CPU-only, NPU-assisted, and checked GPU configurations. [Companion builds](../mimus.md#companion-application-measurements) extend physical coverage to a warm 32-clip batch and a vectorized GPU verifier while keeping the OS application pin unchanged.

## Recorded speech on the board

Real-time factor (RTF) is the ratio of recognition time to audio duration. Lower values are faster, and the accepted warm target is at most 0.05×.

| Path | Demonstrated scope | Evidence |
| --- | --- | --- |
| CPU, boot core only | The 3.59 s recording (90 frames) matches the reference and returns normally. Waveform Audio File Format (WAV) parsing through final formatting takes 135.715 ms (0.03780× audio duration), including 135.673 ms of recognition compute. Model loading and packing take 92.095 ms separately. | `1793516356151336408-cac6790a` in [mimus.jsonl](../evidence/mimus.jsonl) |
| CPU, eight workers | The 20.46 s recording (512 frames) matches the CPU reference checksums and formatted text. WAV parsing through final formatting takes 537.503 ms (0.02627×), including 537.444 ms of compute. Model load took 184.639 ms separately. | `1797902255518035161-46867fda` in [mimus.jsonl](../evidence/mimus.jsonl) |
| CPU, 32 warm recordings | One model load took 184.694 ms. All 32 recordings matched. WAV parsing through formatting took 6,456.270 ms (0.024784×), with a worst clip of 0.029134×. | [CPU qualification](mimus-cpu.md) · [Record](../evidence/mimus.jsonl) `1797953518701985775-39156f2d` |
| NPU, 32 warm recordings | One model load took 184.638 ms. Recognition took 3,417.007 ms (0.013117×), with a worst clip of 0.017829×. All feature checksums and 27 transcripts matched CPU recognition. | [Record](../evidence/mimus.jsonl) `1797957574363338335-91fe3ed6` |
| CPU, paced replay | Six fresh sessions replay the 3.59 s clip with exact segmented output and normal return. Compute ranges from 92.585 to 92.719 ms. | `mimus-acceptance-summary` in [mimus.jsonl](../evidence/mimus.jsonl) |
| NPU subsampling and encoder, CPU front end and decoding | The same 512-frame clip takes 249.164 ms from WAV parsing through formatting (0.01218×), including 249.102 ms of compute. The 145-graph pack completes 772 jobs. Formatted text and feature checksum match the CPU reference, and the log-probability checksum matches the NPU simulator chain. Model load and graph preparation took 184.593 ms and 43.684 ms respectively, outside the recognition interval. | `1797917407238779442-fcf738b1` in [mimus.jsonl](../evidence/mimus.jsonl) |
| NPU, 1,024 frames | After a 90-frame warmup, 40.92 s of audio took 737.111 ms from WAV parsing through formatting (0.01801×). One model load took 184.553 ms separately. The clip repeats the 512-frame recording twice. Text, punctuation, capitalization, and both checksums matched. | [Record](../evidence/mimus.jsonl) `1797922275709117299-090b2107` |
| GPU linear layers | The same 512-frame recording took 4,834.654 ms (0.23630×) with 336 GPU jobs and scalar CPU verification. Model load took 184.670 ms separately. Text and both checksums match CPU recognition. | `1797902839046937469-d62f16fa` in [mimus.jsonl](../evidence/mimus.jsonl) |

The [0.05× performance goal](../goal.md) covers warm recognition from audio parsing through formatted text. Both CPU and NPU met 0.05× on every clip in the 260.504 s batch, while the NPU stayed above the 0.01× stretch target. Batch totals exclude model loading and graph preparation, paced replay reports compute only, and none of these runs measures live end-of-speech latency.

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

On 3-1 the [command reuse run](../evidence/mimus.jsonl) `1798320770314645159-595cc68f` completed 336 GPU jobs on the same recording. The text and checksums matched. The pinned application omits the fallback count, so this run cannot establish how many rows the GPU supplied.

### Repeated input

Host and simulator NPU checks span 90, 300, 512, and 1,024 encoder frames. On 12 held-out utterances used for host comparison, CPU and NPU each produce eight word errors in 142 reference words. On port 3-1, the NPU path alternated 90- and 512-frame inputs for 210 transcriptions across eight CPU workers after one 184.613 ms model load. The first pair took 42.006 ms and 249.046 ms. All 104 repeat pairs matched their references across 30.218 s with 3,860 injected worker delays, though only the first pair recorded per-clip timings. See [record](../evidence/mimus.jsonl) `1797920291857289479-556b2ffc` and [NPU status](npu.md) for per-stage results and graph accuracy scope.

## Open work

1. Evaluate quantized model changes against both CPU and NPU references. Keep the current CPU parity requirement and report word error rates on held-out recordings separately. The OS application pin remains unchanged.
2. Extend physical NPU coverage to additional recording lengths and repeated utterances under concurrent CPU, radio, and sensor workloads, with thermal and fault-recovery records for sustained operation.
3. Qualify live Inter-IC Sound (I2S) microphone and Bluetooth headset input through formatted output. Exercise sustained capture, remote-to-local inference fallback, and Bluetooth LE keyboard delivery, including speech arriving while local recognition is busy. Measure live end-of-speech latency separately.

## Evidence

See the [board results](../evidence/mimus.jsonl). The acceptance summary reports 92.670 ms as the upper median of six paced replay runs.
