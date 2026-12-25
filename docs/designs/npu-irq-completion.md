# NPU job completion on interrupt 97

**Status.** Implemented in the integrated OS image (`platform/a733/npu_irq.c`,
`apps/os/npu-irq.c`, `drivers/npu/npu_service.c`, and
`drivers/npu/npu_runtime_queue.c`) and demonstrated on both boards at 852 MHz
and 800 mV (startup 4.0 ms, ShuffleNetV2 doorbell to interrupt 2.91 ms, recorded
in [npu-irq-completion.jsonl](../evidence/npu-irq-completion.jsonl) under ID
`npu-irq-completion-board-prediction` and in [NPU status](../status/npu.md)).
This design extends rank 11 of the
[vendor action plan](../vendor-firmware/action-plan.md) and follows section 4 of
the [performance architecture](../performance-architecture.md).

## Acknowledge and clear order

The A733 Neural Processing Unit (NPU) signals completion and error events on
Shared Peripheral Interrupt (SPI) 65, Generic Interrupt Controller (GIC)
interrupt ID (INTID) 97. SPI 65 is level-high. The NPU holds the line high
while its event register `+0x010` is nonzero, and reading `+0x010` returns the
pending bits and clears them.

SunstoneOS handles INTID 97 differently in its two operating modes.

- **Synchronous service mode (`npu_service.c`).** The Interrupt Service Routine
  (ISR) masks SPI 65 at the GIC distributor and wakes the service worker
  without touching any NPU register. The worker reads `+0x010` once, checks
  full idle (`0x7fffffff` at `+0x004`), performs output cache maintenance, and
  replies to the client. Rearming unmasks SPI 65 inside a kernel critical
  section only when no notification is pending.
- **Resident queue direct mode (`npu_runtime_queue.c`).** Once a resident queue
  claims the NPU, the ISR invokes `binding.service->direct->irq` directly while
  leaving SPI 65 unmasked. The direct handler reads `+0x010` and full idle
  before End of Interrupt (EOI), starts the next queued job if ready, and
  notifies the producer directly. Only an error or unexpected event masks SPI 65
  (latching `irq_mask_lost` if the GIC refuses the mask).

| Step | Vendor Linux driver | SunstoneOS synchronous service | SunstoneOS resident queue |
| --- | --- | --- | --- |
| Event enable (`+0x014`) | `0xffffffff` (all events) | `0xc0000001` (completion bit 0 and AXI/MMU errors) | `0xc0000001` |
| ISR action | Reads `+0x010` and wakes waiter | Masks SPI 65 at GICD and notifies worker, reading no NPU register | Calls `direct->irq`, acknowledges `+0x010`, chains next job, notifies producer |
| End of interrupt | Line already low | Line stays high while masked | Line lowered by `+0x010` read before EOI |
| Event read and idle check | Event read in ISR, idle check in task | Worker reads `+0x010`, verifies full idle at `+0x004`, invalidates outputs | Direct ISR verifies `+0x010 == 1` and full idle at `+0x004` |
| Error handling | Checks AXI and MMU error bits | Event bit 30 captures MMU status/address for recovery, other errors retain | Any error masks SPI 65 and retains the queue |
| Close and stop | No pending clear | `CLOSE` disables `+0x014` and MMU with readback, then `stop` masks SPI 65, clears pending (`GICD+0x28c`), and verifies disabled, inactive, and pending-clear | Returns ownership to service, then executes the same `CLOSE` and `stop` checks |

Keeping one exclusive reader of `+0x010` in each mode prevents event loss and
prevents a level interrupt from firing again before completion maintenance
finishes.

## Deadlines and interrupt routing

The integrated OS disables the idle-register completion hint
(`NPU_IRQ_IDLE_HINT = 0` in [`apps/os/npu-irq.c`](../../apps/os/npu-irq.c)).
The service worker sleeps on its task notification until an interrupt, a client
request, or the job's precise compare-timer deadline arrives
([owner events](npu-owner-events.md)). A missing interrupt expires at the job
deadline and retains the NPU without falling back to polling.

Interrupt setup spans Exception Level 3 (EL3) and Exception Level 1 (EL1).

- **EL3 boot table.** Marks INTID 97 as Nonsecure Group 1 and sets the initial
  Secure-view priority (`0xd8`, which Nonsecure EL1 reads as `0xb0`, satisfying
  `configMAX_API_CALL_INTERRUPT_PRIORITY` for FreeRTOS `FromISR` calls) and
  target core (`OS_NPU_CORE`, core 1 by default or core 0 in
  `SUNSTONE_LATENCY_NPU` builds).
- **EL1 binding (`platform/a733/npu_irq.c`).** On first open inside
  `npu_constructing()`, `bind_refusal` disables INTID 97 (`GICD_ICENABLER3`),
  waits for `GICD_CTLR.RWP` to clear (up to 100,000 reads), clears pending
  (`GICD_ICPENDR3`) and active (`GICD_ICACTIVER3`) state, configures
  level-sensitive triggering (`GICD_ICFGR6`), writes Nonsecure priority and
  route (`GICD+0x400+97` and `GICD+0x6308`), and verifies readback.
- **Additional hooks.** `npu_application_irq_quiet` queries `GICD_CTLR.RWP` and
  pending/active bits for [idle clock gating](npu-idle-power-owner.md).
  `os_npu_irq_restart` verifies stopped, masked, disabled, inactive, and
  pending-clear state before reopening the synchronous service after local stop.

## Optional timing and cycle-counter capture

When diagnostic observation is enabled (`SUNSTONE_NPU_WAKE_TIMING` or
`ss_npu_observe`), the interrupt handler captures the 24 MHz system counter at
ISR entry (`npu_irq_entry_counter` or `delivered_ticks`) before masking or
waking the worker. Comparing the trigger timestamp, ISR timestamp, and
completion timestamp separates hardware execution latency from task-wake
latency.

The NPU also exposes 32-bit total (`+0x078`) and idle (`+0x07C`) cycle
counters, read in the vendor profiling order (total then idle before trigger,
idle then total after completion) so modulo-`2^32` differences give active NPU
cycles without resetting hardware counters. At 852 MHz the counters wrap every
5.0 s, exceeding the 1 s resident-queue job timeout. A failed cycle-counter
read reports `A733_NPU_COUNTER` (`-1` from `publish` or `finish`), distinct
from `A733_NPU_MEMORY` (`0`).

## Qualified figures

| Figure | Value | Record |
| --- | --- | --- |
| Startup entry to READY, 852 MHz, 800 mV | 4.0 ms | [npu-irq-completion.jsonl](../evidence/npu-irq-completion.jsonl), `npu-irq-completion-board-prediction` |
| ShuffleNetV2 doorbell to INTID 97, 852 MHz | 2.91 ms | same |
| Host model held `WAIT` from modeled event delivery to `DONE` reply | median 159 µs (emulation time) | `npu-irq-completion-model-timing` |
| Live 492 MHz vs 852 MHz ShuffleNetV2 load-and-run median (port 3-1) | 5.287 ms vs 4.514 ms | [status/npu.md](../status/npu.md), `1797969411794069859-7a1f7c57` |

## Limits and open work

- Missing-IRQ expiry, active-job cancellation, and GIC callback timeout are
  host-tested in [`checks/event-npu.py`](../../checks/event-npu.py) and
  [`checks/npu-idle-queue.py`](../../checks/npu-idle-queue.py), and still need
  injected physical board qualification under concurrent load
  ([NPU status](../status/npu.md)).
- Physical outer-loop wake counts in an idle OS image without work remain
  unmeasured ([owner events](npu-owner-events.md)).
