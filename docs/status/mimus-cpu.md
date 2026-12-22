# CPU recognizer qualification

**Status: implemented.** CPU recognition defaults to eight workers in the
external Mimus application. The main task runs on the first Cortex-A76 and
the other workers occupy the remaining cores. The runtime calibrates separate
worker weights for integer kernels and log-mel frames.

## Capabilities

On 3-1 the external application at `84f1301cf` loaded the model once for
32 recordings. WAV parsing through formatting took 6,456.270 ms for
260.504 s of audio, including 6,454.989 ms of compute. Each output
matched the reference. Case 1 uses a recovered reference from the archived
USB log, cross-checked against two CPU controls. The original host JSON
and its split between formatting and final flush were unavailable. Only
the combined formatted output can be compared for this case.
[Board record](../evidence/mimus.jsonl) `1797953518701985775-39156f2d`.

The recorded bringup image uses application `647aeb636` and engine
`bcaf39ff5`, with eight workers at 1794 MHz on Cortex-A55, 2002 MHz on
Cortex-A76 and 1274 MHz on the DSU. All 32 development recordings match the
reference in transcript, feature and log-probability checksums and frame
count. Each clip has one physical observation in that corpus run. Aggregate
real-time factor is 0.027510× and the largest clip-level factor is 0.032972×.
The 29.84 s clip takes 983.871 ms. These figures use the recognizer's compute
interval. The separate 990.664 ms long-clip control covers the source pins of
its own image. Both results predate the
[current application and engine pins](../mimus.md#engine-and-model).
See `mimus-cpu-corpus-bringup-1103` and `mimus-cpu-corpus-summary` in
[mimus-cpu.jsonl](../evidence/mimus-cpu.jsonl).

With a later application and engine, the 512-frame comparison on port 3-3
shows the effect of measuring the log-mel stage separately. Each worker's
range takes 4.06–4.10 ms with its stage-specific weight. The slowest range
with integer-kernel weights takes 4.83 ms. The port 3-1 recorded control
produces the same reference output, with a 5.55 ms front end and 595.937 ms
compute for the recognition. See `1796900382122344860-b31aa1b4` and
`1796900479423934850-1cde1487` in [mimus.jsonl](../evidence/mimus.jsonl).

The corpus has host and QEMU checks, and a short eight-worker emulator race
screen covers earlier CPU changes. Physical paced output and per-core timing
controls support the tested configurations. Repeated physical worker stress
and sustained thermal behavior for the current default image remain open.

## Open work

Reconcile the companion application with the [pinned build](../mimus.md).
Reuse the bounded worker stress fixture for sustained physical sessions and collect per-core timing
and thermal records under representative contention.

## Evidence

Board results are recorded in [mimus-cpu.jsonl](../evidence/mimus-cpu.jsonl).

<!-- evidence-table:begin -->
8 records in `docs/evidence/mimus-cpu.jsonl`; run `tools/evidence.py sync` to regenerate this table.

| Entry or record | Date | Port | Image | Outcome | Verdict | Measurements |
| --- | --- | --- | --- | --- | --- | --- |
| `mimus-cpu-corpus-bringup-1103` |  |  | `` | returned | passed | aggregate_real_time_factor 0.02751 x, maximum_real_time_factor 0.032972 x, long_clip_time 983.871 ms, corpus_references_preserved 32 references, total_compute 7166.44 ms, aggregate_change_against_baseline -1.36 percent |
| `mimus-cpu-corpus-summary` |  |  | `` | returned | passed | aggregate_real_time_factor 0.027888 x, maximum_real_time_factor 0.032916 x, long_clip_time 982.227 ms, reference_long_clip_time 109.551 ms, corpus_references_preserved 32 references, thermal_slot_lateness_control 957 µs, thermal_slot_lateness_paced 951 µs, default_build_long_clip_time 990.664 ms |
| `1793563566905223485-7d25a24b` | 2026-11-01 | 3-1 | `3480a88fa7fa` | returned | passed | run_total 72.162 s |
| `1793563703824318733-0c21b2b6` | 2026-11-01 | 3-1 | `522874a27101` | returned | passed | run_total 71.388 s |
| `1793567533946545503-823190b1` | 2026-11-01 | 3-1 | `80b3056a23b7` | returned | passed | run_total 72.698 s |
| `1793570213701678324-a3d8ee82` | 2026-11-01 | 3-1 | `f287ae9eb1a5` | returned | passed | run_total 73.812 s, long_clip_time 990.664 ms, real_time_factor 0.033199 x |
| `1793597755723905157-bfbf69e0` | 2026-11-02 | 3-1 | `630613d5027f` | returned | failed | run_total 21.924 s, stream_engine_r1 3.721 ms, stream_engine_r2 3.928 ms, stream_engine_r7 7.986 ms, stream_engine_r14 15.381 ms, stream_engine_r64 28.167 ms, stream_split_r1 3.069 ms, stream_split_r2 3.088 ms, stream_split_r7 3.453 ms, stream_split_r14 5.329 ms, stream_split_r64 20.73 ms, packed_bytes 2.48026e+07 B, output_mismatches 0 words |
| `1793597859719548490-5567c545` | 2026-11-02 | 3-1 | `e3f09bb226fb` | returned | passed | run_total 21.701 s, resident_split_r1 1.566 ms, resident_split_r2 1.591 ms, resident_split_r7 3.161 ms, resident_split_r14 6.5 ms, resident_split_r64 27.97 ms, resident_engine_r1 4.906 ms, stream_split_r1 3.063 ms, stream_split_r7 3.453 ms, stream_split_r14 5.331 ms, output_mismatches 0 words |
<!-- evidence-table:end -->
