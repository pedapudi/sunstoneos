# Mimus application acceptance

**Status: implemented.** The [external application](../mimus.md) selects CPU
recognition by default and can build with either NPU or GPU assistance.
Port 3-1 ran the [pinned application](../../apps/mimus/source.json) and
engine on the same 512-frame recording with eight workers in CPU, NPU
and checked GPU configurations. The [companion builds](../mimus.md#companion-application-measurements)
extend coverage to a warm batch and a vectorized GPU verifier. The OS
application pin remains unchanged.

## Recorded speech on the board

| Path | Demonstrated scope | Evidence |
| --- | --- | --- |
| CPU, boot core only | The 3.59 s recording (90 frames) matches the reference and returns normally. WAV parsing through final formatting takes 135.715 ms (0.03780× audio duration), including 135.673 ms of recognition compute. Model loading and packing take 92.095 ms separately. | `1793516356151336408-cac6790a` in [mimus.jsonl](../evidence/mimus.jsonl) |
| CPU, eight workers | The 20.46 s recording (512 frames) matches the CPU reference checksums and formatted text. WAV parsing through final formatting takes 537.503 ms (0.02627×), including 537.444 ms of compute. Model load took 184.639 ms separately. | `1797902255518035161-46867fda` in [mimus.jsonl](../evidence/mimus.jsonl) |
| CPU, 32 warm recordings | One model load took 184.694 ms. All 32 recordings matched. WAV parsing through formatting took 6,456.270 ms (0.024784×), with a worst clip of 0.029134×. | [CPU qualification](mimus-cpu.md) · [Record](../evidence/mimus.jsonl) `1797953518701985775-39156f2d` |
| NPU, 32 warm recordings | One model load took 184.638 ms. Recognition took 3,417.007 ms (0.013117×), with a worst clip of 0.017829×. All feature checksums and 27 transcripts matched CPU recognition. | [Record](../evidence/mimus.jsonl) `1797957574363338335-91fe3ed6` |
| CPU, paced replay | Six fresh sessions replay the 3.59 s clip with exact segmented output and normal return. Compute ranges from 92.585 to 92.719 ms. | `mimus-acceptance-summary` in [mimus.jsonl](../evidence/mimus.jsonl) |
| NPU subsampling and encoder, CPU front end and decoding | The same 512-frame clip takes 249.164 ms from WAV parsing through formatting (0.01218×), including 249.102 ms of compute. The 145-graph pack completes 772 jobs. Formatted text and feature checksum match the CPU reference, and the log-probability checksum matches the NPU simulator chain. Model load and graph preparation took 184.593 ms and 43.684 ms respectively, outside the recognition interval. | `1797917407238779442-fcf738b1` in [mimus.jsonl](../evidence/mimus.jsonl) |
| NPU, 1,024 frames | After a 90-frame warmup, 40.92 s of audio took 737.111 ms from WAV parsing through formatting (0.01801×). One model load took 184.553 ms separately. The clip repeats the 512-frame recording twice. Text, punctuation, capitalization and both checksums matched. | [Record](../evidence/mimus.jsonl) `1797922275709117299-090b2107` |
| GPU linear layers | The same 512-frame recording took 4,834.654 ms (0.23630×) with 336 GPU jobs and scalar CPU verification. Model load took 184.670 ms separately. Text and both checksums match CPU recognition. | `1797902839046937469-d62f16fa` in [mimus.jsonl](../evidence/mimus.jsonl) |

The [0.05× performance goal](../goal.md) covers warm recognition. Both CPU
and NPU met it on each clip in the 260.504 s batch. The NPU missed the
0.01× stretch target. The batch excludes model and graph preparation.
Paced replay reports compute only. None of these measurements includes
live end-of-speech latency.

### Reusing attention queries

Mimus `c6337f812` kept two query blocks in their graph slots across key
tiles. All 32 clips matched the prior NPU checksums, saturation counts and
formatted outputs. Step copies fell from 525.842 to 468.591 ms. Copying
overlaps device work, and time waiting for jobs rose by 61.553 ms. The
whole batch fell from 3,428.204 to 3,417.007 ms (0.33%) in one comparison.
The [record](../evidence/mimus.jsonl) retains the failed CPU parity verdict.

### Transcript differences

Mimus `84f1301cf` completed 9,858 NPU jobs. IDs 10, 14, 23, 25 and 30
differed from CPU recognition. ID 30 also differed in punctuation and
capitalization. The offline SDK reproduced the board output on all five.
It ran the frozen subsampler and all 16 encoder layers, then used the
host decoder with automatic formatting and a final flush. Frame counts,
feature and log-probability checksums, raw text, marks, capitalization,
formatted text and reported saturation counts matched the board. This
locates the five differences in the quantized inference path. The replay
covered these five recordings only. [Checksums and conditions](../evidence/mimus.jsonl)
`1797953611418798776-2e61db15` remain separate from the CPU comparisons.

Rounding the CPU encoder input to the accelerator's fixed-point format
changed all five log-probability checksums but preserved all five CPU
transcripts. For ID 14 the same rounded input passed to the simulated
quantized encoder produced the NPU transcript. The encoder computation
accounts for the change on that clip. The first differing layer and the
effect of subsampling on the other four clips remain open. The local
replays are under `ss9-qualification/npu-parity/` in `entry-rounding/`
and `hybrid-14/`.

Against the same 551 words in the development manifest, CPU output had
64 word errors and NPU output had 62. The comparison lowercases and splits
the unformatted words on whitespace. Two fewer errors on these recordings
do not establish a general accuracy advantage or satisfy exact parity.

### Checked GPU path

With the same 512-frame input and eight workers, Mimus `9f2c6df58`
spent 656.125 ms verifying GPU sums and 1,529.296 ms waiting for the
queue. Recognition took 2,662.676 ms (0.13014×). All 109,552 rows
from 336 jobs passed verification, with zero fallback rows. Text and both
checksums matched. The CPU-only path remains faster.
[Scalar timing control](../evidence/mimus.jsonl) `1797953158711389553-1f283838`
and [NEON verification](../evidence/mimus.jsonl) `1797953739886818932-393459e1`.

### Repeated input

NPU host/simulator checks span 90, 300, 512 and 1024 encoder frames. On the
12 held-out utterances used for the host comparison, CPU and NPU each
produce eight word errors in 142 reference words. On port 3-1 the NPU path alternated 90- and
512-frame inputs for 210 transcriptions across eight CPU workers. The first
pair took 42.006 and 249.046 ms after one 184.613 ms model load. All 104
repeat pairs agreed with their references over 30.218 s with 3,860 injected
worker delays. Only the first pair has per-clip timings.
[Record](../evidence/mimus.jsonl) `1797920291857289479-556b2ffc`. See [NPU status](npu.md) for its per-stage
results and graph accuracy scope.

## Open work

1. Evaluate changes to the quantized model against both references.
   Keep the current CPU parity requirement and report word errors on
   held-out recordings separately. The application pin is unchanged.
2. Extend physical NPU coverage to other recording lengths and repeated
   utterances under concurrent CPU, radio and sensor workloads. Capture
   thermal and fault recovery for sustained use.
3. Qualify live I2S microphone and Bluetooth headset input through
   formatted output. Exercise sustained capture, host-to-local inference
   fallback and keyboard delivery, including speech that arrives while local
   recognition is busy. Measure end-of-speech latency separately.

## Evidence

[Board records](../evidence/mimus.jsonl) include the conditions of each run. The acceptance summary reports
92.670 ms as the upper median of six pacing runs.
