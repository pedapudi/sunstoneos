# OS services on a build-time set of A55 cores

Status: **design for review; stages 1 and 2 implemented.** An OS service task created without an explicit affinity runs on the
cores of one build-time service mask. The default mask is core 0 alone, which is the placement of every image today.
Later stages make the movable services safe off core 0 and measure on the board whether a wider mask helps. Run-time
reservation of cores by pinning comes after that, and only if the board measurement shows that spreading services pays.

Terms used throughout:

- **Service task.** A task of the kernel's address space: a task created with no application tag, such as the SD owner,
  the thermal service or the radio owner.
- **Service mask.** The cores on which a service task created without an affinity may run. It always contains core 0
  and only A55 cores (0 to 5).
- **Movable service.** A service task that can run on any core of the service mask once stage 2 has made it safe there.
- **Bound service.** A service task with an explicit affinity that the service mask never changes.

## The rule

1. `os_space_default_affinity` ([os_space.h](../../include/os_space.h)) returns `A733_SMP_SERVICE_MASK` for a task of
   the kernel's table and `A733_SMP_A55_MASK` for an application's task. Both constants are in
   [a733_smp_placement.h](../../include/a733_smp_placement.h).
2. `A733_SMP_SERVICE_MASK` defaults to core 0 alone. A build sets another mask with the CMake variable
   `SUNSTONE_SERVICE_MASK`, which defines the constant for every source of the build. The preprocessor refuses a mask
   without core 0 or with a core outside the A55 cluster.
3. The mask is fixed for the life of an image. Nothing claims or releases a core at run time, and the scheduler is
   unchanged.
4. A device interrupt's route is one of its owner's allowed cores. A movable owner's interrupt stays on core 0, which
   every service mask contains, and the handler wakes the owner across cores. A bound owner's interrupt is routed to
   the owner's core.

## Every service task and where it may run

The table covers the tasks of the OS image: `apps/board/main.c` as patched by
[main.patch](../../apps/os/main.patch), the `apps/os` services and the drivers they start. Routes come from
the table that `tools/sunstone-manifest.py` generates, which EL3 boot code writes once into `GICD_IROUTER`
(`a733_irq_table_route`, [irq_table.c](../../platform/a733-smp-cached/irq_table.c)). Every route is targeted
(`Interrupt_Routing_Mode` 0). Nothing rewrites a route while the scheduler runs, except the CPU return, which restores
the boot value. An interrupt delivered to a core other than its table entry's core stops the board with status 4
(`a733_irq_table_dispatch` and `platform.c:220`).

The handler-exclusion column states how the owner and its interrupt handler keep each other out of shared state. An
owner can move only if that exclusion holds across cores: the kernel critical section on both sides
(`taskENTER_CRITICAL` in the owner, `taskENTER_CRITICAL_FROM_ISR` in the handler), or atomics with a distributor mask.
A local interrupt mask excludes a handler only on its own core.

