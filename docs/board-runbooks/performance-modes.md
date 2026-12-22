# High and Low in one OS lifetime

**Planned.** [Board results](../status/power-thermal.md) cover CPU cooling
and separate GPU and NPU switches. Combined switching needs a coordinated
workload. Host control also needs a USB0 operation 8 sender in the
[board runner](../board-runner.md).

## Check fixed workloads inside the image first

Follow the [transition review and budgets](../designs/thermal-management-qualification.md#qualify-existing-top-points-and-transitions-after-lifecycle-acceptance).
Run a High control before comparing High, Low and High on the same bench
image. Wait for clock readiness and fresh NORMAL readings before timing.

1. Repeat identical checked CPU, GPU and synchronous NPU jobs at each point.
   Time jobs separately from switches.
2. Before switching, collect every completion. Keep the GPU open for
   firmware idle acknowledgment. Close the NPU and wait for local stop.
   The next synchronous inference restarts it. The resident queue cannot reopen.
3. Check [rates and voltage selectors](../performance-modes.md#the-two-modes)
   after each switch and with both accelerators running. Require matching
   outputs, complete NORMAL thermal coverage, final High readback and normal retirement.

## Follow up with recorded recognition over USB0

Use an external application that pauses between runs while the runner
controls switching. Repeat the same recording on the CPU and NPU at each
point. Compare transcripts with their references and record elapsed times.

Send [operation 8](../../apps/os/perf.h) with count zero. Start with READ.
REPORT and READ use zero offset and argument. SWITCH takes the boot epoch
as its argument. For both clusters and the NPU, use offset `0x213` for Low
and `0x113` for High. The DSU follows the clusters.

Expect a raw 192-byte report. After ACCEPTED, poll REPORT within the deadline
until the same boot reports idle and both `accepted` and `completed` match the assigned
number. Require DONE, reason OK, all five readbacks and the expected gate states.

A stable STOPPED report with STEP_FAILED and state 1 ends the wait even
if the command number has yet to appear. The owner cannot complete a pending
command after this fault. Stop on refusal, timeout or inconsistent results.
Preserve the last report.
Do not replay a switch. Earlier changes can persist. On transport failure,
stop communication and follow the runner’s recovery rules.
