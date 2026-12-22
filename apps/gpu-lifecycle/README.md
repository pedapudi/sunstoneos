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
the owner. The receipt distinguishes three outcomes.

- **Mode 2.** The peer UPDATE was already visible at the worker poll, or
  the queued worker path ran. The ordinary 200,000 µs deadline applies.
- **Mode 3.** The timeline was below 2 at injection. The observation
  leaves the timing of the peer UPDATE during recovery unknown.
- **Mode 4.** The timeline was below 2 when the worker closed admission
  and reached 2 by the check after verified isolation. The worker reads
  the uncached word before the CPU initializes it for restart. The host
  reports `peer_update_after_seal` for this outcome.

Modes 3 and 4 report `pending_peer_us`, the interval from the peer's
submission timestamp to the worker poll. Mode 4 establishes that a
firmware write became visible during recovery. The sample cannot locate
that write relative to reset or establish outstanding DMA at isolation.

All recovery modes require the owner's `FAULT` record with detail `HANG` and the
peer's `FAULT` with detail `RESET`. Each client resubmits once with new
inputs and verifies all 65 sums. The owner fails the run with
detail 14 unless the peer saw one reset. The
[recovery rules](../../docs/designs/gpu-fast-path.md#recovery-preserves-timely-completions-and-reports-missed-deadlines)
distinguish missed deadlines from work lost during reset.
This test requires the qualification-only
`SUNSTONE_A733_OS_GPU_RECOVERY_TEST` build option. It does not establish
recovery from a GPU that never becomes idle; uncertain idle state retains the
resources and fails the run.

Outside a clock comparison, a parked owner submission waits up to 500 scheduler ticks, yielding one tick
between attempts until the OS stops. The same bound applies after
reopen and recovery. Other submission results stop the diagnostic.

The primary application takes its input and output with `ss_memory_acquire`, uses input bytes 0–519 and output
bytes 0–259. The
peer uses ranges beginning at byte 1,024. The main task runs on core 2 (its init hook), and the peer task on
the first worker core of that main core, core 3. The application needs no input files for these cases. The runner and the watchdog bound a board run.
Only the coordinator runs a prepared image on a board.

Build with `SUNSTONE_APPLICATION=gpu-lifecycle`.
`SUNSTONE_GPU_LIFECYCLE_PEER=ON` links the fixed peer. The recovery image also
selects `SUNSTONE_A733_OS_GPU_RECOVERY_TEST=ON`. Dependency paths, image hashes
and exact coordinator commands belong in the prepared image package.

## Compare GPU clocks within one firmware session

Use the default peer image on the bench with recovery and failure injection
off. Set `/input/rates` to one byte, `H` for the high control or `L` for the
low interval. Without this file, the app hands command submission back to USB
and runs the ten cycles above. With the file, USB can read reports while the
app alone issues performance commands.

The owner opens once. After the first job it waits for the peer and checks
that the peer never reset. This warmup has its own time. The owner then
runs three batches of three solo jobs. Each batch uses the same vector
rotations in both runs. Compare each sequence with its counterpart.

| Completed owner jobs | Command | Required GPU readback |
| --- | --- | --- |
| 1 | Read | 1008 MHz, 960 mV |
| 4 | Select middle point | H at 1008 MHz, 960 mV or L at 600 MHz, 800 mV |
| 7 | Read | Same middle point |
| 7 | Select high | 1008 MHz, 960 mV |
| 10 | Read, then close | 1008 MHz, 960 mV |

Each command requires the first firmware epoch, a ready GPU, fresh normal
thermal state and successful readback of all five blocks. Only the NPU may
be stopped. A parked submission or failed check ends the measurement.
See [GPU performance](../../docs/designs/gpu-performance.md#bench-comparison)
for the limits of this evidence.

## Result format

The result starts with 22 little-endian 32-bit words (88 bytes).

| Word | Field | Ten-cycle image | Recovery image |
| --- | --- | --- | --- |
| 0 | Format magic | `0x314c5047` | `0x314c5047` |
| 1 | Mode | 1 | 2, 3 or 4 |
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
| 13 | Second time in µs | Second job | Mode 3 or 4 peer interval, otherwise zero |
| 14–21 | Remaining owner job times in µs | Eight times | Zero |

Modes 5 (H) and 6 (L) use the ten-cycle fields with one open and one
close. They append five 16-byte records for a total of 168 bytes. Each
record holds two 32-bit times in µs (owner and caller), two 16-bit values
(MHz and mV), then one byte each for command number, stopped mask,
request (0 read, 1 high, 2 low) and successful read mask. All other modes
end after word 21.

[host.py](host.py) validates the complete payload, exact lifecycle counts and
completion times below the job deadline. The runner's GPU receipt and retained
breadcrumbs establish separate retirement and failure evidence. A decoded
payload alone does not qualify physical execution or safe return.
