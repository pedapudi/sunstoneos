# Scheduling across CPUs, devices and accelerators

An application decides which result matters and how late it can arrive.
Each resource chooses among work it can run. FreeRTOS can move a ready
task between eligible CPUs. GPU firmware chooses among groups of jobs
called contexts. The NPU starts one graph or joined sequence at a time.
Each choice happens locally. A global queue could delay independent work
on a free device behind a job waiting for a busy one. Priority alone
cannot reserve memory bandwidth or guarantee delivery.

## Follow the result

Trace one input through the application. Mark where the clock starts and
where the consumer needs the result. Decide what the consumer does with
late or missing input. For camera inference, the path might look like this.

```text
frame ready → CPU task wakes → prepare input → queue → dispatch → completion
                                                                     ↓
consumer uses result ← check age and sequence ← regain buffer ownership
```

Count each interval once, including time blocked on owners and buffers.
When two branches run in parallel, a consumer that needs both waits for
the later result. A control loop that can use the last fresh estimate can
instead check its age without waiting for a new frame. The application
keeps the input sequence, timestamp and policy for stale data. The OS
supplies clocks, waits and completion records.

[Vision and control](../../apps/vision-control/main.c) exercises three
independent paths under contention. CPU6 submits GPU work. Vision runs on
the NPU interrupt core and measures live frames through completion. Only
replay sets a start cutoff. The [1 kHz control loop](../../apps/vision-control/control.c)
on CPU7 uses a fresh analog reading from CPU0. It has no dependency on
vision. It skips fully missed releases. The
[analog-to-digital converter service](../../apps/os/adc.c) allows an extra 10 ms
beyond a scan before declaring a fault. A fault can outlast several 1 ms
periods even if CPU7 wakes on time.

[Board measurements](../status/latency.md) with automatic exposure put the
longest delay from frame interrupt to inference result at 4.028 ms. The
longest delay from control release to RAM store was 80.292 µs over the
same minute. Neither interval covers exposure or physical actuation.

## When urgent work arrives

| Resource | Who chooses next | What can still delay urgent work |
| --- | --- | --- |
| [CPU](scheduler-partitioned.md) | Each core runs the ready task with the highest effective priority. It saves a preempted task for later resumption. | Affinity, interrupt handling and critical sections constrain dispatch. Equal peers share 1 ms slices in standard images. |
| [Device service](service-placement.md) | The owner handles requests in queue order. A blocked caller can lend CPU priority to an owner. | Earlier requests, a busy bus and transfers already in flight still take time. |
| [GPU compute](gpu-compute-queue.md) | Firmware schedules contexts. Priority stays fixed for the life of a context. | Each low context admits one outstanding job. [Completion order](../status/gpu.md) under contention leaves mid-grid preemption unproven. |
| [NPU](npu-fast-path.md) | At each selection, take the first ready queue in high, normal, low order. | The active graph or joined sequence finishes first. A high job arriving 2 ms into a 20 ms graph still waits 18 ms for that graph. |

### CPU placement and blocking

