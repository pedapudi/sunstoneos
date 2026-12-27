# Performance architecture

Design A733 drivers, services, and applications around the work each request
requires. Count checks, copies, barriers, and wake-ups on the hot path (such as
one frame, inference, or DMA period). Section 3 lists design budgets. Measured
device performance and board limits live in [hardware.md](hardware.md) and the
subsystem status files.

## 1. Keep checks at the point where their inputs can change

### 1.1 Register access and ownership

Validate resource mappings, clock and rail leases, and PMIC lifetime once at
admission without repeating them on every register access. Take the platform register lock
once per sequence and check the deadline at each step. Keep the address
allowlist on every access and keep the lock across shared read-modify-write
sequences.

When a provider can revoke access asynchronously, coordinate revocation so the
bus stays live through the final access, and check revocation before each
sensitive phase. A flag alone cannot stop a register operation already in
flight.

### 1.2 Order memory accesses and wait for required completion

Select the [MMIO accessor](../include/a733_mmio.h) matching the hardware
dependency. On AArch64, Device-nGnRnE (non-Gathering, non-Reordering, no Early
Write Acknowledgement) mappings preserve register order within one peripheral,
while normal cacheable memory accesses can still reorder across them.

- Use `DMB OSHST` (outer-shareable store barrier) before writing a doorbell
  that publishes descriptors or buffers in normal memory.
- Use `DMB OSHLD` (outer-shareable load barrier) after reading a completion
  status before reading device-written buffers.
- Use `DSB SY` (full-system completion barrier) when an operation must complete
  before a timed delay, an interrupt clear before a GIC write, `WFI` (Wait For
  Interrupt), or cache and Translation Lookaside Buffer (TLB) maintenance.

