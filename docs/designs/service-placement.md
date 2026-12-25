# Declared core placement for service cores, the elastic A55 pool and application cores

CPU0 runs the supervisor and takes interrupts for movable device owners.
Those owners normally share Cortex-A55 cores 1–5 with application tasks.
Applications can also use both Cortex-A76 cores. Each core has a local
scheduler timer. The [priority rules](scheduler-realtime.md) explain how
compute tasks can delay an owner on the same core.

## Placement terms

Each placement rule relies on seven categories of tasks and CPU masks.

- **Service task.** A task belonging to the kernel address space, created without an application tag. Examples include the microSD (SD) owner, the thermal service, and the radio owner.
- **Service mask.** The bitmask of cores where a lightweight OS task created without an explicit affinity may run (`A733_SMP_SERVICE_MASK`). It always includes core 0 and contains only Cortex-A55 cores (cores 0 to 5).
- **Elastic A55 pool.** Start with application cores 1–5 and exclude declared
  real-time cores. If the NPU is open or its direct queue is declared, the
  [pool](../../apps/os/elastic-pool.c) also excludes CPU1 when at least one
  other eligible core remains.
- **Movable service.** A service task whose synchronization with its interrupt service routine (ISR) holds across cores. Its interrupt stays statically routed to core 0 while the owner task runs on the service mask or in the elastic A55 pool.
- **Bound service.** A service task pinned to core 0 (because it relies on same-core interrupt exclusion or a core-0 contract) or pinned to `OS_NPU_CORE`.
- **Dedicated core.** An optional build-time reserved core (`A733_SMP_DEDICATED_MASK`), which is empty when `A733_SMP_ELASTIC_POOL` is enabled. Disabling the elastic pool dedicates core 5 to the radio owner for direct comparisons.
- **Application cores.** Every core outside the service mask and any dedicated cores.

## Placement rules

Six build-time and run-time rules govern where tasks and interrupts execute.

1. **Default task affinity.** `os_space_default_affinity` in [include/os_space.h](../../include/os_space.h) returns `A733_SMP_SERVICE_MASK` for a kernel-space task and `A733_SMP_APPLICATION_MASK` for an application task. `A733_SMP_APPLICATION_MASK` selects the Cortex-A55 cores outside the service and dedicated masks. Both constants are defined in [include/a733_smp_placement.h](../../include/a733_smp_placement.h).
2. **Build-time service mask validation.** `A733_SMP_SERVICE_MASK` defaults to core 0 alone (`0x1`). A build can change it through the CMake variable `SUNSTONE_SERVICE_MASK` ([cmake/service-mask.cmake](../../cmake/service-mask.cmake)), which defines the constant across all translation units. Preprocessor checks reject any mask that omits core 0, includes a core outside the Cortex-A55 cluster, or leaves zero Cortex-A55 cores for applications after subtracting dedicated cores.
3. **Static mask lifetime.** The service mask stays fixed for the lifetime of the image. No mechanism dynamically claims or releases service-mask cores at run time, keeping the scheduler admission path simple.
4. **Static interrupt routing.** Every device interrupt routes to one of its owner's allowed cores. A movable owner's interrupt stays on core 0, which every valid service mask includes, and the handler wakes the owner across cores. A bound owner's interrupt routes to the owner's pinned core.
5. **Elastic pool and radio placement.** In elastic pool mode (`A733_SMP_ELASTIC_POOL`, enabled by default in every `-DSUNSTONE_A733_OS=ON` build including `mimus`, `radio-scan`, `all-services`, and `latency`, unless `SUNSTONE_A733_BLUETOOTH_MEASURE=ON` or `SUNSTONE_A733_ELASTIC_POOL=OFF` is set), `A733_SMP_DEDICATED_MASK` is `0`. Interrupt ID (INTID) 194 (Wi-Fi radio) and INTID 35 (Bluetooth Universal Asynchronous Receiver-Transmitter, UART1) route statically to core 0. The heavy movable owners (`board-radio`, `board-usb2`, `os-video-decode`, `os-video-encode`, `os-g2d`, `os-deinterlace`, `os-ssh`, `ssh-settings`, and `os-python`) run on the elastic A55 pool tracked by [apps/os/elastic-pool.c](../../apps/os/elastic-pool.c). Opening the NPU removes core 1 (`OS_NPU_CORE`) from every tracked elastic owner, and closing the NPU restores core 1. An image that declares `ss_npu_queue_edges` excludes core 1 from boot. `a733_radio_events_begin` verifies INTID 194's route against `a733_radio_irq_core` and the running core against `a733_radio_owner_mask` (`A733_SMP_RADIO_OWNER_MASK`). Disabling `SUNSTONE_A733_ELASTIC_POOL` restores the pinned core-5 radio placement (`A733_SMP_NETWORK_CORE = 5u`), and `SUNSTONE_A733_RADIO_IRQ_ON_SERVICE_CORE` routes INTID 194 to core 0 while keeping that pinned core-5 owner. Both `os_radio_irq` and `os_bluetooth_irq` synchronize with their task-side mask and rearm paths across cores using `taskENTER_CRITICAL_FROM_ISR` and `taskENTER_CRITICAL`.

   Bluetooth runs inside `board-radio` ([apps/os/bluetooth.c](../../apps/os/bluetooth.c)). Its wake wait is measured from `os_bluetooth_irq` to `serve()` taking the interrupt (`ss_bluetooth_irq_wait` in the `all-services` result). On board port 3-1, `all-services` ran a modified Sub-Band Codec (mSBC) Hands-Free Profile (HFP) call (7.5 ms frame interval, 30 voice activations) while the Wi-Fi worker sent a 1,472-byte User Datagram Protocol (UDP) datagram to a host echo every 1 ms, around 12 Mbit/s each way. Across two runs with about 49,000 interrupts each during the call, 47% waited 8 to 32 µs, 48% waited 128 to 256 µs, about 0.3% waited over 0.5 ms, and about 10 per run waited 4 to 8 ms (longest 5.5 ms and 8.2 ms). Every connected call lost 1 to 7 of its 24,000 frames on both the elastic placement and the pinned core-5 placement, and the largest frame gaps (45 to 190 ms) were an order of magnitude longer than any owner wait. UART1's automatic Request to Send and Clear to Send (RTS/CTS) flow control holds bytes in the controller during an owner wait, preventing data loss. Because a separate Bluetooth task would not remove any measured frame loss, Bluetooth remains inside `board-radio`. This test used 12 Mbit/s UDP, whereas 250 Mbit/s Transmission Control Protocol (TCP) has not yet been measured alongside a call (though `board-radio` passes during 250 Mbit/s TCP average 17 to 25 µs). Two of seven loaded runs failed to connect the call (one on each placement), which remains an open defect independent of placement.
