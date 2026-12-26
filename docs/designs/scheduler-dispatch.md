# CPU and accelerator scheduling

FreeRTOS chooses a ready task on each eligible CPU. The [CPU design](scheduler-realtime.md)
covers affinity, priority lending and one-shot timers. The GPU and NPU each
choose work at their own dispatch boundary. A task can submit background
work and then handle urgent events. Its CPU priority does not change the
priority of work already submitted.

## Dispatch contract

| Caller choice | Effect |
| --- | --- |
| Priority | High, normal (default), or low. The NPU chooses the highest ready FIFO. GPU priority belongs to a firmware context. |
| Latest start decision | An optional absolute `not_after_us`. At or past that time skip work that has not been committed. Zero disables the check. |
| Wait until | Absolute monotonic microseconds from `ss_now_us()`. Zero polls and `UINT64_MAX` waits indefinitely. Reuse the same time across retries. |
| Device timeout | A duration from device start. A lost completion triggers device fault handling even if the caller stopped waiting. |

A cutoff applies at the final software admission decision, including retries
after a thermal pause. Once committed, a job may finish late. The application
decides whether the result is useful. There is no required execution estimate,
global queue, completion guarantee or forced interruption of DMA.

## Ownership and progress

1. A refusal before publication creates no new obligation. On a full queue,
   wait for the oldest receipt and reclaim it. A GPU range conflict may
   require a peer to collect its own result.
2. Publication transfers the declared ranges. A wait timeout ends only that
   wait. A queued expiry retires a receipt without valid output. Collect the
   GPU record or reacquire the NPU buffer group and release the receipt.
3. A hardware fault retains uncertain device ownership until isolation is
   proven. No deadline overrides this rule.

Waiters arm a notification and recheck progress before sleeping. A blocked
client lends priority to the worker or transport lock holder when CPU
work blocks it. It withdraws the loan on return. An interrupt or direct completion needs no worker round trip.
Avoid spinning on a preempted lock holder. No scheduler lock spans a wait.

## NPU ordering

One pinned producer can divide the declared capacity into independent FIFOs
before first use. The normal FIFO keeps the remaining slots. They share one
set of graphs and one active hardware job. A tensor group belongs to one FIFO
until the CPU reacquires it. A fence names its FIFO and sequence. Only earlier
work on the same FIFO can be a dependency. Keep its receipt until the
dependent is submitted. An expired or cancelled prerequisite
cancels its dependents, even across receipt reuse. Unrelated work continues.
A slot retains its result until the next retirement in that slot. Only issued jobs advance the physical timeline. A deferred start returns to
selection, so a newly ready high queue can go first.

## Limits of priority

Low-priority work yields at job boundaries. Use separate graph submissions
or independent grids for interruptible batches. A joined graph is one job.
Limit low GPU contexts to one outstanding job. The NPU commits one graph or joined sequence at a time. A long job can still delay high
work, and continuous high traffic can starve low work. For GPU contexts,
verify overlapping work, per-context results and observed order on the board.
A priority field or a faster isolated run proves no scheduling preference.
