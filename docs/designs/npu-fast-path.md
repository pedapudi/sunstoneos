# Submit resident NPU commands and complete ordered fences

**Status.** Demonstrated on both boards at 852 MHz and 800 mV for the resident
command queue, backpressure rings, zero-copy tensor links, joined command
sequences across one and two hardware fetches, and idle internal clock gating
([NPU status](../status/npu.md), [npu-fast-path.jsonl](../evidence/npu-fast-path.jsonl)).
Electrical energy measurements, shared Static RAM (SRAM) access while clocks
are gated, fault recovery from a suspended state, and isolated EL0 memory
protection remain open.

An application **fence** (`struct ss_npu_fence`) names a FIFO and its
submission number. A hardware fence (`struct npu_queue_fence`) counts only
issued jobs. Expired or cancelled submissions retire without a hardware
fence. Check the application result before reading any output.

## Resident jobs separate preparation from submission

The synchronous mailbox API (`runtime/npu_app.c` and `apps/os/npu-client.c`)
copies inputs and outputs across the owner task and service worker on every
call, cleaning inputs, zeroing working pools, and validating read-only regions
per job. That overhead dominates small graphs.

The resident direct queue ([`drivers/npu/npu_queue.c`](../../drivers/npu/npu_queue.c))
separates slow preparation from fast submission.

- **One-time registration.** `npu_queue_register` validates each resident
  command handle before the first submission. Command buffers, page tables, and
  tensor windows remain pinned and mapped until queue close.
- **FIFO execution with fence dependencies.** `npu_queue_submit` appends a
  caller-owned `struct npu_queue_job` record in First-In, First-Out (FIFO)
  order and rings the hardware doorbell immediately if the engine is idle. A
  submission can depend on an earlier fence of the same queue, which FIFO order
  satisfies without searching. Future and foreign fences are refused.
- **Direct interrupt completion.** `npu_queue_irq` acknowledges event register
  `+0x010` once, requires full idle (`0x7fffffff` at `+0x004`), advances
  `completed` with release ordering, starts at most one queued successor, and
  notifies the waiting task directly. Any invalid event, missing idle, or
  failed trigger latches failure (`retain`) and preserves all buffers.
- **Exclusive direct handoff.** [`drivers/npu/npu_runtime_queue.c`](../../drivers/npu/npu_runtime_queue.c)
  parks the synchronous service worker during exclusive queue ownership. Local
  interrupt masking on the NPU interrupt core protects constant-time queue
  updates while cache maintenance runs outside that mask.

## The application kit publishes into a shared ring

[`include/sunstone_npu_queue.h`](../../include/sunstone_npu_queue.h) (included
by `sunstone_app.h`) exposes the resident queue to applications declaring
`in_flight > 1` in `ss_npu_open`. The producer task must be pinned to the NPU
interrupt core (`ss_npu_core()`, core 1 by default or core 0 in
`SUNSTONE_LATENCY_NPU` builds). In the current OS image, the producer runs as
trusted Exception Level 1 (EL1) code in the shared address space
([memory protection](../memory-protection.md)).

- **Lifecycle and submission.** `ss_npu_queue_open` (or
  `ss_npu_queue_open_linked` for runtime tensor edges) uses the privileged
  owner to load every resident graph, build handles, and claim the direct
  queue. `ss_npu_queue_submit` writes a handle, optional dependency fence, and
  timeout (`1` to `1,000,000` µs) into the ring. Only an idle-to-active
  transition issues supervisor call `svc #120` to ring the doorbell
  ([`apps/os/npu-queue.c`](../../apps/os/npu-queue.c)). Busy transitions are
  picked up by IRQ 97 with no system call or task hop.