6. **Application cores and Cortex-A76 admission.** Applications receive every core outside the service and dedicated masks, and the real-time wake bar evaluates those cores. An application task created without an explicit affinity runs on the Cortex-A55 application cores (cores 1 to 5 by default, or cores 1 to 4 when core 5 is dedicated to the radio). The Cortex-A76 cores (cores 6 and 7) are application cores reserved for no OS service, and only explicit affinity masks place tasks there. Entering through the USB boot ROM mode (FEL) may leave the Cortex-A76 cluster (CPU-B) at an operating point set by an earlier image, and the CPU clock owner (`os_cpu_admit` in [apps/os/cpu.c](../../apps/os/cpu.c)) transitions either cluster from any decodable clock source to an approved operating point.

## Every service task and where it may run

The table below inventories the OS image tasks from [apps/os/main.c](../../apps/os/main.c), the `apps/os` services, and the drivers they start. Interrupt routes come from `a733_irq_routes` in [apps/os/image-tables.c](../../apps/os/image-tables.c), which Exception Level 3 (EL3) boot code writes once into the Generic Interrupt Controller Distributor router registers (`GICD_IROUTER`) via `a733_irq_table_route` in [platform/a733-smp-cached/irq_table.c](../../platform/a733-smp-cached/irq_table.c). Every entry uses targeted routing (`Interrupt_Routing_Mode` 0). Nothing modifies a route while the scheduler runs, except the CPU return path, which restores the boot value. If an interrupt arrives on a core other than its table entry's core, `a733_irq_table_dispatch` and `platform_irq_dispatch` in [apps/os/platform.c](../../apps/os/platform.c) halt the board with status 4.

The handler-exclusion column states how the owner task and its ISR avoid data races on shared state. An owner can move off its interrupt's core only when exclusion holds across cores, using either the kernel critical section on both sides (`taskENTER_CRITICAL` in the task and `taskENTER_CRITICAL_FROM_ISR` in the ISR) or atomic operations paired with a Generic Interrupt Controller (GIC) distributor mask. Masking interrupts locally on one core excludes a handler only when both run on that same core.

