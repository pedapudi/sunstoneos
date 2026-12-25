# Native GPU lifecycle backend

The native backend ([platform/a733/gpu_backend.c](../platform/a733/gpu_backend.c),
[include/a733_gpu_backend.h](../include/a733_gpu_backend.h)) connects the
hardware-independent PowerVR lifecycle service to the Allwinner A733's
memory-mapped I/O (MMIO) registers, [firmware-memory adapter](gpu-memory.md),
[power platform](gpu-platform.md), and Arm Generic Interrupt Controller (GIC)
interrupt delivery. It runs in the integrated OS image (`SUNSTONE_A733_OS` with
`SUNSTONE_GPU=ON`), where board runs have demonstrated power-on identity
admission, firmware startup, compute and offscreen graphics workloads, live
clock switching, timeout recovery, and orderly shutdown. Recovery while
external GPU Direct Memory Access (DMA) traffic is active remains open.
[GPU status](status/gpu.md)

Healthy `CLOSE` uses firmware idle and power-off acknowledgements, local
hardware idle checks, and bounded platform power-off before reclaiming firmware
memory. The [shutdown contract](gpu-isolation.md) distinguishes that sequence
from unacknowledged timeout recovery, which adds a full GPU soft-reset write
and readback before power-off. Any uncertain outcome retains all backing memory
and resource leases until independent recovery.

## Binding verifies mappings without peripheral access

Before initializing the GPU service, the platform initializes the
[firmware-memory adapter](gpu-memory.md) and [power platform](gpu-platform.md),
then calls `a733_gpu_backend_bind`. The supplied service configuration must
name the exact same firmware and shared-buffer descriptors as the memory
adapter, must target the A733 BVNC (`36.56.104.183`), and must carry the legacy
400 MHz initial staging clock (`A733_GPU_INITIAL_HZ`). Successful binding
replaces that clock with the operating-point core rate (`A733_GPU_CORE_HZ`,
1008 MHz), or the selected performance-service boot rate when
`PVR_GPU_PERFORMANCE` is enabled. Service `OPEN` then writes both firmware
clock fields from that value before publishing memory and starting firmware. A
refused bind leaves both the backend struct and the service configuration
unchanged. All backend, service, memory, power, resource-manager, and external
descriptor objects must stay private, pinned, and mutually disjoint from device
backing buffers and page lists.

Binding verifies execution at Arm Exception Level 1 (EL1) with the Memory
Management Unit (MMU) and data cache enabled, checks that the architectural
counter frequency (`CNTFRQ_EL0`) is 24 MHz, and validates readable and writable
identity `Device-nGnRnE` mappings at the start and end of every allowlisted
4 KiB register page. Checking translations avoids touching any GPU or GIC
register while the hardware is still powered off.

The backend allowlists eight 4 KiB peripheral pages.

| Physical page | Purpose |
| --- | --- |
| `0x01800000` | GPU core ID, revision, clock status, soft reset, timer, MIPS, and MTS doorbell registers |
| `0x01801000` | GPU BIF and internal bus idle registers |
| `0x01803000` | GPU System-Level Cache (SLC) control and idle registers |
| `0x0180a000` | GPU wrapper control registers |
| `0x0180f000` | GPU core-count and compute-mode capability registers |
| `0x01880000` | GPU wrapper `drm_ctrl` register (`0x01880014`) for secure configuration |
| `0x0a000000` | SMC0 DRAM-firewall register (`0x0a0000b0`) for secure configuration |
| `0x03400000` | GIC distributor (`GICD`) for masking and rearming GPU interrupt ID 95 (SPI 63) |

The platform must configure Shared Peripheral Interrupt (SPI) 63 (GIC interrupt
ID 95) as disabled, level-high, routed to the service core, and at an API-safe
priority before initialization. The separate Dynamic Voltage and Frequency
Scaling (DVFS) interrupt (ID 96) is managed outside this backend.

Binding installs one shared callback context (`struct a733_gpu_backend *`) into
the service configuration and populates the queue, startup, control, executed
command count, MMU flush, shutdown, power, compute-mode, and interrupt
callbacks. When a compute queue is attached, binding also installs the
fast-path job interrupt acknowledgement (`job_irq_ack`), clock (`job_now`),
and direct MTS doorbell (`job_kick`) callbacks. When `PVR_GPU_PERFORMANCE` is
enabled and the platform performance hooks are active, binding installs the
live clock-transition callbacks on client slot 1. When `external->recovery_limit`
is provided without a custom synchronous `isolate` override, binding enables
bounded timeout recovery (`recovery_begin`).

## Identity admission follows completed power-on

The asynchronous power callback (`power_begin` and `power_poll`) passes the
absolute `OPEN` deadline to the [power platform](gpu-platform.md). While power
admission is pending, polling returns 0. Only when the platform reaches `ON`
with both a held resource token and a delegated lease does the backend perform
its first GPU register read. Identity and compute-mode reads share the same
`OPEN` deadline, so a late read cannot admit firmware. Every clock read rejects
backward steps relative to the backend, the power platform, and the power
controller.

Identity verification reads one register per poll step.

1. Read 64 bits at GPU offset `0x20`. A nonzero branch field in bits 63..48
   gives the packed BVNC directly.
