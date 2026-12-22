# Mimus application acceptance

**Status: implemented.** The [external application](../mimus.md) selects CPU
recognition by default and can build with either NPU or GPU assistance.
Port 3-1 ran the [pinned application](../../apps/mimus/source.json) and
engine on the same 512-frame recording with eight workers in CPU, NPU
and checked GPU configurations. The 32-recording corpus and paced replay cover earlier revisions.

## Recorded speech on the board

| Path | Demonstrated scope | Evidence |
| --- | --- | --- |
| CPU, boot core only | The 3.59 s recording (90 frames) matches the reference and returns normally. WAV parsing through final formatting takes 135.715 ms (0.03780× audio duration), including 135.673 ms of recognition compute. Model loading and packing take 92.095 ms separately. | `1793516356151336408-cac6790a` in [mimus.jsonl](../evidence/mimus.jsonl) |
| CPU, eight workers | The 20.46 s recording (512 frames) matches the CPU reference checksums and formatted text. WAV parsing through final formatting takes 537.503 ms (0.02627×), including 537.444 ms of compute. Model load took 184.639 ms separately. | `1797902255518035161-46867fda` in [mimus.jsonl](../evidence/mimus.jsonl) |
| CPU, development corpus | All 32 recordings match their references. Aggregate compute is 0.027510× audio duration and the largest clip-level factor is 0.032972×. | [CPU qualification](mimus-cpu.md) |
| CPU, paced replay | Six fresh sessions replay the 3.59 s clip with exact segmented output and normal return. Compute ranges from 92.585 to 92.719 ms. | `mimus-acceptance-summary` in [mimus.jsonl](../evidence/mimus.jsonl) |
| NPU subsampling and encoder, CPU front end and decoding | The same 512-frame clip takes 249.164 ms from WAV parsing through formatting (0.01218×), including 249.102 ms of compute. The 145-graph pack completes 772 jobs. Formatted text and feature checksum match the CPU reference, and the log-probability checksum matches the NPU simulator chain. Model load and graph preparation took 184.593 ms and 43.684 ms respectively, outside the recognition interval. | `1797917407238779442-fcf738b1` in [mimus.jsonl](../evidence/mimus.jsonl) |
| NPU, 1,024 frames | After a 90-frame warmup, 40.92 s of audio took 737.111 ms from WAV parsing through formatting (0.01801×). One model load took 184.553 ms separately. The clip repeats the 512-frame recording twice. Text, punctuation, capitalization and both checksums matched. | [Record](../evidence/mimus.jsonl) `1797922275709117299-090b2107` |
| GPU linear layers | The same 512-frame recording took 4,834.654 ms (0.23630×) with 336 GPU jobs and scalar CPU verification. Model load took 184.670 ms separately. Text and both checksums match CPU recognition. | `1797902839046937469-d62f16fa` in [mimus.jsonl](../evidence/mimus.jsonl) |

The [0.05× performance goal](../goal.md)
covers complete warm recognition. The CPU and NPU single-clip WAV-to-format timings above
fall within it, and the NPU timing is above the 0.01× stretch target. The
checked GPU path missed the goal. Its timing includes CPU verification
and any fallback work. The 32-recording figures cover compute. The paced
replay range measures compute during segmented recognition. Model loading
and live end-of-speech latency have separate timing boundaries. The bench's wall time also includes board
preparation, upload and return.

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

1. Measure the full warm corpus with the current pins. Compare
   output parity and `TIMING total_us` per clip, with model loading and
   accelerator preparation reported separately.
2. Extend physical NPU coverage to other recording lengths and repeated
   utterances under concurrent CPU, radio and sensor workloads. Capture
   thermal and fault recovery for sustained use.
3. Qualify live I2S microphone and Bluetooth headset input through
   formatted output. Exercise sustained capture, host-to-local inference
   fallback and keyboard delivery, including speech that arrives while local
   recognition is busy. Measure end-of-speech latency separately.

## Evidence

The table indexes retained board results. The acceptance summary reports
92.670 ms as the upper median of six pacing runs.

<!-- evidence-table:begin -->
18 records in `docs/evidence/mimus.jsonl`; run `tools/evidence.py sync` to regenerate this table.