- **Dispatch.** [Priority FIFOs](scheduler-dispatch.md#npu-ordering) share the
  ring allocation. Completion retires the active receipt. Each interrupt
  can also retire one skipped job. The owner continues a cancellation chain
  with interrupts enabled between passes.
- **Race-free consumer wakeup.** The consumer clears its active flag and
  rechecks publication with sequentially consistent atomics so a concurrent
  submission either rings `svc #120` or becomes visible to the recheck.
  Terminal thermal `STOP` is checked before every successor trigger.
- **Zero-copy tensor links.** Applications may connect compatible producer
  outputs to consumer inputs either through a static `ss_npu_queue_edges`
  table or at run time through `ss_npu_queue_open_linked`.

```c
static const struct ss_npu_queue_edge edges[] = {
    {.producer = 0, .output = 0, .consumer = 1, .input = 0},
};
const struct ss_npu_queue_edges ss_npu_queue_edges = {edges, 1};
```

- **Buffer leases and dirty ranges.** Linked handles share one buffer lease
  group. Before a group transfers to the device, only ranges marked with
  `ss_npu_queue_dirty` are cleaned and invalidated (rounded to 64-byte cache
  lines), finished with one `DSB SY`. While device-owned, repeated submissions
  perform no cache work. After completion, `ss_npu_queue_acquire` or
  `ss_npu_queue_acquire_handle` waits for the group's last queued use and
  cleans and invalidates CPU-visible outputs with `DC CIVAC` and `DSB SY`.
  When a graph's only output feeds another graph, first submission still
  cleans the full buffer. Acquisition skips it until the CPU asks for
  either end of the link. That first lookup synchronizes any prior device
  writes before returning. Later acquisitions always include the buffer
  because the application can retain its pointer.
- **Receipts and close.** `ss_npu_queue_release` reclaims ring capacity in FIFO
  order without granting CPU buffer ownership. `ss_npu_queue_close` requires
  all receipts released and all used buffer groups acquired. Faults retain all
  buffers permanently.

## Urgent work can run between linked stages

For a graph with separately compiled stages, link the intermediate tensors
when opening the queue. Submit the stages to one FIFO and pass each fence
as the next stage’s dependency. The application can queue the entire chain
without a CPU wait or a tensor copy between stages. A skipped stage cancels
its dependents.

Reserve a high-priority slot and separate tensors for urgent work. If an
urgent job arrives while a normal stage runs, the NPU finishes that stage,
runs the urgent job and then resumes the chain. The linked tensors stay
with the device until the application acquires the group after the last
stage. A producer waiting for requests can use
[`ss_npu_queue_wait_any`](scheduler-dispatch.md#npu-ordering).

The same application can submit the joined handle when throughput matters
more than interruption latency. A hardware fetch boundary inside a joined
job gives the scheduler no chance to switch jobs. The longest running stage
therefore contributes to the delay before urgent work can start.

<a id="vendor-interfaces-define-command-ordering-and-completion"></a>

## Vendor ordering and joined sequences

The pinned VIPLite driver exposes network priority
(`vip2/inc/vip_lite_config.h:597–619`). Its power suspend path cancels work
(`vip_drv_pm.c:1160–1176,1209–1224`). Neither path establishes a way to
resume a running graph without losing progress. Use separate linked stages
where [urgent work needs a turn](../status/npu.md).

Command ordering follows Allwinner's pinned VIPLite 2 driver
(`linux-orangepi` commit `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`,
[reference backsolve](../reference-backsolve-npu.md)). The trigger writes the
command address to `+0x654`, executes a memory barrier, and writes the fetch
word to `+0x3a4` (`vip_drv_hardware.c:882-893`), while completion reads the
destructive event word `+0x010` once (`vip_drv_device_driver.c:382-392`).

`a733_npu_sequence_prepare` ([`drivers/npu/a733_npu_sequence.c`](../../drivers/npu/a733_npu_sequence.c))
joins multiple resident streams into one single-fence command buffer while idle
(never patching a live stream). It preserves each part's device cache flush and
stall, rebases internal forward `LINK` commands, inserts 64-byte-aligned
forward `LINK` commands across `524,280`-byte hardware fetch boundaries when
needed, and emits only one final completion event and `END`.

## Qualified figures

All baseline rows below are 1,000-job runs on port 3-3 at 852 MHz and 800 mV
recorded in [npu.jsonl](../evidence/npu.jsonl).

| Path | Job p50 / p99 (µs) | Throughput | Task CPU per job (µs) | Record |
| --- | --- | --- | --- | --- |
| Synchronous copy helper | 463.88 / 472.46 | 2,029.97 jobs/s | 491.16 | `1793563838443635411-92c1fdae` |
| Resident queue | 10.25 / 12.83 | 26,925.33 jobs/s | 34.19 | `1793564135238449408-5dbdd6ad` |
| Two dependent FIFO jobs | chain interval 13.94 µs | 45,987.32 stages/s | 19.87 per stage | `1793565141195481474-2e135a8c` |
| One joined sequence | chain interval 12.02 µs | 48,166.66 stages/s | 18.70 per stage | same |

Mean submit-to-doorbell time drops from 403.44 µs in the copy helper to
0.943 µs in the resident queue. Subsequent OS ring runs reached 5.45 µs per
`relu` job (183,400 jobs/s) across 31 resident slots, 4,814,631 sustained jobs
in one minute alongside CPU and GPU load, and verified two-fetch joined pairs
([NPU status](../status/npu.md)).

<a id="idle-gating-of-the-npu-clock"></a>

## Idle gating of internal NPU clocks

The resident queue starts an internal clock-gating power owner
(`npu_runtime_queue_power_start`, [`drivers/npu/npu_idle.c`](../../drivers/npu/npu_idle.c))
that gates the NPU's internal clock tree (`+0x000` bit 0) after 10 ms of idle
and ungates in place inside `svc #120` when the next job starts. Power domain
4, the always-on 800 mV DCDC2 supply, `PLL_NPU`, CCU gates, resets, and page
tables stay unchanged so the boot ROM's shared SRAM (`0x74000`–`0xf3fff`) stays
powered and resume finishes in microseconds (at most 7 µs measured on hardware).

The complete register sequence (`+0x000`, `+0x10c`, `+0x004`), alarm rules,
100 µs resume budget, shutdown ungate guarantee, and measured board results
(34 gates/ungates, 7 µs max ungate, 9.75–9.79 µs median first-job penalty) are
specified in [npu-idle-power-owner.md](npu-idle-power-owner.md).

Host checks covering the fast path and idle gating live in
[`checks/npu-queue.c`](../../checks/npu-queue.c),
[`checks/npu-app-queue.c`](../../checks/npu-app-queue.c),
[`checks/os-npu-service.py`](../../checks/os-npu-service.py),
[`checks/npu-idle.py`](../../checks/npu-idle.py), and
[`checks/npu-idle-queue.py`](../../checks/npu-idle-queue.py).

## Limits and open work

1. Electrical energy savings and break-even idle duration for internal clock
   gating are unmeasured because the AXP8191 Power Management Integrated
   Circuit (PMIC) exposes no DCDC2 current readback.
2. Shared-SRAM access while internal clocks are gated and watchdog recovery
   from a fault in the suspended state remain unmeasured.
3. Production multi-fetch graphs (beyond synthetic repeated-operation pairs)
   and active-job timeout recovery under concurrent load remain open
   ([NPU status](../status/npu.md)).

[VIP driver](https://github.com/orangepi-xunlong/linux-orangepi/tree/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/npu/aw_nna_vip/vip2)