2. If the branch field is zero, read the 32-bit legacy revision at `0x20` and
   then the 32-bit core ID at `0x18` to assemble the packed BVNC.
3. Require the exact A733 BVNC `36.56.104.183`.
4. Read the 32-bit system core-count register at `0x0180f000` offset and the
   64-bit capability register to verify the single-core (`MC1`) compute profile
   through `pvr_compute_mode_count` and `pvr_compute_mode_capabilities`.

Before releasing the firmware processor from reset, the backend's `publish`
callback publishes firmware memory through `a733_gpu_memory_publish`, records
the initial GPU-to-CPU timer correlation from `RGX_CR_TIMER` (offset `0x160`),
and writes the vendor secure configuration (`2` to `SMC0` at `0x0a0000b0` and
`0` to `drm_ctrl` at `0x01880014`, recording both readbacks).

A mismatched identity, invalid compute mode, bad mapping, expired deadline, or
failed power operation latches an error atomically and retains ownership. Later
lifecycle callbacks fail without issuing MMIO. Interrupt masking remains
available after a worker fault so the service can keep interrupt delivery
disabled.

## Register transactions follow the prepared controller step

Every GPU register access in this backend uses 32-bit aligned MMIO transactions
bracketed by full-system data synchronization barriers (`DSB SY`). To match the
vendor driver (`OSReadHWReg64` and `OSWriteHWReg64`), a 64-bit read reads the
high 32-bit word first and then the low word, and a 64-bit write writes the low
word first and then the high word. Each register read or write rechecks that
the target page has a writable identity `Device-nGnRnE` mapping.

Startup and shutdown callbacks verify that every requested offset, width, and
write value matches both the current step in the controller's prepared plan and
an independent register allowlist covering reset, wrapper, SLC, bus, and
context-disable operations. Output pointers must lie in writable Normal memory
and stay disjoint from backend, service, memory, power, and firmware storage.
Two exact service-owned destinations are permitted where the controllers copy
protocol records directly. Those destinations are the queue receiver's 88-byte
`last_event` buffer and the control worker's 64-byte compatibility buffer.

During active operation, control reads only the 32-bit MIPS interrupt status at
`0x8a8` and clears it by writing `1` to `0x8b0`. Queue submission rings the
32-bit Meta/MIPS Task Scheduler (MTS) schedule doorbell by writing `0` to
`0xb00` after queue publication barriers. Fast-path job submission and job
interrupt acknowledgement write `0xb00` and `0x8b0` directly using the
constructor-validated page mapping while holding the service's transport or
interrupt lock.

GIC masking and rearming call the bounded `gicv3_spi` adapter under the
service's per-GPU interrupt lock without waiting on a task mutex. Because
interrupt masking can run on another core, the backend's `error` field is
atomic. All firmware register and memory callbacks are serialized by the single
privileged service worker.

## Reclaim follows complete orderly shutdown

In healthy shutdown, firmware acknowledges forced idle (state 2) and power-off
(state 0) via the power-sync word. The backend independently reads the firmware
power state word to reject denied transitions. The stop controller then checks
local idle registers, after which `isolate` starts platform power-off and
`isolate_poll` advances one platform off-poll per worker step under the `CLOSE`
deadline. In unacknowledged timeout recovery, the stop controller runs the idle
polls and then writes the full soft-reset mask to `0x100` followed by a fencing
readback before starting platform power-off.

Only when the power platform reaches `OFF` with no held token or delegated
lease does the backend call `a733_gpu_memory_reclaim` to invalidate cached
firmware buffers and return the memory adapter to `OFFLINE`. A timeout or
platform failure leaves memory and leases retained and blocks further
callbacks.

The backend also supports two external revocation controls configured in
`struct a733_gpu_backend_external`. A nonzero atomic `revoked` flag or a
nonblocking `live` callback returning anything other than `1` permanently
latches `A733_GPU_BACKEND_REVOKED`. In the OS image, `apps/os/gpu.c` binds
`&board.fatal` and `board_live` so a fatal board state stops GPU MMIO
immediately while still allowing fault-safe GIC interrupt masking.
`a733_gpu_backend_stopped` verifies that the backend, memory adapter, power
platform, stop controller, and interrupt mask all match the stopped proof
without issuing any MMIO.

## Verification scope

Board runs on ports 3-1 and 3-3 exercise this backend across firmware boot,
compute and Vulkan workloads, live 1008 MHz / 600 MHz clock switching, injected
timeout recovery, and normal and failure retirement. See
[GPU status](status/gpu.md) and [docs/evidence/gpu.jsonl](evidence/gpu.jsonl).

Focused software checks for the backend's register allowlist, identity decoder,
mapping checks, and alias refusals were built around `checks/a733-gpu-backend.c`
with historical logs archived under
`~/.cache/sunstoneos/evidence/gpu-backend-20261016/`. Active host models in
`checks/event-gpu.py`, `checks/event-gpu-nospin.py`, and
`checks/gpu-performance.py` test the current OS wait, controller, and
operating-point paths.

Physical recovery when GPU DMA transactions remain active during an
unacknowledged hang is still unqualified and remains the primary hardware
isolation gap.