| Task | Affinity today | Wake source | Route | Checks that assert route or core | Handler exclusion | Class |
| --- | --- | --- | --- | --- | --- | --- |
| `board-pmic` | core 0, explicit (`apps/board/main.c:410`) | polls every tick | none | `checks/qemu-os-boot.py:608-611`, `checks/power-domains-tree.py:100-105` pin the source text | no handler | core 0: tick poller |
| `board-usb0` | core 0 (`main.patch`) | INTID 188 handler, notifications and deadlines (`apps/os/usb0-wait.h`) | 188 to core 0 | `checks/service-placement.py` | the owner rearms only after its handler returned on the same core; kernel critical section on both sides | core 0: bound to its handler's core |
| `board-typec`, `board-power` | core 0 (`main.patch`) | INTID 230 handler (PL9, the FUSB302 INT_N), notifications and deadlines (`apps/os/typec-wait.h`) | 230 to core 0 | `checks/service-placement.py` | the provider rearms only after its handler returned on the same core; kernel critical section on both sides | core 0: bound to its handler's core |
| `board-radio`, `board-net` (radio client) | core 0: explicit for the owner in IRQ images (`main.patch:299`), default for the client | poll every tick (`apps/board/main.c:166-211`); INTID 194 handler in IRQ images | 194 to core 0 | `a733_radio_events_begin` requires `portGET_CORE_ID()==0` (`a733_radio_events.c:35`); `checks/event-misc-radio-wiring.py:46-47` pins the text | kernel critical section on both sides | core 0: tick pollers |
| the TCP/IP task | default | network events | none | none | none | movable |
| `board-usb2` (USB2 and xHCI host) | core 0, explicit in IRQ images (`apps/board/main.c:413`) | INTID 187 handler | 187 to core 0 | none | kernel critical section on both sides | movable |
| `board-watchdog` (the supervisor) | core 0, explicit (`main.patch:296`) | precise deadline | none | `cpu-return.c:324` fails with `0x73f` off core 0 | none | core 0 |
| `os-thermal` | default | INTID 71 handler; precise deadline | 71 to core 0 | `checks/qemu-os-boot.py:872-877,1313-1314` require `thermal_cores=='1'` | kernel critical section on both sides | movable |
| `sd-owner` | default | INTID 193 handler; requests | 193 to core 0 | `checks/event-sd.py:240` pins the route text; `checks/qemu-os-boot.py:1313` requires `sdowner_cores=='1'` | atomics and write-one-to-clear status; before it reconfigures the controller, the owner waits until INTID 193 is masked and inactive, so no handler is still running on core 0 | movable |
| `large-load` | the service mask (`large_load.c:177`) | notifications from the SD owner | none | none | none | movable |
| `os-rtc` | core 0, explicit (`rtc.c:315`) | INTID 228 handler; precise deadline | 228 to core 0 | none | atomics and a distributor mask | core 0 |
| `os-i2c` | core 0, explicit (`i2c.c:474`) | requests; the handler wakes the application directly | 43-46 and 237 to core 0 | none | **same core only** (`i2c.c:376,401`) | core 0 |
| `os-serial` | core 0, explicit (`serial.c:580`) | requests; the handler wakes the application directly | one per port, to core 0 | `checks/serial-loopback.py:55` pins the route text | **same core only** (`serial.c:207-224,307`) | core 0 |
| `os-g2d` | the service mask (`g2d.c:847`) | INTID 83 handler; precise deadline | 83 to core 0 | none | atomics; the handler runs in the kernel critical section, and so does the owner's timeout disarm, so a handler on core 0 cannot write the engine after the owner has gone on to close it | movable |
| `os-video-decode` | core 4, explicit (`video_decode.c:47,694`) | INTID 81 handler | 81 to core 0 | none | atomics and a distributor mask; already woken across cores | movable; stays on core 4 |
| `os-audio`, `dma-boot`, `dma-service` | default, and the service mask through the DMA owner's configuration (`dma.c:129`, `audio.c:485`) | notifications; INTID 143 handler | 143 to core 0 | `dma_service.c:579` requires a nonempty mask | kernel critical section on both sides | movable |
| `os-headset`, `bluetooth` | default | INTID 35 handler | 35 to core 0 | `configASSERT` of the binding (`headset.c:129`) | kernel critical section on both sides | movable |
| `os-npu-boot`, `os-npu-app`, `npu-service`, `npu-power` | `1 << OS_NPU_CORE` (core 1) | INTID 97 handler; the direct queue's producer | 97 to `OS_NPU_CORE` | `os_npu_irq_bind` (`npu_irq.c:145`), the callbacks' core test (`npu_irq.c:48-53`), `npu_service.c:1313`, `npu_runtime_queue.c:290`, `checks/latency-npu.py:180-189` | **same core only:** the queue lock is `msr daifset` (`npu_runtime_queue.c:36-42`), and the queue sets `SCTLR_EL1.UCI` on that core | bound to the application's grant core |
| `gpu-service` | `1 << grant->main_core` | INTID 95 handler | 95 to the grant's main core | `gpu.c:693-695` refuses a route core that differs from the grant's main core | the queue send and notification are cross-core safe | bound to a fixed route core (see below) |
| `os-cpu-return` terminals | `1 << c` for each core | the supervisor's notifications | none | `cpu-return.c:104` fails with `0x737` off its core | per-core by purpose | bound to each core |

`configUSE_TIMERS` is 0, so the kernel has no timer-service task, and each core's idle task is pinned to that core.
The tick (PPI 30) and the precise-deadline compare (PPI 27) are handled only on core 0 (`platform.c:144,169,205`).

The NPU owners stay on the core of the application's grant, even when the application pins a task there. The direct
queue needs this: its producer, its lock and its `SCTLR_EL1.UCI` setting share one core with the NPU interrupt. The
design that removes the application manifest changes the GPU service from the grant's main core to one fixed route
core, the same in every image. The service and interrupt 95 are then bound to that core, and the route check of
stage 2 compares the two.