| Task | Affinity today | Wake source | Route | Checks asserting route or core | Handler exclusion | Class |
| --- | --- | --- | --- | --- | --- | --- |
| `board-pmic` | Core 0, explicit ([apps/os/main.c](../../apps/os/main.c)) | Owner request notifications and a 500 ms idle deadline | None | `checks/qemu-os-boot.py`, `checks/power-domains-tree.py` | No handler | Core 0 |
| `board-usb0` | Core 0, explicit ([apps/os/main.c](../../apps/os/main.c)) | INTID 188 handler, notifications, and deadlines ([apps/os/usb0-wait.h](../../apps/os/usb0-wait.h)) | 188 to core 0 | `checks/service-placement.py` | Owner rearms only after its handler returns on the same core, with kernel critical sections on both sides | Core 0 (bound to handler core) |
| `board-typec`, `board-power` | Core 0, explicit ([apps/os/main.c](../../apps/os/main.c)) | INTID 230 handler (pin PL9, FUSB302 interrupt), notifications, and deadlines ([apps/os/typec-wait.h](../../apps/os/typec-wait.h)) | 230 to core 0 | `checks/service-placement.py` | Provider rearms only after its handler returns on the same core, with kernel critical sections on both sides | Core 0 (bound to handler core) |
| `board-radio`, `board-net` (radio client) | Owner uses elastic A55 pool (`os_elastic_affinity()`, tracked) when `A733_SMP_ELASTIC_POOL` is enabled, or `1u << A733_SMP_NETWORK_CORE` otherwise. Client `board-net` (priority 2) uses `a733_rt_effective_app_mask()` | INTID 194 (Wi-Fi) and INTID 35 (Bluetooth UART1) handlers, plus Host Controller Interface (HCI) deadlines | 194 to `A733_SMP_RADIO_IRQ_CORE` and 35 to `A733_SMP_BLUETOOTH_IRQ_CORE` (both core 0 in elastic mode) | `a733_radio_events_begin` checks route and running core. `checks/event-misc-sdio.py`, `checks/service-placement.py`, and `checks/event-misc-radio-wiring.py` verify placements | Kernel critical sections on both sides across cores for both radio and Bluetooth (`os_bluetooth_irq` and `serve()`), plus `gicv3_spi_masked` on close | Elastic A55 pool (default) or dedicated core 5 |
| `board-usb2` (USB2 and eXtensible Host Controller Interface, xHCI) | Elastic A55 pool (`os_elastic_affinity()`, tracked in [apps/os/main.c](../../apps/os/main.c)) | INTID 187 handler | 187 to core 0 | `checks/service-placement.py` | Kernel critical sections on both sides | Elastic A55 pool (movable) |
| `board-watchdog` (the supervisor) | Core 0, explicit ([apps/os/main.c](../../apps/os/main.c)) | Precise deadline | None | `os_cpu_return_enter` in [apps/os/cpu-return.c](../../apps/os/cpu-return.c) fails with `0x73f` off core 0 | None | Core 0 |
| `os-thermal` | Default service mask | INTID 71 handler and precise deadline | 71 to core 0 | `checks/qemu-os-boot.py` verifies `thermal_cores == '1'` on default builds | Kernel critical sections on both sides | Movable |
| `sd-owner` | Default service mask | INTID 193 handler and requests | 193 to core 0 | `checks/event-sd.py` checks route text. `checks/qemu-os-boot.py` verifies `sdowner_cores == '1'` on default builds | Atomics and write-one-to-clear status. Before reconfiguring the controller, the owner waits until INTID 193 is masked and inactive | Movable |
| `os-rtc` | Core 0, explicit (`os_rtc_start`) | INTID 228 handler and precise deadline | 228 to core 0 | `checks/service-placement.py` | Atomics and distributor mask | Core 0 |
| `os-i2c` | Core 0, explicit (`os_i2c_start`) | Requests (the handler wakes the application directly) | 43 to 46 and 237 to core 0 | `checks/service-placement.py` | Same core only | Core 0 |
| `os-serial` | Core 0, explicit (`os_serial_start`) | Requests (the handler wakes the application directly) | 36 to 40, 233, and 234 to core 0 | `checks/service-placement.py`, `checks/serial-loopback.py` | Same core only | Core 0 |
| `os-hio` (header General-Purpose Input/Output, GPIO) | Core 0, explicit (`os_hio_start`) | INTID 105 handler (GPIOD bank) and requests | 105 to core 0 | `checks/service-placement.py` | Atomics and handler-acknowledged status register | Core 0 |
| `os-adc` (GPADC0) | Core 0, explicit (`os_adc_start`) | INTID 70 handler and requests | 70 to core 0 | `checks/service-placement.py` | Atomics, placed with its interrupt route | Core 0 |
| `os-spi` (SPI3) | Core 0, explicit (`os_spi_start`) | INTID 59 handler and requests | 59 to core 0 | `checks/service-placement.py` | Same core only (timeout stop inside critical section) | Core 0 |
| `os-pcie` (PCI Express, PCIe) | Core 0, explicit (`os_pcie_launch`) | INTID 184 handler (legacy INTx) and requests | 184 to core 0 | `checks/service-placement.py` | Live flag and mask set by owner, status acknowledged by handler, placed with its route | Core 0 |
| `os-camera` (Camera Serial Interface, CSI) | Core 0, explicit (`os_camera_launch`) | INTID 149 (DMA0), INTID 54 (TWI11), and INTID 52 (TWI9) handlers | 149, 54, and 52 to core 0 | `checks/service-placement.py` | Same core only for frame slots in critical section, sensor bus owned between transfers | Core 0 |
| `os-display` (Timing Controller, TCON TV0) | Core 0, explicit (`os_display_launch`) | INTID 89 handler (vertical blank) and requests | 89 to core 0 | `checks/service-placement.py` | Same core only (both owner and handler write the interrupt register) | Core 0 |
| `os-g2d` (2D graphics engine) | Elastic A55 pool (`os_elastic_affinity()`, tracked) | INTID 83 handler and precise deadline | 83 to core 0 | `checks/service-placement.py` | Atomics, plus kernel critical section around handler and owner timeout disarm so a core-0 handler cannot access the engine after close | Elastic A55 pool (movable) |
| `os-deinterlace` | Elastic A55 pool (`os_elastic_affinity()`, tracked) | INTID 84 handler and precise deadline | 84 to core 0 | `checks/service-placement.py`, `checks/deinterlace-service.py` | Atomics and distributor mask. `release()` disables INTID 84 and drains any active core-0 handler before resetting or gating clocks | Elastic A55 pool (movable) |
| `os-video-decode` | Elastic A55 pool (`os_elastic_affinity()`, tracked) | INTID 81 handler | 81 to core 0 | `checks/service-placement.py` | Atomics and distributor mask, woken across cores | Elastic A55 pool (movable) |
| `os-video-encode` | Elastic A55 pool (`os_elastic_affinity()`, tracked) | INTID 80 handler | 80 to core 0 | `checks/service-placement.py` | Atomics and distributor mask, woken across cores | Elastic A55 pool (movable) |
| `os-ssh`, `ssh-settings`, `os-python` | Elastic A55 pool (`os_elastic_affinity()`, tracked) | Socket or pipe notifications | None | None | No hardware interrupt | Elastic A55 pool (movable) |
| `os-ce` (Crypto Engine) | Core 0, explicit (`os_ce_start`, `1u << A733_SMP_SERVICE_CORE`) | INTID 200 handler, requests, and True Random Number Generator (TRNG) refill | 200 to core 0 | `apps/os/ce.c` checks `portGET_CORE_ID()` against INTID 200's route. `checks/service-placement.py` | Kernel critical sections on both sides | Core 0 |
| `os-dma` (Direct Memory Access, DMA0) | Core 0, explicit (`os_dma_start`, `1u << A733_SMP_SERVICE_CORE`) | INTID 143 handler, DMA0 channel 0 (I2S0 audio) and channel 1 (RAM copy) requests | 143 to core 0 | `apps/os/dma.c` checks `portGET_CORE_ID()` against INTID 143's route. `checks/service-placement.py` | Kernel critical sections on both sides | Core 0 |
| `os-npu-boot`, `os-npu-app`, `npu-service`, `npu-power` | `1u << OS_NPU_CORE` (core 1) | INTID 97 handler and direct queue producer | 97 to `OS_NPU_CORE` | `os_npu_irq_bind`, callback core assertions, `npu_service.c`, `npu_runtime_queue.c`, and `checks/latency-npu.py` | Same core only (the queue lock masks local interrupts with `msr daifset`, and the queue sets `SCTLR_EL1.UCI` on that core) | Bound to `OS_NPU_CORE` |
| `gpu-service` (Graphics Processing Unit, GPU) | Core 0 (`os_gpu_queue_start(A733_SMP_SERVICE_CORE)`) | INTID 95 handler | 95 to core 0 | `os_gpu_queue_start_entry` rejects any route to another core. `checks/service-placement.py` | Cross-core safe queue send and notification | Core 0 |
| `os-cpu-return` terminals | `1u << c` for each core `c` | Supervisor notifications | None | `os_cpu_return_terminal` in [apps/os/cpu-return.c](../../apps/os/cpu-return.c) fails with `0x737` off its core | Per-core by design | Bound to each core |

