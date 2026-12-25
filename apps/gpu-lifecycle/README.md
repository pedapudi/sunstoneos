# Reopen and recover the GPU queue

`gpu-lifecycle` qualifies retained-context open, close, reopen, peer sharing,
injected-timeout recovery, and live operating-point switching over the native
GPU compute queue ([status/gpu.md](../../docs/status/gpu.md)). Every job runs
the 65-element 32-bit vector-addition shader from
[queue-add](../queue-add/README.md), checks every output word against the
rotated inputs for that sequence, and requires checksum 8,840 so stale data
from an earlier job fails immediately.

## Lifecycle, peer sharing, and quiet idle sampling

The default image opens the GPU during initial context creation and completes
ten open, job, and close cycles while preserving the context handle, shader
program, memory leases, and rising sequence counter across nine explicit
reopens. Immediately after initial context creation, the owner holds the GPU
open and idle for one second (`IDLE_SAMPLE_US = 1,000,000` µs) using precise
application deadline waits, rechecking the absolute counter target after every
wake. That one-second window fits within the 20-second application budget and
5-second progress window (`ss_progress_window(5000000)`). The extended 96-byte
GPU retirement receipt reports cumulative owner event wakes, deadline wakes,
idle notification wakes, and total microseconds spent in completed indefinite
waits. Their ratio measures owner notification rate during indefinite waits and does
not measure CPU core Wait-For-Interrupt (WFI) residency.

The fixed peer application ([gpu-queue-peer](../gpu-queue-peer/README.md))
links into `gpu-lifecycle` (`SUNSTONE_GPU_LIFECYCLE_PEER=ON`, required by
`cmake/a733-os.cmake`), shares the first cycle at byte offset 1,024 inside the
owner's input and output leases, and finishes before the owner closes the GPU.

## Injected-timeout recovery mode

Enabling `SUNSTONE_A733_OS_GPU_RECOVERY_TEST=ON` builds the recovery
qualification image, which withholds completion records until hardware
isolation finishes. After the owner submits job 1, the peer submits job 2 and
acknowledges submission within 50 scheduler ticks. The peer's KICK wakes the
GPU service worker, which reads the hardware firmware timeline independently of
the interrupt handler. If the timeline is still below the peer's serial (2)
before the owner's 200,000 µs deadline, the worker injects a timeout on the
owner's job. The result mode field distinguishes three observations.

- **Mode 2.** The peer `UPDATE` was already visible at the worker poll (or the
  queued worker path ran), so the ordinary 200,000 µs deadline applied.
- **Mode 3.** The firmware timeline was below 2 at timeout injection, leaving
  the exact arrival time of the peer `UPDATE` during recovery unknown.
- **Mode 4.** The timeline was below 2 when admission closed and reached 2 by
  the uncached read after verified isolation (before CPU timeline
  re-initialization). `host.py` reports `peer_update_after_seal` for this case.

Modes 3 and 4 record `pending_peer_us` (the elapsed microseconds from peer
submission to the worker poll). Mode 4 shows that a firmware write became
visible during recovery without locating that write relative to hardware reset
or proving active Direct Memory Access (DMA) at isolation.

