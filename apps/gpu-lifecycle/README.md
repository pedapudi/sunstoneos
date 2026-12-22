# Reopen and recover the GPU queue

This application exercises two retained-context operations through the native
GPU queue. The [GPU status](../../docs/status/gpu.md) lists the qualified
workloads. The application uses the vector-add program and source record in
[queue-add](../queue-add/README.md). Every successful job adds 65 unsigned
32-bit elements, checks every output and requires checksum 8,840. Rotating the
vectors between jobs rejects output left by an earlier job.

The default image opens the GPU once during context creation, then completes
ten open/job/close cycles. After initial context creation it holds the open
owner idle for one second, using precise application waits and rechecking the
absolute counter target after every notification. This phase fits the existing
20-second application and five-second progress budgets. The GPU receipt
reports cumulative owner event and deadline wakes, idle notification wakes and
microseconds spent in indefinite notification waits. Their ratio measures
notification wakes during those waits; it does not measure core WFI residency.
The application preserves the context, program,
leases and rising job sequence across the nine explicit reopen calls. A fixed
peer application shares the first cycle, uses separate ranges in the same
GPU allocations and completes before the owner closes the GPU.

The recovery image withholds completion records until isolation. The peer
submits a job after the owner and acknowledges submission within 50 scheduler
ticks. Its KICK wakes the worker. The worker reads the firmware timeline
independently of the interrupt handler. If the timeline is below the peer's
serial of 2 before the owner's deadline, the worker injects a timeout for
the owner. Mode 3 records the interval from the peer's submission timestamp
to the worker poll. The pending UPDATE proves that firmware had yet to
publish completion at the sample. The GPU may finish before reset.

If the peer UPDATE is already visible, the worker waits for the ordinary
200,000 µs deadline. This gives mode 2, which also applies to the queued
worker path. Only mode 3 qualifies a timeout with a peer UPDATE pending.
The host field `withheld_completions` marks injection as enabled. Use the
receipt mode to distinguish the observed recovery cases.

Both modes require the owner's `FAULT` record with detail `HANG` and the
peer's `FAULT` with detail `RESET`. Each client resubmits once with new
inputs and verifies all 65 sums. The owner fails the run with
detail 14 unless the peer saw one reset. The
[recovery rules](../../docs/designs/gpu-fast-path.md#recovery-preserves-timely-completions-and-reports-missed-deadlines)
distinguish missed deadlines from work lost during reset.
This test requires the qualification-only
`SUNSTONE_A733_OS_GPU_RECOVERY_TEST` build option. It does not establish
recovery from a GPU that never becomes idle; uncertain idle state retains the
resources and fails the run.

A parked owner submission waits up to 500 scheduler ticks, yielding one tick
between attempts until the OS stops. The same bound applies after
reopen and recovery. Other submission results stop the diagnostic.

The primary application takes its input and output with `ss_memory_acquire`, uses input bytes 0–519 and output
bytes 0–259. The
peer uses ranges beginning at byte 1,024. The main task runs on core 2 (its init hook), and the peer task on
the first worker core of that main core, core 3. The application has no input files and declares its 88-byte result
(`ss_result_bytes`). The runner and the watchdog bound a board run.
Only the coordinator runs a prepared image on a board.

Build with `SUNSTONE_APPLICATION=gpu-lifecycle`.
`SUNSTONE_GPU_LIFECYCLE_PEER=ON` links the fixed peer. The recovery image also
selects `SUNSTONE_A733_OS_GPU_RECOVERY_TEST=ON`. Dependency paths, image hashes
and exact coordinator commands belong in the prepared image package.

The result contains 22 little-endian 32-bit words (88 bytes):

| Word | Field | Ten-cycle image | Recovery image |
| --- | --- | --- | --- |
| 0 | Format magic | `0x314c5047` | `0x314c5047` |
| 1 | Mode | 1 | 2 or 3 |
| 2 | Successful opens, including recovery | 10 | 2 |
| 3 | Successful closes | 10 | 1 |
| 4 | Owner's successful jobs | 10 | 1 |
| 5 | Last owner sequence | 10 | 2 |
| 6 | Last owner checksum | 8,840 | 8,840 |
| 7 | Expected failed job result | 0 | `GPU_QUEUE_FAULT` (4) |
| 8 | Expected failed job detail | 0 | `GPU_QUEUE_HANG` (11) |
| 9 | Successful recoveries | 0 | 1 |
| 10 | Successful peer jobs | 1 | 1 |
| 11 | Elements per successful job | 65 | 65 |
| 12 | First successful owner job time in µs | First time | Only time |
| 13 | Second time in µs | Second job | Mode 3 peer interval, otherwise zero |
| 14–21 | Remaining owner job times in µs | Eight times | Zero |

[host.py](host.py) validates the complete payload, exact lifecycle counts and
completion times below the job deadline. The runner's GPU receipt and retained
breadcrumbs establish separate retirement and failure evidence. A decoded
payload alone does not qualify physical execution or safe return.