## What stays on core 0, and why

- **The tick and the precise-deadline expiry.** Core 0 alone advances global time (`ssKernelTick`), and
  `platform_tick_setup` asserts that it runs there. The 16-slot deadline table shares core 0's compare, so the precise
  wait of a service on another core expires on core 0 and wakes the service across cores.
- **The supervisor.** The CPU return's close sequence notifies the terminals of cores 1 to 7 and then its own core's
  terminal last, so the priority-7 terminal cannot preempt the other seven notifications (`cpu-return.c:322-327`).
  The sequence fails with `0x73f` on any other core.
- **The tick pollers:** the PMIC owner, `board-typec`, `board-power` and the radio owner and client.
  Each wakes every tick to poll. On another core each would add one wake per millisecond to a core that is otherwise
  idle or running application work. Making them event-driven is open work outside this design. Until then, stage 2
  gives the three that use the default affinity an explicit core-0 affinity.
- **The RTC owner.** No code requires core 0 for it. Alarms are rare, so moving it changes nothing measurable.
- **The I2C and serial owners.** The owner's critical section excludes its handler only on the same core, and their
  handlers wake the application directly. Moving them would need a per-bus lock taken by both sides.
- **Every device interrupt of a movable owner,** because core 0 is in every service mask. A handler's masked time and
  cache footprint therefore never land on a core outside the mask.

## Interrupts stay routed to core 0; a moved owner takes a cross-core wake

A movable owner's interrupt stays on core 0. The handler wakes the owner on whatever core it occupies, through the
ordinary notification publication and an SGI. Routing each interrupt with its owner would need a writable route table,
a run-time `GICD_IROUTER` write and a mask-drain-reroute handshake on every migration, and it would save about 1 µs per
interrupt on devices whose rates make that worth under 1% of a core.

**The cross-core wake cost is an estimate summed from separately measured parts.** No run has timed one wake both
locally and across cores. The parts:

- The SGI write with its barrier: 454 cycles median (evidence entry `1794502169612799798-8aea3851`).
- A release to CPUs 2 to 7: 258 to 262 cycles on average, at most 366 (`1794642926946693792-c3a22eb5`,
  `1794644716545175948-2ce0b5a1`).
- The service pass on the owner's core: 959 to 1,279 cycles at the median, plus exception entry and exit.
- The wake from WFI when the owner's core is idle: unmeasured.

The sum is about 1,500 to 2,000 cycles, 0.8 to 1.1 µs at 1794 MHz, before the WFI exit. At the SD rate of about 390
interrupts/s (4,615 in an 11.81 s read of 512 MiB, `1794487832614151591-483ff689`), that is about 0.04% of a core.
Stage 3 measures the wake directly.

### Requirements for an owner to move

1. The handler wakes the owner with a notification or another kernel object.
2. The owner and the handler exclude each other by a cross-core form: the kernel critical section on both sides,
   atomics, or the distributor enable bit (`gicv3_spi_mask`, `gicv3_spi_rearm`) with a check that the interrupt is not
   active.
3. The owner makes no `portGET_CORE_ID()` test for correctness.
4. The owner relies on no per-core register state, such as `SCTLR_EL1.UCI` or a core-local timer.

## Stages

### Stage 1: the service mask, with today's placement (implemented)

- **Changes.** `A733_SMP_SERVICE_MASK` in `a733_smp_placement.h`, with its preprocessor refusals.
  `os_space_default_affinity` returns it for a task of the kernel's table. `cmake/service-mask.cmake` adds the
  `SUNSTONE_SERVICE_MASK` cache variable, empty by default.
- **Checks.** `checks/os-space-create.py` compiles its host case twice: with the default mask, where a service's
  default affinity must be core 0, and with cores 0 to 5, where it must be that mask. A mask without core 0 and a mask
  with an A76 core must fail to compile. The OS image built from the default must have the same scheduler and
  creation code as before, and `checks/qemu-os-boot.py` still reads `thermal_cores=='1'` and `sdowner_cores=='1'`.

### Stage 2: movable owners made safe off core 0 (implemented)

