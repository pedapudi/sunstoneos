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
work blocks it. It withdraws the loan on return. An interrupt or direct
completion needs no worker round trip.
Avoid spinning on a preempted lock holder. No scheduler lock spans a wait.

## NPU ordering

One pinned producer can divide the declared capacity into independent FIFOs
before first use. The normal FIFO keeps the remaining slots. They share one
set of graphs and one active hardware job. A tensor group belongs to one FIFO
until the CPU reacquires it. A fence names its FIFO and sequence. Only earlier
work on the same FIFO can be a dependency. Keep its receipt until the
dependent is submitted. An expired or cancelled prerequisite
cancels its dependents, even across receipt reuse. Unrelated work continues.
A slot retains its result until the next retirement in that slot. Only
issued jobs advance the physical timeline. A deferred start returns to
selection, so a newly ready high queue can go first.

## When urgent work arrives

| Resource in use | What happens to the running work |
| --- | --- |
| CPU | FreeRTOS can preempt a lower-priority task on an eligible core. It saves the task state and resumes it later. Critical sections can delay the switch. |
| NPU | The active graph or joined sequence finishes. High work goes ahead of queued normal and low jobs at the next selection. |
| GPU | Firmware schedules the submitted contexts. SunstoneOS does not interrupt a grid or replay it. [Observed ordering](../status/gpu.md) does not prove mid-grid preemption. |

Reserve queue space and independent buffers for latency-sensitive work.
A high FIFO slot cannot take back a live DMA buffer or reserve DRAM bandwidth.
If low work takes 20 ms and high arrives 2 ms into it, the NPU can spend
another 18 ms on the low job. The high job can expire during that wait.

## Limits of priority

Use separate graph submissions or independent grids when an application
can split background work. The scheduler can reconsider priority between jobs.
Each low GPU context admits one outstanding job. Long jobs can still delay
high work. Continuous high traffic can starve low work. Once the sole NPU
producer waits, only the finite backlog can overtake its job.

See the [application guide](../application-guide.md) for the NPU API and
[GPU queue](../../include/gpu_queue.h) for context and fence waits.