| Entry or record | Date | Port | Image | Outcome | Verdict | Measurements |
| --- | --- | --- | --- | --- | --- | --- |
| `mimus-acceptance-summary` |  |  | `` | returned | passed | recorded_samples 57440 samples, frames 90 frames, recorded_compute 135.673 ms, compute_limit 179.5 ms, paced_sessions 6 sessions, paced_compute_median 92.67 ms |
| `1793516356151336408-cac6790a` | 2026-11-01 | 3-1 | `3f94df4af6e2` | returned | passed | run_total 69.532 s, compute 135673 µs, total 135715 µs, load_and_pack 92095 µs, frames 90 frames |
| `1793560017211439012-ff8c6091` | 2026-11-01 | 3-1 | `d789333c6090` | returned | passed | run_total 71.663 s, compute 92585 µs, pacing_lateness_max 415 µs, thermal_slot_lateness_max 891 µs |
| `1793560102532814944-02caa432` | 2026-11-01 | 3-1 | `d789333c6090` | returned | passed | run_total 71.563 s, compute 92670 µs, pacing_lateness_max 932 µs, thermal_slot_lateness_max 887 µs |
| `1793560276720214904-91d5e0c3` | 2026-11-01 | 3-1 | `d789333c6090` | returned | passed | run_total 73.642 s, compute 92703 µs, pacing_lateness_max 388 µs, thermal_slot_lateness_max 889 µs |
| `1793560482537824782-7589f457` | 2026-11-01 | 3-1 | `d789333c6090` | returned | passed | run_total 71.887 s, compute 92607 µs, pacing_lateness_max 415 µs, thermal_slot_lateness_max 903 µs |
| `1793560555177262469-0e251bd4` | 2026-11-01 | 3-1 | `d789333c6090` | returned | passed | run_total 71.501 s, compute 92719 µs, pacing_lateness_max 910 µs, thermal_slot_lateness_max 885 µs |
| `1793560636888545789-06c0bafb` | 2026-11-01 | 3-1 | `d789333c6090` | returned | passed | run_total 71.773 s, compute 92610 µs, pacing_lateness_max 901 µs, thermal_slot_lateness_max 901 µs |
| `1794107014170351336-e7854a09` | 2026-11-08 | 3-1 | `6d666ea47bfd` | returned | passed | run_total 78.613 s, frames 512 frames, compute_time 599368 µs, load_time 93800 µs, front_end_time 9257 µs, subsampling_time 161016 µs, attention_time 240826 µs, convolution_module_time 74647 µs, feed_forward_time 96971 µs, layer_norm_time 3205 µs, residual_time 13797 µs, head_time 9368 µs, punctuation_time 1476 µs, arena_peak 4.05778e+06 bytes |
| `1796900382122344860-b31aa1b4` | 2026-12-10 | 3-3 | `ecabefbb633d` | returned | passed | run_total 49.231 s, a76_us_per_frame 6.72, a55_us_per_frame 29.4, integer_split_a55_range 4831 µs, integer_split_a76_range 3588 µs, log_mel_split_longest 4095 µs, log_mel_split_shortest 4059 µs, front_end_frames 4149 µs, compute_time 594757 µs |
| `1796900479423934850-1cde1487` | 2026-12-10 | 3-1 | `9f2c3a353580` | returned | passed | run_total 49.016 s, front_end_frames 4120 µs, front_end_time 5550 µs, compute_time 595937 µs |
| `1797902255518035161-46867fda` | 2026-12-21 | 3-1 | `447c39ae8b85` | returned | passed | run_total 51.106 s, audio 20.46 s, frames 512 frames, total 537503 µs, compute_time 537444 µs, load 184639 µs, realtime_factor 0.026271 x |
| `1797902432757661475-e1094001` | 2026-12-21 | 3-1 | `7dd440ba2754` | returned | passed | run_total 82.767 s, audio 20.46 s, frames 512 frames, total 249680 µs, compute_time 249619 µs, load 184693 µs, npu_prepare 43661 µs, native_setup 2055 µs, jobs 772 jobs, copy_step 58004 µs, copy 72405 µs, tables 41741 µs, job_time 144163 µs, realtime_factor 0.012203 x |
| `1797902540945539507-da3233bb` | 2026-12-21 | 3-1 | `dfcda9f69b9b` | returned | passed | run_total 82.943 s, audio 20.46 s, frames 512 frames, total 249051 µs, compute_time 248991 µs, load 184586 µs, npu_prepare 43352 µs, native_setup 2054 µs, jobs 772 jobs, copy_step 58038 µs, copy 72197 µs, tables 36124 µs, job_time 148807 µs, realtime_factor 0.012173 x |
| `1797902839046937469-d62f16fa` | 2026-12-21 | 3-1 | `bd708822f279` | returned | passed | run_total 55.379 s, audio 20.46 s, frames 512 frames, total 4.83465e+06 µs, compute_time 4.83459e+06 µs, load 184670 µs, realtime_factor 0.236298 x, gpu_jobs 336 jobs |
| `1797917407238779442-fcf738b1` | 2026-12-21 | 3-1 | `21b458a7565b` | returned | passed | run_total 82.632 s, audio 20.46 s, frames 512 frames, total 249164 µs, compute_time 249102 µs, load 184593 µs, npu_prepare 43684 µs, native_setup 2053 µs, jobs 772, copy_step 57895 µs |
| `1797920291857289479-556b2ffc` | 2026-12-21 | 3-1 | `64d5a0425d2f` | returned | passed | run_total 113.831 s, load 184613 µs, short 42006 µs, long 249046 µs, elapsed 30.2184 s, short_repeats 104, long_repeats 104, worker_jobs 124384, delays 3860, last_npu_jobs 772 |
| `1797922275709117299-090b2107` | 2026-12-21 | 3-1 | `64d5a0425d2f` | returned | passed | run_total 84.827 s, load 184553 µs, warmup 42016 µs, total 737111 µs, compute 737037 µs, samples 654720, frames 1024, jobs 2568, sub_values 180224, arena 1.02565e+07 bytes, step_copy 274745 µs |
<!-- evidence-table:end -->
