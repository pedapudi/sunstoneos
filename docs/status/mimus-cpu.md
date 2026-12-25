# CPU recognizer qualification

**Status** — Implemented and board-measured for recorded speech. Central processing unit (CPU) recognition defaults to eight workers in the external Mimus application. The main task runs on the first Cortex-A76 core (CPU6), worker 1 runs on the second Cortex-A76 core (CPU7), and workers 2 through 7 run on the six Cortex-A55 cores (CPUs 0–5). Because the two core types have different speed ratios on integer matrix arithmetic and floating-point audio feature extraction, the runtime calibrates separate worker weights for integer kernels and log-mel frames.

## Capabilities

- **Warm 32-recording corpus (`84f1301cf`).** On port 3-1, the external application loaded the model once for all 32 development recordings (260.504 s of audio). Waveform Audio File Format (WAV) parsing through final formatting took 6,456.270 ms (0.024784× real-time factor), including 6,454.989 ms of recognition compute. Every clip matched its reference. Case 1 uses a reference recovered from the archived USB log and cross-checked against two CPU controls because its original host JSON file and split between formatting and final flush were unavailable. Only the combined formatted text can be compared for case 1. See [board record](../evidence/mimus.jsonl) `1797953518701985775-39156f2d`.
- **Earlier eight-worker corpus bring-up (`647aeb636` / `bcaf39ff5`).** Running at 1,794 MHz on Cortex-A55, 2,002 MHz on Cortex-A76, and 1,274 MHz on the DynamIQ Shared Unit (DSU), all 32 recordings matched their references in transcript, feature and log-probability cyclic redundancy checks (CRCs), and frame count. Aggregate real-time factor was 0.027510×, the slowest clip reached 0.032972×, and the 29.84 s clip took 983.871 ms of recognizer compute (each clip measured once in that run). The separate 990.664 ms long-clip control covers the source pins of its own image. Both results predate the [current application and engine pins](../mimus.md#engine-and-model). See `mimus-cpu-corpus-bringup-1103` and `mimus-cpu-corpus-summary` in [mimus-cpu.jsonl](../evidence/mimus-cpu.jsonl).
- **Stage-specific log-mel weight calibration.** A Cortex-A55 core runs log-mel frames at roughly 0.23× the throughput of a Cortex-A76 core, whereas its integer kernel ratio is roughly 0.31×. On port 3-3, splitting the 512-frame recording's front end with stage-specific log-mel weights balanced every worker's range to 4.06–4.10 ms, compared with 4.83 ms on the slowest A55 range under integer-kernel weights. The port 3-1 control produced the same reference output with a 5.55 ms front end and 595.937 ms of compute. See `1796900382122344860-b31aa1b4` and `1796900479423934850-1cde1487` in [mimus.jsonl](../evidence/mimus.jsonl).

Host and QEMU checks cover the corpus and an earlier short eight-worker race screen. Physical paced output and per-core timing controls support their tested configurations. Repeated physical worker stress and sustained thermal behavior for the current default image remain open.

## Open work

Reconcile the companion application revisions with the [pinned build](../mimus.md). Reuse the bounded worker stress fixture for sustained physical runs and collect per-core timing and thermal records under representative concurrent load.

## Evidence

Board results are recorded in [mimus-cpu.jsonl](../evidence/mimus-cpu.jsonl).