`configUSE_TIMERS` is 0, so FreeRTOS creates no timer-service task, and each core's idle task is pinned to that core. By default in native OS builds (`SUNSTONE_CPU0_ONESHOT=1` in [cmake/sunstone-os-core.cmake](../../cmake/sunstone-os-core.cmake) and [apps/os/platform.c](../../apps/os/platform.c)), all eight cores use one-shot Private Peripheral Interrupt 30 (PPI 30) timers armed for each core's earliest deadline or time slice. Control-interrupt builds and selected measurement builds retain a periodic 1 kHz PPI 30 tick on core 0 plus core 0's separate virtual timer compare (PPI 27) for precise deadlines.

The NPU owners stay on `OS_NPU_CORE` (`apps/os/npu.h`) even when an application pins a task there. The direct queue requires its producer, its local interrupt mask lock, and its `SCTLR_EL1.UCI` setting to share one core with INTID 97. The GPU service and INTID 95 remain on core 0 in every image so GPU interrupt work stays off cores 1 to 7, at the cost of one cross-core wake per completion for clients on other cores.

## What stays on core 0, and why

Six categories of work stay on core 0 by design.

- **Core 0 timer handling.** `platform_tick_setup` asserts that core-0 timer initialization runs on core 0. Once the counter epoch is published, every core reads time directly from the architectural counter (`ssKernelNow` in [kernel/scheduler/freertos.c](../../kernel/scheduler/freertos.c)), core 0 services only its own deadlines (`ssKernelTick` or local one-shot expiry), each secondary core arms its own timer (`ssKernelLocalArm`), and precise waits on cores 1 to 7 expire on the waiting core (`ss_kernel_own_deadlines` in [runtime/deadline.c](../../runtime/deadline.c)). Because timeouts expire on the core running the task, no global timekeeping load moves with a service. During a 250 Mbit/s download with periodic ticks enabled, the tick took 1.9 ms of core 0 over 2.9 s (0.07%), and core 0's precise-deadline compare took 0.7 ms.
- **The supervisor.** [CPU return](../../apps/os/cpu-return.c) wakes stop
  terminals on cores 1–7. The supervisor on CPU0 waits until they park or
  the deadline expires, records unparked cores and requests the EL3 exit.