Complete each write before any dependent trigger write or status poll (for
example, PMIC `DATA` before `CNTR`, and `CNTR` before reading the phase start
timestamp). A barrier enforces architectural completion only. Keep vendor
inter-write delays and status polls per [driver-validation.md](driver-validation.md).
[Weakening a barrier](shared-helpers.md#migration-rule) requires board
qualification.

### 1.3 Avoid one-step-per-tick polling

A [FreeRTOS tick](../include/FreeRTOSConfig.h) lasts 1 ms. Polling once per
tick adds up to 1 ms per state transition and wakes an idle task 1,000 times
per second. Block on an interrupt or service notification with the request
deadline as timeout, and advance a state machine while it makes progress within
a bounded burst. For example, [usb0_service.h](../apps/os/usb0_service.h)
caps each burst at 200 µs or 64 passes, and [usb0-wait.h](../apps/os/usb0-wait.h)
waits on controller interrupts, notifications, or deadlines.

Bounded tick waits are acceptable for long hardware delays (such as a voltage
ramp), devices without qualified interrupts, or temporary fallbacks during
interrupt bring-up. Document the period and the removal condition.

### 1.4 Verify immutable data at admission

Verify models, weights, firmware, and command streams once at load when all
other writers can be excluded (including writable CPU aliases, device mappings,
firmware, and [remote processors](remote-writers.md)). Recheck mutable inputs
and shared memory whenever another agent could modify the bytes the CPU reads.

### 1.5 Validate mappings at their actual granularity

Check each translation regime at admission and after mapping changes. Treat a
2 MiB region as one block only when its page-table descriptor proves a 2 MiB
block mapping. Check every 4 KiB page of mixed mappings. The
[OS memory map builder](../platform/a733-smp-cached/memory.c) uses large blocks
for upper DRAM after decode checks and individual 4 KiB pages for guarded
stacks.

### 1.6 Transfer buffers by ownership

Reserve buffers at startup or open through [owner-memory.h](../apps/os/owner-memory.h)
and keep each buffer alive until device completion, unmapping, and the
consumer's final read. [device_memory_pool.h](../include/device_memory_pool.h)
tracks free, CPU-owned, device-owned, and retained extents. A software timeout
never transfers DMA ownership back to the CPU.

### 1.7 Avoid contention on shared state

Read stable provider state with lock-free acquire loads without scanning
registries per register access. Reserve manager locks for lease mutations, rail
transitions, and clock selection. [counter_clock.c](../platform/a733/counter_clock.c)
reads `CNTPCT_EL0` with `ISB` and a dependent load without updating shared
state or taking any lock.

### 1.8 Classify failure by what the device can still do

1. **Class 1 (refused before device access).** Return the error, release
   resources acquired solely for this request, and keep the device usable.
2. **Class 2 (verified quiescent).** Report the failure and release resources
   only after hardware quiescence is verified (for example,
   [apps/os/dma.c](../apps/os/dma.c) checks channel state and descriptors).
   Bound recoveries per boot and repeat admission after a reset.
3. **Class 3 (unknown state).** Contain the device and retain every reachable
   resource (DMA buffers, mappings, clocks, rails, and locks covering
   incomplete shared sequences). A timeout or cancellation never proves DMA
   drain.

Storage writes can leave partial updates even when the controller is idle. Keep
the [storage protections](goal.md#preserve-recovery-and-storage) and [hardware access rules](../AGENTS.md#hardware-access).

## 2. Defaults for new work

1. **Completion.** Block on notifications or completion queues with a deadline
   (section 1.3).
2. **Copies.** Prefer ownership transfer or one copy. Additional copies can
   be necessary for format, isolation, alignment or lifetime.
3. **Barriers and caches.** Use acquire/release atomics for CPU
   synchronization, `DMB ISH` for inner-shareable ordering, `DSB ISHST` before
   `SEV`, and section 1.2 for devices. Maintain only the transferred cache-line
   range ([device_memory.c](../arch/aarch64/device_memory.c)), protect adjacent
   data on shared 64-byte lines, and avoid set-and-way cache operations on hot
   paths.
4. **Admission.** Recheck mutable lengths and indices per call. Revalidate
   stable state after revocation, reset, or mapping changes.
5. **Batching.** Group register accesses by sequence and use the largest valid
   DMA segment allowed by alignment and latency (up to the 25-bit A733 DMA
   segment limit of 33,554,431 bytes in [a733_dma.h](../include/a733_dma.h)).
6. **Cache sharing.** Give frequently written state one writer or separate
   writers onto distinct 64-byte cache lines.
7. **Placement.** Prefer placing compute-heavy application work on Cortex-A76 cores 6
   and 7 through [a733_smp_placement.h](../include/a733_smp_placement.h), keep
   OS services on Cortex-A55 cores 0–5, and align owners with interrupt routing
   ([service-placement.md](designs/service-placement.md)).
8. **Mapping size.** Prefer 2 MiB blocks or 64 KiB contiguous 4 KiB runs for
   large CPU buffers and the largest compatible device page size.
9. **Recovery.** Apply section 1.8 at each ownership transition. Document
   where resources must remain held and what permits release.

## 3. Budgets for CPU, GPU, NPU, and DDR work

Compare like inputs in host models or emulators and explain any exception.

### Memory allocator

[device_memory_pool.c](../runtime/device_memory_pool.c) uses first-fit
placement over address-ordered extents, checked by
[checks/device-memory-capacity.c](../checks/device-memory-capacity.c).

| Operation | Target |
| --- | --- |
| Acquire at admission | At most one placement attempt per active extent plus one |
| Inference, frame, or DMA period | Zero allocations |
| Admission with one retained extent per kind | Largest free extent fits largest remaining request |
| Open and close cycle without retention | Restore original free extents |

### DMA

[apps/os/dma.c](../apps/os/dma.c) RAM copies transfer up to 4 KiB. Larger
transfers follow the bulk target.

| Operation | Target |
| --- | --- |
| Bulk transfer | At least 64 KiB per descriptor when remaining bytes permit |
| [Cyclic audio](../apps/os/audio.c) | At least 5 ms per period and at most one copy per byte |
| DMA0 completion (INTID 143) | One interrupt per transfer or cyclic period |
| Submit admitted job table | Zero address translations |

### GPU

| Operation | Target |
| --- | --- |
| Client send to GPU kick (idle worker) | At most one context switch, zero tick waits or status polls |
| Client wake-ups per compute job | At most three (submit reply, completion, result) |
| Worker wake-ups beyond interrupts | At most two per job |
| 3,968-byte result delivery | One queue round trip carrying a buffer reference |
| Copies per byte | At most one input copy, zero for scanout, one for evidence readback |
| Register read after init | Zero address translations |

### NPU

| Operation | Target |
| --- | --- |
| Model load | One verification pass over model and coefficients |
| Inference after admission | Zero digest, translation, or table scans when sections 1.4–1.5 hold |
| Data movement | At most one input copy and zero output copies for in-place consumers |
| Cache maintenance | Clean CPU-written ranges and invalidate NPU-written ranges |
| Queue round trips | Two per inference (submission and completion) |

### CPU scheduler

| Operation | Target |
| --- | --- |
| EL1 critical-section entry and exit (eight-core QEMU) | At most 100 instructions, zero `DSB SY` or `SVC` |
| Same-core notification to resumption (QEMU) | At most 800 instructions including FP state |
| Uncontended time read | One counter sample |
| Idle service | Zero tick-driven wake-ups beyond required watchdog renewal |
| Scheduler fast path | Zero cache lines written by multiple cores |

### USB0 evidence channel

Historical host-model figures (2026-10-21, assuming 20 µs host service per
packet under tick-paced bursts, recorded in
[performance-architecture.jsonl](evidence/performance-architecture.jsonl),
`tools/evidence.py table performance-architecture`).

| Operation | Historical model | Target |
| --- | --- | --- |
| 64 KiB response | 13 ticks (about 5.0 MB/s), at most 10 packets and 189 µs busy/tick | At most 13 ticks |
| 2,064-byte request / 1,160-byte response | 2 ticks / 1 tick | At most 2 / 1 ticks |
| Idle tick | 1 pass, 2 µs | At most 1 pass, 5 µs |
| 1 MiB response with interrupts | Unmeasured | At least 16 MB/s |

### DDR

Map the board's 12 GiB DRAM with 1 GiB and 2 MiB blocks using under 64 KiB of
page tables while preserving [reserved ranges and boot checks](status/memory-dma.md).

## 4. Design and review

For changes likely to affect timing, power or throughput, identify the hot
path, expected rate and budget. Use comparable inputs and existing baselines
where valid. Resolve unexplained regressions before integration. Review
ownership and recovery independently when the [risk warrants it](../AGENTS.md#review-gate-and-validation).
Choose [checks](validation.md) that address the change and keep
[board evidence](evidence.md) separate from design budgets.