The standard [CPU priority table](scheduler-realtime.md#priorities) gives
application tasks a default of 1, services ranks 2 through 5, supervision 6
and secondary CPU shutdown 7. Creation picks the eligible CPU with the
fewest assigned tasks. An idle CPU can pull queued work, but the search
covers only eight entries per priority. An eligible CPU can remain idle
while a task waits elsewhere.

Pin a time-sensitive loop where needed and leave its service owners enough
CPU time. The application kit checks reserved core masks at creation.
Trusted code that changes affinity directly must respect the same split.

Each CPU owns its ready queues and timers. Remote CPUs send wake requests
to that owner. A preempted task returns to the front of its priority queue.
Yielding or using up a slice moves it to the back. In native images a
one-shot timer covers the next timed wake or due slice. With no peer at
the same priority, a running task needs no slice interrupt.

A task runs at the highest of its base priority, mutex inheritance and
active [loans](scheduler-realtime.md). A caller can lend its current
priority to one owner while blocked. The caller withdraws the loan on
return. If storage already waits on the SD owner when a client boosts
storage, SD gets no later boost. A busy task above SD's priority can still delay both.
Keep nested waits off paths that require bounded response. Keep dependency
chains acyclic and release scheduler locks before sleeping. Yielding cannot
give a lower priority owner CPU time.

### Accelerator priority

Use normal by default. Select a [GPU context](../../include/gpu_queue.h)
or an [NPU queue](../../include/sunstone_npu_queue.h) explicitly for work
that must pass a backlog. One [GPU submitter](../../apps/gpu-contexts/main.c)
uses all three priorities. A temporary CPU loan to that task says nothing
about which grid matters. A normal-only NPU queue has no high slots.

The public interfaces encode high as 2 on the GPU and 1 on the NPU. Copying
either value to the other device selects low. Use each API's named
constants. The NPU rejects an unavailable class before buffer handoff.

## NPU ordering

One producer pinned to the NPU interrupt core can reserve high and low
slots with `ss_npu_queue_partition()` before first use. At least one
slot stays normal. Each queue runs in first-in, first-out (FIFO) order.
A fence identifies a submission by FIFO and sequence. Keep the completion
receipt for a prerequisite until its dependent enters the same FIFO.
Expiry or cancellation propagates to explicit dependents even across slot
reuse. Unrelated jobs continue. Only issued jobs advance the hardware
timeline. A deferred start returns to priority selection.

Reserve a high slot and independent buffers for urgent work. A connected
group of tensors stays with one FIFO until the CPU reacquires it. The
producer cannot submit an urgent request while it sleeps on a low fence.
For periodic inputs, limit that wait to the next release with
`ss_npu_queue_wait_until()`. Recheck the urgent input before waiting again.

## Dispatch contract

Priority orders eligible work. Time limits answer different questions.
Use absolute monotonic microseconds from `ss_now_us()` for cutoffs and
waits. Keep the same deadline across retries.

| Decision | Rule |
| --- | --- |
| Start cutoff | At dispatch, skip a job if `ss_now_us() >= not_after_us`. Zero disables the check. Recheck after thermal deferral. GPU jobs staged together share the earliest enabled cutoff. |
| Caller wait | A fence wait with `until_us` equal to zero polls once. `UINT64_MAX` waits indefinitely. A wait timeout leaves the accepted job intact. |
| Device timeout | This duration starts after clock enable and before command fetch on the NPU. GPU time includes waiting in firmware. Fault handling continues after a caller timeout. |
| Result freshness | Check input age and sequence again at use. A job admitted before the cutoff can finish late. |

The NPU checks a queued job for expiry only when selecting it. Consider the 20 ms
graph above. The urgent job arrives at 2 ms with a 5 ms start cutoff.
Its caller stops waiting at 4 ms and uses a separate fallback buffer. The cutoff itself
causes no wake at 5 ms. At 20 ms the NPU can finally select the job and
report expiry. The producer still has to reclaim the buffers.

If a result must arrive by time D, subtract time for execution and delivery
to choose a latest start. Estimates guide load shedding. A guarantee needs
bounds on interference, blocking and arrivals as well as execution time.
Ordinary submissions require no execution estimate. Consider [earliest
deadline first and CPU reservations](scheduler-research.md) only if a
workload needs an enforceable share of CPU time. That requires a budget,
a replenishment period and admission checks. It cannot bound device waits.

## Ownership and progress

1. Check what the device accepted. An individual refusal transfers nothing.
   A GPU batch can return `BUSY` or `REFUSED` after accepting a prefix.
   Check `accepted`, keep those fences and retry only the unaccepted work
   after resolving the cause.
2. For a full NPU FIFO, wait for its oldest receipt and reclaim it. GPU
   contention may involve shared command space or a peer that must collect
   an overlapping output. Wait for the event that permits progress.
   Wait implementations arm a notification and recheck before sleeping.
3. Publication transfers the declared buffers. Expired or cancelled work
   yields no usable output. Collect the GPU record. On the NPU, check the
   receipt before releasing it in FIFO order. Release returns capacity.
   Use `ss_npu_queue_acquire_handle()` after the group's last use to
   regain CPU access.
4. A failed attempt to signal the device can leave it holding buffers. If direct
   memory access (DMA) might continue, retain the buffers until the driver
   establishes isolation and completes recovery. Priority and deadlines
   cannot authorize reuse.

## Overload and shared resources

Continuous high traffic can starve low work. When the sole NPU producer
blocks, only the finite backlog can pass its job. Split background work at
natural boundaries and limit outstanding jobs. If low work must progress,
bound higher priority arrivals. Drop obsolete video frames
before submission, preserve audio order and report gaps, and shed optional
copies before delaying control. These choices belong to the application.

Keep bulk streams off control cores. [Core reservation](../application-guide.md#separating-real-time-tasks-from-bulk-memory-work)
gives the reserved cores and CPU0 a shared set of private L3 cache ways.
DRAM remains shared. In a [concurrent workload](../status/gpu.md), adding
CPU streaming roughly halved both accelerator rates. Reuse resident
buffers and account for cache maintenance.
Leave [thermal protection](../status/power-thermal.md) active. If cooling
reduces throughput below demand, report degraded timing and reduce demand.

## Open design work

1. Give both compute APIs one `enum ss_accel_priority` with
   `SS_ACCEL_NORMAL` equal to zero, `SS_ACCEL_LOW` and `SS_ACCEL_HIGH`.
   Translate by name at the firmware boundary and keep NPU selection order
   explicit. Update both [submission and fence validation](../../runtime/npu_app_queue.c)
   to accept named values instead of assuming low has the largest value.
   Check high and low in both existing fixtures. CPU ranks stay independent.
2. If sporadic urgent requests must interrupt a producer's wait, let the
   producer wait for either an incoming request or a fence. The current
   [wait set](../../include/sunstone_wait.h) lacks those sources. Check
   arrival while arming the wait. Preserve the single producer. Allowing
   a second producer to see an active queue before the first signals the
   device can stall dispatch if the first producer loses CPU time.
3. Extend the control measurement through a physical output edge under
   concurrent CPU, GPU and NPU load. Record skipped releases alongside
   late outputs. Separate wake delay, service time and queue delay before
   changing the [CPU scheduling policy](scheduler-research.md).