- **The board power and USB0 services.** `board-usb0`, `board-typec`, and `board-power` wait for INTID 188, INTID 230, and provider deadlines while sharing core 0 with their handlers. The standalone board image still polls for Type-C and power. `board-pmic` also stays on core 0. Radio builds place `board-radio` on the elastic pool by default or on dedicated core 5 when `SUNSTONE_A733_ELASTIC_POOL=OFF`, while its client `board-net` runs on Cortex-A55 application cores ([network-task.md](../network-task.md)).
- **The Real-Time Clock (RTC) owner.** No technical constraint binds `os-rtc` to core 0, but alarms are rare enough that moving it yields no measurable benefit.
- **Same-core peripheral owners.** `os-i2c`, `os-serial`, `os-spi`, `os-camera`, and `os-display` rely on same-core interrupt exclusion, and `os-i2c` and `os-serial` handlers wake waiting application tasks directly. Moving them would require a cross-core lock shared between task and handler on every transfer.
- **Device interrupts of movable owners.** Routing movable-owner interrupts to core 0 keeps interrupt masking time and cache footprint off application cores, because core 0 is always part of the service mask.

## Interrupts stay routed to core 0 while a moved owner takes a cross-core wake

A movable owner's interrupt stays statically routed to core 0, and its ISR wakes the owner on whichever core it occupies through standard notification publication and a Software-Generated Interrupt (SGI). Dynamically rerouting an interrupt whenever its owner migrates would require a writable route table, run-time `GICD_IROUTER` writes, and a mask-drain-reroute handshake on every migration. That complexity would save only about 1 µs per interrupt on devices whose interrupt rates represent less than 1% of one core.

**Measured cross-core wake cost.** Stage 3 timed the SD loader's wake from the ISR's notification to the loader running. The mean wake time was 3.97 µs with the loader on core 0 and 5.91 µs with the loader on core 4, a difference of about 2 µs. Summing separately measured components predicted 0.8 to 1.1 µs plus the exit from Wait For Interrupt (WFI) idle sleep.

