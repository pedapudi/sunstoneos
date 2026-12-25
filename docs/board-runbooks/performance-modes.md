# High and Low in one OS lifetime

**Proposal (not yet run as a combined test).** [Power and thermal status](../status/power-thermal.md)
covers CPU cooling and separate GPU and NPU clock switches. Combined switching
requires a coordinated workload, and host-driven switching needs a USB0
operation 8 sender in [the board runner](../board-runner.md).

## Check fixed workloads inside the image first

Follow the [transition review and budgets](../designs/thermal-management-qualification.md#qualify-existing-top-points-and-transitions-after-lifecycle-acceptance).
Run a High-only control before running High, Low and High in one bench image,
waiting for clock readiness and fresh `NORMAL` thermal readings before timing.

1. Run identical checked CPU, GPU and synchronous NPU jobs at each point,
   timing jobs separately from mode transitions.
2. Drain every completion before switching. Keep the GPU open for firmware
   idle acknowledgment, and close the synchronous NPU to wait for local stop
   (the resident NPU queue cannot reopen after close).
3. Verify [rates and voltage selectors](../performance-modes.md#the-two-modes)
   after each switch and under dual-accelerator load, requiring matching
   outputs, continuous `NORMAL` thermal coverage, final High readback and
   normal retirement.

## Follow up with recorded recognition over USB0

Use an external application that pauses between runs so the host runner can
trigger mode switches over USB0 [operation 8](../../apps/os/perf.h) (`OS_PERF_OP`,
count `0`). Repeat the same recording on CPU and NPU at each point, verifying
transcript parity and recording elapsed times.

- **Commands (`flags` byte).** `0` (`OS_PERF_REPORT`) and `1` (`OS_PERF_READ`)
  pass offset `0` and argument `0`. `2` (`OS_PERF_SWITCH`) passes the boot
  epoch in `generation` and selects mode (bits 9:8, `1` High or `2` Low) plus
  blocks (bits 4:0, bit 0 CPU-L, bit 1 CPU-B, bit 3 GPU, bit 4 NPU, with the
  DSU following the CPU clusters). Thus `0x213` selects Low and `0x113` selects
  High for CPU-L, CPU-B and NPU.
- **Polling and completion.** Each request returns a raw 192-byte
  `struct os_perf_report`. After `OS_PERF_ANSWER_ACCEPTED`, poll
  `OS_PERF_REPORT` within the deadline until `state` is `0` (idle) for the same
  epoch with `accepted == completed == number`, requiring `DONE`, reason `OK`,
  all five readbacks and expected gate states.
- **Fault handling.** A `STOPPED` report with `STEP_FAILED` and `state == 1`
  ends polling because the owner halts further switches after a terminal fault.
  Stop on refusal, timeout or mismatch, preserve the last report, never replay
  a failed switch (earlier steps may persist), and stop communication on any
  USB transport error.