Every recovery mode requires the owner to receive `GPU_QUEUE_FAULT` with detail
`GPU_QUEUE_HANG` and the peer to receive `GPU_QUEUE_FAULT` with detail
`GPU_QUEUE_RESET`. Both clients then resubmit once with rotated inputs and
verify all 65 output words. The owner fails the run with detail 14 unless the
peer observed exactly one reset. See
[gpu-fast-path.md](../../docs/designs/gpu-fast-path.md#recovery-preserves-timely-completions-and-reports-missed-deadlines)
for the fault-attribution rules. This qualification option exercises a
controlled missing-completion fault and does not establish recovery from a GPU
that fails to become idle (an uncertain idle check retains all resources and
fails the run).

Outside a clock-comparison run, a `GPU_QUEUE_PARKED` submission retries for up
to 500 scheduler ticks (`SUBMIT_WAIT_TICKS`), yielding one tick per attempt
until the OS stops. Any other unexpected submission error fails the run.

## Memory, placement, and build options

The owner acquires its input and output buffers through `ss_memory_acquire`,
using input bytes 0–519 and output bytes 0–259, while the peer uses byte offset
1,024 onward in the same allocations. The owner's init hook pins the main task
to Cortex-A55 core 2, and admission places the peer on core 3. Ten-cycle and
recovery runs need no input files. Only the coordinator executes prepared
images on a physical board under the runner and hardware watchdog.

Configure with `SUNSTONE_A733_OS=ON` and `SUNSTONE_APPLICATION=gpu-lifecycle`,
then build `sunstone-a733-os-gpu-lifecycle`.

- `SUNSTONE_GPU_LIFECYCLE_PEER=ON` (default and required) links the sharing
  peer (`apps/gpu-queue-peer/main.c`).
- `SUNSTONE_A733_OS_GPU_RECOVERY_TEST=ON` selects recovery injection mode.
- `SUNSTONE_GPU_LIFECYCLE_FAIL_AFTER_SUBMIT=ON` fails the application after
  both clients accept a job to test failure-return retirement (mutually
  exclusive with `SUNSTONE_A733_OS_GPU_RECOVERY_TEST`).
- When both injection options are `OFF`, CMake automatically defines
  `SUNSTONE_GPU_LIFECYCLE_RATES=1` to enable live clock comparison via
  `/input/rates`.

## Compare GPU clocks within one firmware session

Use the default peer image (both injection options `OFF`) on the bench. Pass
`/input/rates` containing a single byte, either `H` (high-clock control) or `L`
(low-clock middle interval). Without `/input/rates`, the application leaves
performance commands to USB and runs the ten-cycle test above. With
`/input/rates`, USB can still read telemetry reports while the application
issues performance commands itself.

The owner opens the GPU once, runs job 1, waits for the peer, and confirms zero
peer resets. After that warmup, it executes three batches of three solo jobs
using identical vector rotations in both `H` and `L` runs so corresponding
sequences compare directly.

| Completed owner jobs | Command | Required GPU readback |
| --- | --- | --- |
| 1 | Read | 1008 MHz, 960 mV |
| 4 | Select middle point | `H` at 1008 MHz, 960 mV or `L` at 600 MHz, 800 mV |
| 7 | Read | Same middle point |
| 7 | Select high | 1008 MHz, 960 mV |
| 10 | Read, then close | 1008 MHz, 960 mV |

Every performance command requires firmware epoch 1, a ready GPU, fresh normal
thermal state, and successful readback of all five thermal/power blocks, with
only the Neural Processing Unit (NPU) permitted to be stopped. Any parked
submission or failed check aborts the measurement. See
[gpu-performance.md](../../docs/designs/gpu-performance.md#bench-comparison)
for port 3-3 measurements and scope limits.

## Result format

Every mode begins with 22 little-endian 32-bit words (88 bytes).

| Word | Field | Ten-cycle image | Recovery image |
| --- | --- | --- | --- |
| 0 | Format magic | `0x314c5047` | `0x314c5047` |
| 1 | Mode | 1 | 2, 3, or 4 |
| 2 | Successful opens (including recovery) | 10 | 2 |
| 3 | Successful closes | 10 | 1 |
| 4 | Owner's successful jobs | 10 | 1 |
| 5 | Last owner sequence | 10 | 2 |
| 6 | Last owner checksum | 8,840 | 8,840 |
| 7 | Expected failed job result | 0 | `GPU_QUEUE_FAULT` (4) |
| 8 | Expected failed job detail | 0 | `GPU_QUEUE_HANG` (11) |
| 9 | Successful recoveries | 0 | 1 |
| 10 | Successful peer jobs | 1 | 1 |
| 11 | Elements per successful job | 65 | 65 |
| 12 | First successful owner job time (µs) | First time | Only time |
| 13 | Second time (µs) | Second job | Mode 3 or 4 peer interval, else 0 |
| 14–21 | Remaining owner job times (µs) | Eight times | Zero |

Modes 5 (`H`) and 6 (`L`) use the 88-byte header with 1 open and 1 close and
append five 16-byte performance records (168 bytes total). Each 16-byte record
holds two 32-bit durations in µs (owner and caller), two 16-bit readbacks (MHz
and mV), and four single-byte fields for command number, stopped mask, request
code (`0` read, `1` high, `2` low), and successful read mask. All other modes
end after word 21.

[host.py](host.py) validates the payload length, lifecycle counts, and completion
times against the job deadline. The runner's GPU receipt and Real-Time Clock
(RTC) breadcrumbs supply independent retirement and failure proofs. A decoded
application payload alone does not qualify safe hardware return.
