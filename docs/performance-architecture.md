# Performance architecture

Design A733 drivers, services and applications around the work each request
requires. Count checks, copies and wake-ups on the hot path, such as one
frame, inference or DMA period. Section 3 gives design targets. For measured
device performance and its limits, see the [hardware inventory](hardware.md)
and the linked subsystem records.

## 1. Keep checks at the point where their inputs can change

### 1.1 Register access and ownership

At admission, the owner validates a resource before use. For a register
sequence, validate the mapping, clock and rail leases and PMIC lifetime
at entry. Take the register lock once for the sequence and check the
deadline at each step. Keep the address allowlist on each access and the
lock across shared read-modify-write operations.

If a provider can revoke access asynchronously, coordinate revocation with
the owner so the bus stays live through the last access. Check revocation
before each access when required. A flag alone cannot protect a register
operation already in progress.

### 1.2 Order memory accesses and wait for required completion

Choose the [MMIO accessor](../include/a733_mmio.h) for the dependency.
Plain volatile accesses on Device-nGnRnE memory preserve register order
within one peripheral. They leave ordinary memory accesses free to move
across them.

- Use `DMB OSHST` before a doorbell that publishes descriptors or data
  written to normal memory.
- Use `DMB OSHLD` after a status read that authorizes CPU reads of data
  written by the device.
- Use `DSB SY` where full-system completion is required. Examples include
  a reset write before a timed delay, an interrupt clear before a GIC
  write when re-entry is unsafe, and outstanding device writes before
  `WFI`. Preserve required completion barriers after cache and TLB
  maintenance.