- **SGI write and barrier.** Median 454 cycles (evidence entry `1794502169612799798-8aea3851`).
- **Release to CPUs 2 to 7.** Average 258 to 262 cycles, maximum 366 cycles (`1794642926946693792-c3a22eb5` and `1794644716545175948-2ce0b5a1`).
- **Owner service pass.** Median 959 to 1,279 cycles, plus exception entry and exit.
- **WFI exit when the target core is idle.** Unmeasured separately.

Those components total roughly 1,500 to 2,000 cycles (0.8 to 1.1 µs at 1794 MHz) before WFI exit. At the SD card rate of 300 to 390 interrupts per second (4,615 interrupts while reading 512 MiB), an extra 2 µs per interrupt consumes under 0.1% of one core.

### Requirements for an owner to move

Four invariants must hold before a service owner can run off its interrupt's core.

1. The ISR wakes the owner using a task notification or another cross-core kernel synchronization object.
2. The owner and ISR exclude each other across cores using kernel critical sections on both sides, atomic operations, or GIC distributor masking (`gicv3_spi_mask` and `gicv3_spi_rearm`) paired with a check that the interrupt is no longer active.
3. The owner never relies on `portGET_CORE_ID()` for correctness.
4. The owner relies on no per-core register state such as `SCTLR_EL1.UCI` or a core-local hardware timer.

## Stages

The placement architecture was built and evaluated across four stages.

### Stage 1, the service mask with default placement (implemented)

- **Implementation.** [include/a733_smp_placement.h](../../include/a733_smp_placement.h) defines `A733_SMP_SERVICE_MASK` and its compile-time validity checks. `os_space_default_affinity` returns `A733_SMP_SERVICE_MASK` for kernel-space tasks. [cmake/service-mask.cmake](../../cmake/service-mask.cmake) exposes the `SUNSTONE_SERVICE_MASK` cache variable (empty by default).
- **Host checks.** `checks/os-space-create.py` compiles its host test under three configurations and checks both default affinities: core 0 for services and cores 1 to 5 for applications by default, cores 0 to 4 for services and core 5 for applications when spread, and core 0 for services with cores 1 to 4 for applications when core 5 is dedicated to the radio. Compilation must fail for a mask missing core 0, a mask including a Cortex-A76 core, cores 0 to 5 (leaving no Cortex-A55 core for applications), cores 0 to 4 with core 5 dedicated, a dedicated Cortex-A76 core, or a dedicated core overlapping the service mask. Default OS builds preserve the existing scheduler behavior, and `checks/qemu-os-boot.py` still observes `thermal_cores == '1'` and `sdowner_cores == '1'`.

### Stage 2, movable owners made safe off core 0 (implemented)

- **Implementation.** Movable owners (`os-g2d`, `os-deinterlace`, `os-video-decode`, `os-video-encode`, `board-usb2`, `board-radio`, `os-ssh`, `ssh-settings`, and `os-python`) moved to the service mask or elastic A55 pool, while core-0-bound board tasks in [apps/os/main.c](../../apps/os/main.c) (`board-watchdog`, `board-pmic`, `board-usb0`, `board-typec`, and `board-power`) pin explicitly to core 0. Cross-core exclusion was added where needed, with the G2D handler and owner timeout disarm sharing the kernel critical section, `os-deinterlace` draining INTID 84 before gating clocks, and `sd-owner` waiting for INTID 193 to read both masked and inactive before reconfiguring the controller.
- **Route-versus-owner check (`checks/service-placement.py`).** This check inspects `a733_irq_routes` across 12 linked OS images (`ret-g2d`, `ret-vdec`, `ret-venc`, `ret-rtc`, `ret-serial`, `card-profile`, `ret-gpu`, `ret-npu-load`, `os-deadline-owners`, `ret-radio-scan`, `ret-rtc-spread`, and `ret-serial-spread`) and classifies every handler into `movable`, `core0`, `radio`, or `device`. Movable and core-0 handlers must route to core 0, and every core-0 owner with a checked start function must pass core 0 alone (`0x1`) as its creation affinity, verified on images built with a spread service mask (`0xf` over cores 0 to 3, leaving core 4 for applications and core 5 for dedicated radio builds). Any unclassed handler, misrouted interrupt, or widened core-0 owner affinity fails the check, and four built-in negative cases verify those rejections.
- **QEMU verification.** `checks/qemu-os-boot.py` builds the storage-write image with the service mask spread across cores 0 to 4. In the first run, `sd-owner` and `os-thermal` receive that mask and storage write enable succeeds. Because least-load placement left `sd-owner` on core 0, a second run pins both services to cores 1 to 4 at startup so `sd-owner` serves application storage calls from a secondary core. Because QEMU lacks A733 interrupt controllers for these peripherals, QEMU verifies task-side execution off core 0 while Stage 3 verifies physical cross-core interrupt wakes.
- **Emulated G2D verification.** `checks/os-g2d-operation.py` executes the linked G2D handler and owner with a modeled kernel critical section and asserts balanced enter and exit pairs on every path.

