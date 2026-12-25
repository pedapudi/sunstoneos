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
