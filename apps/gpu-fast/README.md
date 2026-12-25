# Measure GPU queue latency and throughput

`gpu-fast` benchmarks submission latency, interrupt-to-wake latency, pipelined
throughput, and Compute Data Master (CDM) multi-dispatch batching on the direct
GPU compute queue ([gpu-fast-path.md](../../docs/designs/gpu-fast-path.md)).
Timing runs use the 32-bit vector-addition shader from
[queue-add](../queue-add/README.md) with element count zero so firmware runs
the full compute and timeline-update path while every shader lane exits without
reading or writing workload memory. A zero-job control input opens and closes
the same context without submitting timed jobs.

## Build and input preparation

Configure with `tools/configure.py` passing `SUNSTONE_A733_OS=ON`,
`SUNSTONE_APPLICATION=gpu-fast`, and `SUNSTONE_GPU_FAST_TIMING=ON`, then build
`sunstone-a733-os-gpu-fast`. Optional interrupt and wake timestamp capture is
compiled only when `SUNSTONE_GPU_FAST_TIMING=ON`, keeping production OS builds
free of instrumentation overhead.

Generate the 16-byte binary input file `DIRECTORY/config` with `prepare.py` and
pass it to the board runner as `--input config=DIRECTORY/config` (the
application reads `/input/config`).

```sh
python3 -B apps/gpu-fast/prepare.py --jobs 0|10000 \
  --cache writeback|uncached --priority normal|high --output DIRECTORY
```

The `--cache` flag selects write-back or uncached payload slots at context
creation. The application declares `ss_result_bytes = 32800` (the size of its
larger dispatch-attribution result, while the benchmark result itself is 160
bytes), and `apps/gpu-fast/host.py` decodes both formats into microseconds per
job and jobs per second.

## Benchmark phases

With `--jobs 10000`, `gpu-fast` creates a 64-slot compute context, executes 64
warmup jobs, and runs five measured phases totaling 40,056 GPU completions in
the retirement receipt.

- **Serial round trips.** 10,000 single-dispatch submissions recording median,
  99th-percentile (p99), and maximum distributions for full round-trip time
  (RTT), CPU submit wall time, submit-return to interrupt entry, interrupt
  entry to notification return, and interrupt entry to wait return.
- **Depth-4 single-dispatch pipeline.** 10,000 jobs keeping four single-KICK
  submissions in flight.
- **Batched 8-dispatch chains.** 10,000 jobs submitted as 1,250 CDM-chained
  batches of 8 dispatches per firmware KICK.
- **Batched 64-dispatch chains.** 9,984 jobs submitted as 156 CDM-chained
  batches of 64 dispatches per firmware KICK.
- **Reverse-order correctness check.** 8 vector-add dispatches (65 elements
  each, 520 words total) submitted in one CDM-chained KICK and collected in
  reverse fence order with exact CPU sum verification.

## Measure the firmware dispatch interval

To run the 8-stage dispatch-latency attribution diagnostic using the same
`sunstone-a733-os-gpu-fast` image, generate a dispatch-mode config file.

```sh
python3 -B apps/gpu-fast/prepare.py --dispatch \
  --cache writeback|uncached --priority normal|high --output DIRECTORY
```

This mode keeps two compute contexts open. After 64 warmup jobs, it captures 32
samples across four cohorts (ordinary warm jobs on one context, instrumented
`PRE`/`CDM`/`POST`/`UPDATE` jobs warm on that context, instrumented jobs after
a 2 ms idle gap, and instrumented jobs alternating between the two contexts),
followed by an 8-job CDM-chained vector-add verification batch (520 words), for
200 total GPU completions in the retirement receipt and a 32,800-byte result.

`apps/gpu-fast/host.py` decodes every interval stage, including submission wall
and staging time, KICK doorbell bracket, Kernel Command Circular Buffer (KCCB)
and Client Command Circular Buffer (CCCB) read-cursor consumption, kick-to-`PRE`
with clock-alignment bounds, `PRE`-to-`POST` execution, `POST`-to-timeline
publication, timeline-to-IRQ C-entry, IRQ-to-owner wake, and IRQ-to-wait
return, alongside firmware power state, Active Power Management (APM) latency,
and SIDEKICK CDM and Unified Shading Cluster (USC) clock status. See
[gpu-fast-path.md](../../docs/designs/gpu-fast-path.md#measure-the-firmware-dispatch-interval)
for port 3-1 board measurements.