Complete a write before a dependent write or poll that requires it.
For example, the PMIC DATA write must reach the controller before CNTR
starts the bus event. Complete CNTR before timing the event or polling
its flag. A barrier establishes architectural completion only. Keep
vendor inter-write delays and verify internal transitions through the
specified status or settle time. Follow the [driver validation rules](driver-validation.md).
[Weakening a barrier](shared-helpers.md#migration-rule) requires board
qualification.

### 1.3 One step per 1 ms tick

A [FreeRTOS tick](../include/FreeRTOSConfig.h) lasts 1 ms. Polling once
per tick can add that delay to each transition and wake an idle task
1,000 times per second. Have the interrupt handler or service worker
notify the waiter, with the deadline as its timeout. Advance a state
machine while it makes progress within its time budget.

The [USB0 service](../apps/os/usb0_service.h) limits a burst to 200 µs
or 64 passes. The [OS owner](../apps/os/usb0-wait.h) waits for a controller
interrupt, owner notification or deadline. Images without those hooks
wait one tick between bursts.

A bounded tick wait can cover a long hardware delay such as a rail ramp,
a device without qualified interrupt delivery or a fallback while qualifying
an interrupt. State the period and when the fallback can be removed.

### 1.4 Verify immutable data at admission

Verify models, coefficients, firmware and commands once at load when all
writers can be excluded. Account for writable CPU aliases, device mappings,
firmware and [remote processors](remote-writers.md). A read-only declaration
in the [application interface](os-image.md) alone does not enforce this.

Keep and budget repeated checks where a writer remains. Verify host inputs
per request and recheck shared memory whenever another agent could have
changed the bytes the CPU relies on.

### 1.5 Validate mappings at their actual granularity

Verify each translation regime at admission and again after a relevant
mapping change. A single translation covers a 2 MiB block only if the
descriptor proves that block size. Check each page of mixed 4 KiB mappings.
Trust device page tables after construction only while protected against
writes. The [OS map builder](../platform/a733-smp-cached/memory.c) uses
large blocks for upper DRAM after a decode check and individual pages for
guarded stacks.

### 1.6 Transfer buffers by ownership

Reserve buffers through the [owner memory interface](../apps/os/owner-memory.h)
at startup or open. Keep each buffer alive through device completion,
unmapping and the consumer's last use. For [device memory pools](../include/device_memory_pool.h),
distinguish free, CPU-owned, device-owned and retained extents. A timeout
does not transfer ownership back to the CPU.

### 1.7 Avoid contention on shared state

Read stable provider state without scanning the registry on each register
access. Keep the manager lock for lease changes, rail transitions and clock
selection. A busy lock indicates contention. Classify the failure by the
work already issued.

The [counter clock](../platform/a733/counter_clock.c) reads `CNTPCT_EL0`
once with an `ISB` and a dependent load. Time reads do not update shared
history.

### 1.8 Classify failure by what the device can still do

1. **Refused before device access.** Return the error. Release resources
   acquired solely for this request and leave the device usable.
2. **Verified quiescent.** Report the failed job. Release resources once
   the hardware's stop condition is verified. For example, the
   [DMA owner](../apps/os/dma.c) checks channel state and the saved
   descriptor. If recovery requires a reset, repeat admission before reuse
   and bound recoveries per boot.
3. **Unknown state.** Contain the device. Retain every resource it can
   reach, including DMA memory and mappings. Preserve required clocks,
   rails and locks protecting incomplete shared-register sequences.
   A software timeout or cancellation cannot establish drain.

For storage writes, even a quiet device can leave a partial update.
Keep the [storage protections](goal.md) and follow the
[recovery rules](../AGENTS.md#hardware-access).

## 2. Defaults for new work

1. **Completion.** Block on notifications or completion queues with a
   deadline. Section 1.3 covers tick waits.
2. **Copies.** Count copies from producer to final consumer. Transfer
   ownership directly or copy once. Explain any additional copy.
3. **Barriers and caches.** Use acquire and release operations for CPU
   synchronization, `DMB ISH` for inner-shareable ordering and `DSB ISHST`
   before `SEV` when publishing stores. For devices, apply section 1.2.
   Use [range maintenance](../arch/aarch64/device_memory.c) on the cache
   lines covering the transferred bytes. Protect adjacent data sharing a
   line. Avoid set-and-way operations on the hot path.
4. **Admission.** Recheck mutable inputs such as lengths and indices on
   each operation. Revalidate stable state after revocation, reset or
   mapping changes.
5. **Batching.** Group register accesses by sequence. Use the largest
   valid DMA segment for the transfer, subject to alignment, controller
   and latency limits. The [A733 segment limit](../include/a733_dma.h)
   is 33,554,431 bytes (a 25-bit length field).
6. **Cache sharing.** Give frequently written state one owner or separate
   writers by core on 64-byte cache lines.
7. **Placement.** Use [task affinity](../include/a733_smp_placement.h)
   to place compute-intensive application work on admitted Cortex-A76
   cores 6 and 7. Keep services on Cortex-A55 cores 0–5 and match owner
   placement to interrupt routing. See [service placement](designs/service-placement.md).
8. **Mapping size.** Prefer 2 MiB blocks for large CPU buffers or 64 KiB
   contiguous runs of 4 KiB pages where a block does not fit. Use the
   largest supported device page size compatible with alignment,
   permissions and isolation. Explain when large buffers need 4 KiB pages.
9. **Recovery.** Identify the failure class and retained resources for
   each failure path using section 1.8.

## 3. Budgets for the CPU, GPU, NPU and DDR work

These targets apply to the stated operation. Compare like inputs in a
host model or emulator. Explain any exception, including the requirement
that makes additional work necessary.

### Memory allocator

The [device pool](../runtime/device_memory_pool.c) uses first fit over
active extents in address order. Each pool supplies its own slot capacity.
The [capacity check](../checks/device-memory-capacity.c) counts placement
attempts and replays selected allocation orders.

| Operation | Target |
| --- | --- |
| Acquire at admission | At most one placement attempt per active extent plus one at the end |
| Inference, frame or DMA period | Zero allocations |
| Admission with one retained allocation of each kind | Largest free extent fits the largest remaining request |
| Service open and close cycle without retention | Restore the original free extents |

### DMA

The [RAM copy service](../apps/os/dma.c) transfers up to 4 KiB. The bulk
target applies to larger transfers.

| Operation | Target |
| --- | --- |
| Bulk memory or device transfer | At least 64 KiB per descriptor where the remaining transfer permits |
| [Cyclic audio](../apps/os/audio.c) | At least 5 ms per period and at most one copy per received byte |
| DMA0 completion (interrupt 143) | One interrupt per transfer or cyclic period |
| Submit an admitted job table | Zero address translations |

### GPU

| Operation | Target |
| --- | --- |
| Client send to GPU kick with idle worker | At most one context switch, no tick wait or status poll |
| Client wake-ups per compute job | At most three for submit reply, completion and result |
| Worker wake-ups beyond interrupts | At most two per job |
| Deliver a 3,968-byte result | One queue round trip carrying a buffer reference |
| Copies per byte | At most one for input after transport, zero for scanout, one for evidence readback |
| Register read after initialization | Zero address translations |

### NPU

| Operation | Target |
| --- | --- |
| Model load | One verification pass over model and coefficients |
| Inference after admission | No digest, translation or table scan when sections 1.4 and 1.5 permit |
| Data movement | At most one input copy and zero output copies for an in-place consumer |
| Cache maintenance | Clean CPU-written ranges and invalidate NPU-written ranges |
| Queue round trips | Two per inference for submission and completion |

### CPU scheduler

| Operation | Target |
| --- | --- |
| EL1 critical-section entry and exit in the cached eight-core QEMU model | At most 100 instructions, no `DSB SY` or `SVC` |
| Same-core notification to resumption in QEMU | At most 800 instructions including floating-point state |
| Uncontended time read | One counter sample |
| Idle service | Zero tick-driven wake-ups except required watchdog renewal |
| Scheduler fast path | Zero cache lines written by multiple cores |

### USB0 evidence channel

The [USB0 host model run](evidence/performance-architecture.jsonl) on
21 October 2026 assumed the host serviced each packet 20 µs after the
device wrote it. The model used tick-paced bursts and is no longer
maintained. These figures describe that model only.

| Operation | Model result | Target |
| --- | --- | --- |
| 64 KiB response | 13 ticks (about 5.0 MB/s), at most 10 packets and 189 µs busy per tick | At most 13 ticks |
| 2,064-byte request | 2 ticks | At most 2 ticks |
| 1,160-byte response | 1 tick | At most 1 tick |
| Idle tick | 1 pass and 2 µs | At most 1 pass and 5 µs |
| 1 MiB response with interrupt delivery | Unmeasured in this model | At least 16 MB/s |

### DDR

Target the board's 12 GiB with 1 GiB and 2 MiB blocks and under 64 KiB
of page tables. Preserve [reserved ranges and boot-time checks](status/memory-dma.md).
Do admission work per block where permissions permit. A memory test that
must write every byte still covers its full test range.

## 4. Design and review

Before implementation, describe the affected hot path, its rate, the
current cost and the target in the component design or change description.
Identify failure classes, retained resources and any departure from the
defaults. For a small fix, count only the work it changes.

Follow the [review requirements](../AGENTS.md#review-gate-and-validation).
Check simplicity, hardware use and correctness. When removing a check,
identify what still prevents or detects the failure. Explain barrier
placement through the operations that need ordering or completion.

Reuse valid evidence and existing counters. Compare before and after with
the same inputs. One run per version suffices for deterministic counts.
An unexplained regression blocks the merge. Follow the [validation policy](validation.md)
for timing claims and the [project goal](goal.md) for end-to-end recognition
benchmarks. Record board results in [evidence records](evidence.md).