- **Changes.** `os-g2d`, `large-load` and the DMA owner's configured affinity take `A733_SMP_SERVICE_MASK` in place of
  an explicit core 0. In IRQ images the USB2 owner keeps the default affinity. Every other board task in
  `apps/os/main.patch` is moved to core 0 before the start: the supervisor, the tick pollers, and USB2 when it polls
  without its interrupt. `os-video-decode` keeps its explicit core 4, where it already runs with its handler on core 0.
  Two owners gained a cross-core exclusion. The G2D handler and the owner's timeout disarm take the kernel critical
  section. Before the SD owner reconfigures the controller, it waits for INTID 193 to read inactive as well as masked.
- **A route-versus-owner check, `checks/service-placement.py`.** It reads the route table of eleven linked OS images
  and classes each entry's handler by its owner. A movable owner's interrupt must be routed to core 0. An owner bound to
  core 0 (RTC, I2C, serial, the radio) must have its interrupt routed to core 0. Its start function must also create it
  with affinity core 0 alone. The check reads that affinity from the RTC and serial images built with the mask spread
  over cores 0 to 5 (`ret-rtc-spread`, `ret-serial-spread`), where an owner created on the service mask reads 0x3f.
  The NPU and GPU owners are checked where their bindings are made. A handler in no class is refused. A moved route, a
  core-0 owner on the service mask and an unclassed handler must each be refused, and an RTC owner rebuilt on the
  service mask is refused by the spread image.
- **QEMU runs.** `checks/qemu-os-boot.py` builds the storage-write image with the mask spread over cores 0 to 5. In
  the first run the SD owner and the thermal service take that mask and the write enable succeeds. The least-load
  placement left the SD owner on core 0 there, so a second run moves both services to cores 1 to 5 at the board's
  start. The SD owner then serves the application's storage calls from core 5, and the enable succeeds. The QEMU board
  has no A733 interrupt sources. The runs therefore cover the owners' task-side work off core 0, and the cross-core
  interrupt wake is first exercised on the board in stage 3.
- **Emulated G2D path.** `checks/os-g2d-operation.py` runs the image's handler and owner with the kernel critical
  section modeled, and requires it to be entered and left in pairs on every path.

### Stage 3: the board measurement

Every run uses CPU-L 1794 MHz, CPU-B 2002 MHz and DRAM 2040 MHz, three runs per image, each prediction in its evidence
record before the run. The candidate sets the service mask to cores 0, 4 and 5. The NPU owners (core 1), the GPU
service and the applications' main tasks use cores 1 to 3 and 6 to 7, so cores 4 and 5 are the A55 cores those images
leave free. The control is the same recipe with the default mask, which is today's placement.

- **Service wake latency.** For the SD owner: the time from the SD handler's entry to the owner running, p50, p99 and
  maximum. This measures the cross-core wake that the estimate above sums. Prediction: the median rises by 0.5 to
  2 µs. A rise above 5 µs means the estimate is wrong.
- **Throughput.** SD read MB/s, USB transfer rate and NPU jobs/s. Prediction: SD and USB within 2%, since bus time
  limits them; the NPU rate unchanged, since its owners stay on core 1.
- **Core 0's worst busy wake.** Today 42.33 to 50.79 µs across three runs (`1794768349005512237-d9663a1e`,
  `1794768381004364085-1649bff4`, `1794768411282102304-ff080e61`). Prediction: lower, by an uncertain amount. This
  needs core 0's busy releases counted first: `admitted` in `apps/latency/workload.c` drops them today (open item 12 of
  the [latency status](../status/latency.md)).
- **The cores 1-7 bar.** The bar image (`ret-latency-bar` in `tools/gate_images.py`) with the candidate mask. Cores 1
  to 3, 6 and 7 pass when each worst busy wake, as the maximum of three runs, is within the control's maximum plus
  1 µs. Cores 4 and 5 carry services in this image; their figures are reported against the control and not held to the
  bar.

**Spreading pays** if core 0's worst busy wake or a throughput figure improves beyond run-to-run spread, the bar holds
on cores 1 to 3, 6 and 7, and the SD wake stays within its budget. If it does not pay, the result is recorded here and
the work stops with the default mask.

### Later, only if spreading pays: run-time claims by pinning

An application task pinned to one core with the stock FreeRTOS SMP calls would remove that core from the service mask
while the pin lasts. The scheduler mechanism for that needs its own design. One fact constrains it: a pin made at
creation cannot wait for services to leave the core, because `os_task_create_static_affinity_set` creates inside
`taskENTER_CRITICAL` (`apps/os/large.c:408-412`) and `ssKernelAddTask` keeps interrupts masked throughout.