### Stage 3: the board measurement shows no gain from spreading

Each configuration ran once on board port 3-3 at CPU-L 1794 MHz, CPU-B 2002 MHz, and DRAM 2040 MHz. The control used the default service mask (`0x1`), and the candidate spread the service mask to cores 0, 4, and 5 (`0x31`), the Cortex-A55 cores left free by the measured images. Records live in [docs/evidence/service-placement.jsonl](../evidence/service-placement.jsonl). Two measurements supported this comparison.

- The latency diagnostic samples every busy-phase release on core 0 regardless of which task it preempts (`admitted` in `apps/latency/workload.c`).
- The read-only large-region loader records every SD interrupt wait, from ISR notification to loader execution, in 0.5 µs bins (`struct ss_storage_owner_stats` in `include/sunstone_storage.h`).

**Core 0, NPU throughput, and the cores 1 to 7 wake bar.** Measured on the `ret-latency-npu` image with NPU jobs on core 0, where spreading moved only `os-thermal` (onto core 5) while NPU owners, INTID 97, and the producer remained on core 0.

| Figure | Control (mask 0x1) | Candidate (mask 0x31) |
| --- | --- | --- |
| Core 0 busy wake, maximum with NPU jobs | 41.92 µs | 44.50 µs |
| Core 0 busy wake, maximum without NPU jobs | 60.50 µs (wake 0), 34.00 µs otherwise | 44.67 µs (wake 0), 31.25 µs otherwise |
| Core 0 busy wake, mean per sub-phase | 20.8 to 28.3 µs | 19.2 to 28.6 µs |
| NPU jobs/s alone | 141,557 | 141,821 (+0.19%) |
| NPU jobs/s beside streams on cores 4 to 7 | 77,113 | 78,973 (+2.4%) |
| Busy-wake maximum, cores 1, 2, 3, 6, 7 | 17.46, 15.79, 15.75, 27.62, 22.50 µs | 13.62, 14.08, 12.96, 22.83, 23.08 µs |
| Busy-wake maximum, cores 4 and 5 (unjudged) | 42.21, 72.17 µs | 37.29, 52.00 µs |

Core 0 means agreed within 0.4 µs in every sub-phase. Excluding the cold-cache first busy wake, core 0 maxima stayed within 3 µs across both masks. NPU throughput alone shifted by 0.19% (within the predicted 0.5%), and its 2.4% difference beside streams fell inside the 3% variation between sub-phases of the candidate run itself. Cores 1 to 3, 6, and 7 each met the control plus 1 µs allowance.

**SD read throughput and wake latency.** Measured on the large-region loader reading a 512 MiB card file, with the candidate running the loader on core 4 while INTID 193 stayed on core 0.

| Figure | Control (loader on core 0) | Candidate (loader on core 4) |
| --- | --- | --- |
| Load time for 512 MiB | 15.311 s (35.1 MB/s) | 14.669 s (36.6 MB/s) |
| SD interrupts (all on core 0) | 4,615 | 4,615 |
| SD wake mean, p50 bin, p99 bin, maximum | 3.97, 4.5, 4.5, 41.4 µs | 5.91, 6.0, 6.5, 7.25 µs |
| Loader awake time | 2.855 s | 2.834 s |

The cross-core wake added 1.94 µs on average, within the predicted 0.5 to 2 µs, while the maximum wake dropped from 41.4 µs to 7.25 µs. The 4.2% faster load time (0.63 s) came from card transfer variance, as loader awake time matched in both runs and total wake time differed by only about 9 ms. The same image class finished in 11.81 s on the same board on 2026-11-12, showing card variation exceeds the 0.63 s gap. USB throughput remained unmeasured because port 3-3 had no active USB data device attached.

**Conclusion.** Spreading lightweight services off core 0 gives no measurable benefit. Core 0's busy-wake difference appeared only on the cold first wake, and neither NPU nor SD throughput depends on moving lightweight services. The default service mask therefore remains core 0 alone (`0x1`), while `-DSUNSTONE_SERVICE_MASK=0x31u` remains available for future workloads that load core 0 with movable services.

### Stage 4, a dedicated core for the network owner (implemented as fallback to elastic pool)

