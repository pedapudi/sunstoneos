# Measure GPU queue latency and throughput

The returning benchmark uses the existing vector-add shader with element count
zero. Firmware executes the ordinary compute and fence commands; every shader
lane exits before input or output access. The zero-job input opens and closes
the same context as a control.

Select `SUNSTONE_A733_OS=ON`, `SUNSTONE_APPLICATION=gpu-fast`,
`SUNSTONE_A733_OS_GPU=ON` and `SUNSTONE_GPU_FAST_TIMING=ON` through
`tools/configure.py`. The target is `sunstone-a733-os-gpu-fast`.

`prepare.py --jobs 0|10000 --cache writeback|uncached --priority normal|high --output DIRECTORY`
writes the 16-byte input. Build a session with `tools/session.py build`,
`--device gpu --clock-grant`, the generated input, a 160-byte result and
`apps/gpu-fast/host.py` as the application decoder. Submit through the board
queue with `--kind gpu-return` and `--decode-application`.

The measured input creates a 64-slot compute context, warms 64 jobs and records:

- 10,000 serial round trips (1 dispatch per submission) with RTT, submit wall,
  submit-return to IRQ, IRQ to notification return and IRQ to wait return;
- a 10,000-job depth-4 pipeline submitting 1 dispatch per KICK;
- 10,000 jobs submitted as 8 CDM-chained dispatches per KICK (1,250 batches);
- 9,984 jobs submitted as 64 CDM-chained dispatches per KICK (156 batches);
- 8 verified vector-add dispatches (65 elements each, 520 words) submitted in
  one CDM-chained KICK and collected in reverse fence order, for 40,056 GPU
  completions in the receipt.

The result contains counter distributions and elapsed ticks for all four
dispatch modes. `host.py` reports microseconds per job and jobs per second. The
benchmark owns all optional timing; disabled production builds omit IRQ and
wake counter capture. The cache option fixes the payload map at context
creation.

## Measure the firmware dispatch interval

Use `prepare.py --dispatch --cache writeback|uncached --priority normal|high --output DIRECTORY`
and a 32,800-byte result for the full 8-stage dispatch attribution diagnostic.
It uses the same `sunstone-a733-os-gpu-fast` image.

The diagnostic keeps two compute contexts open. After 64 warmup jobs, it runs
32 samples per cohort: ordinary warm jobs on one context, then instrumented
PRE/CDM/POST/UPDATE jobs on that context warm, after a 2 ms idle delay, and on
alternating contexts. It finishes with an 8-job CDM-chained vector-add
verification batch (520 words), for 200 total GPU completions in the receipt.

The decoder reports every stage of the empty-job interval: submission wall and
staging time, KICK doorbell bracket, KCCB read-cursor consumption, CCCB
read-cursor consumption, kick-to-PRE with clock-alignment bounds, PRE-to-POST
execution, POST-to-timeline publication, timeline-to-IRQ C-entry, IRQ-to-owner
wake and IRQ-to-wait return, together with firmware power state, active PM
latency and SIDEKICK CDM/USC clock status. See the
[firmware dispatch design](../../docs/designs/gpu-fast-path.md#measure-the-firmware-dispatch-interval).
