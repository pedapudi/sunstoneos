# GPU interrupts wake the privileged service worker

GPU interrupt delivery is **implemented, QEMU-checked, and board-demonstrated** on the A733 through Generic Interrupt Controller version 3 (GICv3) Shared Peripheral Interrupt (SPI) 63 (INTID 95). In the integrated OS (`apps/os/gpu.c`, `drivers/gpu/pvr_gpu_service.c`, `drivers/gpu/gicv3_spi.c`), GPU interrupts drive compute job completions, recorded-frame replay, live Vulkan rendering and compute, firmware event handling, and clean shutdown ([GPU status](status/gpu.md)).

Readers should be familiar with interrupt service routines (ISRs), FreeRTOS task notifications, and memory-mapped peripheral registers.

## Fast compute completions and worker wakeups

The [service configuration](../include/pvr_gpu_service.h) takes paired `mask` and `rearm` callbacks (`struct pvr_gpu_service_irq_ops`) plus an optional fast-path `job_irq_ack` callback. Before initializing the service, the platform configures SPI 95's security group, trigger mode, target CPU route (the service core), and FreeRTOS-safe interrupt priority, leaving it disabled and exclusively owned.

When SPI 95 fires, `os_gpu_queue_irq` (`apps/os/gpu.c`) calls `pvr_gpu_service_interrupt(service, &woken)` and yields via `portYIELD_FROM_ISR(woken)` if a higher-priority task woke. Inside `pvr_gpu_service_interrupt`, serialization uses a per-GPU atomic spinlock (`s->irq_lock`) beneath local interrupt masking (`taskENTER_CRITICAL` in task context and `portSET_INTERRUPT_MASK_FROM_ISR` in ISR context), avoiding global symmetric multiprocessing (SMP) locks in interrupt context. Two paths exist.

- **Compute fast path.** When a raw compute queue has fast completions enabled, no render or Vulkan job is active, no context attachment is in progress, and the Firmware Command Control Buffer (FCCB) is empty (`events[0] == events[32]`), the ISR writes `1` to MIPS interrupt-clear register `0x8b0`, snapshots compute timelines, leaves SPI 95 enabled, and notifies waiting compute clients directly without waking the GPU service worker.
- **Event and graphics path.** Whenever firmware events are queued, a replay or Vulkan job is active (stamping IRQ arrival in `a733_gpu_render_interrupt`), a compute context is attaching, or the fast path is inactive, the ISR masks SPI 95 via `config.irq.mask` and queues one coalesced internal wake message (plus `vTaskNotifyGiveFromISR` in `SUNSTONE_A733_OS`) to the service worker. If the request queue is already full, existing queued messages still wake the worker while the mask stays latched.

The service worker keeps SPI 95 masked while running startup, compatibility checks, firmware event batches, or shutdown, and rearms it only after `pvr_gpu_control_poll` reports a drained event batch. If a batch hits its 4-event budget, SPI 95 stays masked and the worker steps again promptly. While idle and armed, the worker sleeps until an interrupt or client request arrives ([gpu-service.md](gpu-service.md), [owner waits](designs/gpu-owner-events.md)).

If `rearm` reports that a prior disable is still propagating (`0`), the worker retries up to `PVR_GPU_SERVICE_IRQ_REARM_ATTEMPTS` (`32`) times before latching `PVR_GPU_SERVICE_INTERRUPT`. Any mask or rearm failure retains all device ownership, stops further backend calls, and if `pvr_gpu_service_interrupt` cannot mask a live interrupt, `os_gpu_queue_irq` triggers board quiescence failure so an unmasked level interrupt cannot livelock the core.

## The GIC adapter performs bounded register operations

`drivers/gpu/gicv3_spi.c` manages one preconfigured SPI (`intid` from `32` through `1019`) against a 64 KiB-aligned GIC distributor (`GICD`) mapped as Device-nGnRnE memory. On the A733, GPU SPI 63 is INTID `95` on `GICD` `0x03400000` (separate from GPU dynamic voltage and frequency scaling, or DVFS, SPI 64), whereas QEMU `virt` places `GICD` at `0x08000000`. The adapter provides three bounded functions adapted from [Trusted Firmware-A GICv3](https://github.com/ARM-software/arm-trusted-firmware/blob/0892ad4db8f8f4c95775cc7d0505b6c12dda1f9e/drivers/arm/gic/v3/gicv3_main.c).

- **`gicv3_spi_mask`.** Writes the bit in `GICD_ICENABLER` (`0x180`) followed by `DSB SY`, returning immediately without polling `GICD_CTLR.RWP` in interrupt context.
- **`gicv3_spi_rearm`.** Checks `GICD_CTLR.RWP` (`bit 31` of offset `0`) once and returns `0` (pending) while set. Once clear, orders prior memory writes (`DSB SY`), sets `GICD_ISENABLER` (`0x100`), barriers again, and verifies readback. On a failed readback, it issues `gicv3_spi_mask` before returning `-1`.
- **`gicv3_spi_masked`.** Confirms full quiescence of the interrupt by checking `GICD_CTLR.RWP == 0`, `GICD_ISENABLER` clear, and `GICD_ISACTIVER` (`0x300`) clear so no handler on another core is still executing.

## Host emulator fixture and board evidence

The [QEMU fixture](../checks/pvr-gpu-irq.c) (`gpu-irq-model` target in `cmake/gpu-irq.cmake`) runs the lifecycle service's software firmware model with software-pended GIC INTID 95 routed to core 0 while the GPU worker runs on core 1. It verifies quiet armed idle (zero backend callbacks over 20 ticks), cross-core mask/wake serialization, full request queue handling, draining nine firmware events across 4-event batches, deferred rearm recovery, stale interrupts across epochs, rejected rearm, exceeding 32 deferred rearm attempts, and failed-enable readback cleanup on an unimplemented QEMU SPI. Build the target with CMake when inputs change (the standalone wrapper script was removed from the active suite, and its earlier run artifacts remain in `~/.cache/sunstoneos/evidence/gpu-irq-20261016/`).

```sh
cmake --build "$HOME/.cache/sunstoneos/build/gpu-irq" --target gpu-irq-model -j 4
```

On physical A733 hardware, INTID 95 drives every OS compute, replay, and Vulkan run, including IRQ-to-wait-return measurements (`3.417 µs` to `7.958 µs` median in [gpu.jsonl](evidence/gpu.jsonl)) and clean masked shutdown ([gpu-owner-events.jsonl](evidence/gpu-owner-events.jsonl)). Routing INTID 95 to core 6 for dedicated A76 graphics images remains listed under open work in [gpu-graphics.md](designs/gpu-graphics.md).