**Core 0 load under heavy networking.** During a 250 Mbit/s internet download with `board-radio` on core 0 (run `1796889290263275647-7e3e0a8e`, matching a second run within 0.7 percentage points), the 2.92 s download phase spent core 0 time as shown below.

| Work on core 0 | Time | Share |
| --- | --- | --- |
| Radio owner (`board-radio`) | 1,296 ms | 44.4% |
| INTID 194, radio interrupt (4,837 interrupts) | 8.6 ms | 0.3% |
| SGI 0, cross-core wakes (9,679 interrupts) | 4.7 ms | 0.2% |
| Thermal service (`os-thermal`) | 5.7 ms | 0.2% |
| Periodic tick (2,923 ticks) | 1.9 ms | 0.07% |
| Supervisor and core-0 precise-deadline compare | 2.0 ms | 0.07% |
| Idle | 1,604 ms | 54.9% |

Every service other than the radio owner, combined with ticks and interrupts, used under 0.5% of core 0. Moving only the heavy network owner frees core 0 without scattering lightweight services.

- **Implementation.** `A733_SMP_NETWORK_CORE` names the dedicated network core (core 5) and `A733_SMP_DEDICATED_MASK` holds dedicated cores when `SUNSTONE_A733_ELASTIC_POOL=OFF`. `a733_radio_events_begin` reads INTID 194's route from `GICD_IROUTER`, rejects untargeted or mismatched routes, and records the route's core. `A733_SMP_APPLICATION_MASK` excludes both the service mask and dedicated cores. [apps/os/core_load.c](../../apps/os/core_load.c) publishes core 0's per-task and per-interrupt totals under a sequence count so the network owner can read core 0's load report from another core.
- **Host checks.** `checks/os-space-create.py`, `checks/service-placement.py` (rejecting any INTID 194 route other than core 0 or core 5), `checks/event-misc-sdio.py`, and `checks/event-misc-radio-wiring.py`.
- **Board measurement.** Two images built from the same revision (owner on core 0 versus dedicated core 5) ran twice each in alternating order on port 3-1 at approved operating points, downloading 90,000,000 bytes over the internet. Evidence entries `1796889290263275647-7e3e0a8e`, `1796889328999417524-9b9bb7c8`, `1796889427023944988-54cec735`, and `1796889468258010302-f1d435ba` in [docs/evidence/service-placement.jsonl](../evidence/service-placement.jsonl) record these four runs.

| Figure | Owner on core 0, run 1 | Owner on core 0, run 2 | Owner on core 5, run 1 | Owner on core 5, run 2 |
| --- | --- | --- | --- | --- |
| Core 0 busy in download phase | 45.1% | 45.8% | 0.2% | 0.2% |
| INTID 194 and SGI 0 on core 0 | 4,837 and 9,679 | 4,997 and 10,010 | 0 and 247 | 0 and 296 |
| Download time and rate | 2.874 s, 250.5 Mbit/s | 2.871 s, 250.8 Mbit/s | 2.476 s, 290.8 Mbit/s | 2.798 s, 257.3 Mbit/s |
| Owner running share of phase | 40.3% | 40.7% | 45.6% | 38.7% |
| Owner time per pass | 118.7 µs | 116.9 µs | 117.4 µs | 116.2 µs |
| Owner waiting for frames from chip | 827 ms | 671 ms | 454 ms | 871 ms |

Core 0 busy time dropped from 45% to 0.2% (thermal service and tick alone), matching the prediction of under 1%, while owner work per pass stayed unchanged on core 5 (an identical Cortex-A55 core at the same frequency). Both core-5 runs finished faster than both core-0 runs, though the difference tracked time spent waiting on network frames from the chip and did not reflect CPU speed. Two runs per configuration confirm that moving the owner did not reduce throughput. A follow-up run after unifying on the single network task repeated the result (core 0 at 0.2% busy over a 3.085 s download, entry `1796892115556847192-9d93cc82`).

### Run-time service evacuation by pinning (not built)

Because Stage 3 showed no gain from spreading lightweight services, SunstoneOS does not implement dynamic core evacuation when an application pins a task with standard FreeRTOS Symmetric Multiprocessing (SMP) affinity calls. Removing a core from the service mask at run time would require a separate scheduler admission design, because `os_task_create_static_affinity_set` may block during construction whereas task publication to its owner runs with interrupts masked ([kernel/scheduler/freertos.c](../../kernel/scheduler/freertos.c)). Any wait for services to vacate a core would have to finish before masked publication.
