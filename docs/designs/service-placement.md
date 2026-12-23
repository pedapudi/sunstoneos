# Declared core placement: service cores, elastic A55 pool and application cores

Status: **elastic A55 pool implemented (`SUNSTONE_A733_ELASTIC_POOL=ON`, default in `SUNSTONE_A733_OS`).** Core 0 stays
the service core for the supervisor, core-0-bound owners and static SPI entry. Scheduler timers run locally by default. Heavy movable OS owners (`board-radio`,
`board-usb2`, `os-video-decode`, `os-video-encode`, `os-g2d`, `os-deinterlace`, `os-ssh`, `ssh-settings`, `os-python`) share the elastic
A55 pool (`cores 1..5`, minus declared real-time cores and minus core 1 while the NPU is open or statically declared),
with their interrupts routed statically to core 0. Core 5 is no longer dedicated to the radio owner by default, so
applications get all five A55 application cores (`0x3e`) plus the A76 pair (`cores 6..7`). An application task runs at
the priority it asks for, so one at 4 or above that computes on an elastic core delays the owners placed there
([scheduler-realtime.md](scheduler-realtime.md#priorities)). Setting
`-DSUNSTONE_A733_ELASTIC_POOL=OFF` restores the dedicated core-5 radio placement for board comparison.

Terms used throughout:

- **Service task.** A task of the kernel's address space: a task created with no application tag, such as the SD owner,
  the thermal service or the radio owner.
- **Service mask.** The cores on which a lightweight OS task created without an affinity may run (`A733_SMP_SERVICE_MASK`).
  It always contains core 0 and only A55 cores (0 to 5).
- **Elastic A55 pool.** The A55 application cores (`A733_SMP_ELASTIC_MASK`, cores 1 to 5 by default) minus declared
  real-time cores (`ss_rt_cores`) and minus core 1 (`OS_NPU_CORE`) while the NPU is open or declares a direct queue
  (`ss_npu_queue_edges`). Heavy movable OS owners run here (`os_elastic_affinity()`, `os_elastic_track()` in
  `apps/os/elastic-pool.c`).
- **Movable service.** A service task whose handler exclusion holds across cores, so its interrupt stays statically
  routed to core 0 while the owner runs on the service mask or the elastic A55 pool.
- **Bound service.** A service task pinned to core 0 (same-core IRQ exclusion or core-0 contract) or to `OS_NPU_CORE`.
- **Dedicated core.** Optional build-time core (`A733_SMP_DEDICATED_MASK`, empty when `A733_SMP_ELASTIC_POOL` is on)
  for comparing a pinned core-5 radio owner against the elastic pool.
- **Application cores.** Every core outside the service mask and any dedicated cores.

## The rule

1. `os_space_default_affinity` ([os_space.h](../../include/os_space.h)) returns `A733_SMP_SERVICE_MASK` for a task of
   the kernel's table and `A733_SMP_APPLICATION_MASK` for an application's task: the A55 cores outside the service and
   dedicated cores. Both constants are in
   [a733_smp_placement.h](../../include/a733_smp_placement.h).
2. `A733_SMP_SERVICE_MASK` defaults to core 0 alone. A build sets another mask with the CMake variable
   `SUNSTONE_SERVICE_MASK`, which defines the constant for every source of the build. The preprocessor refuses a mask
   without core 0, a mask with a core outside the A55 cluster, and a mask that with the dedicated cores leaves no A55
   core to applications.
3. The mask is fixed for the life of an image. Nothing claims or releases a core at run time, and the scheduler is
   unchanged.
4. A device interrupt's route is one of its owner's allowed cores. A movable owner's interrupt stays on core 0, which
   every service mask contains, and the handler wakes the owner across cores. A bound owner's interrupt is routed to
   the owner's core.
5. In elastic pool mode (`A733_SMP_ELASTIC_POOL`, default in every `-DSUNSTONE_A733_OS=ON` build including the shipped
   `mimus` image, `radio-scan`, `all-services` and `latency`, unless `SUNSTONE_A733_BLUETOOTH_MEASURE=ON` or
   `SUNSTONE_A733_ELASTIC_POOL=OFF`), no core is dedicated (`A733_SMP_DEDICATED_MASK = 0`), INTID 194 and INTID 35 route
   statically to core 0, and `board-radio`, `board-usb2`, `os-video-decode`, `os-video-encode`, `os-g2d`,
   `os-deinterlace`, `os-ssh` and `os-python` run on the elastic A55 pool (`os_elastic_affinity()`, tracked by
   `apps/os/elastic-pool.c`). Opening the NPU removes core 1 (`OS_NPU_CORE`) from every tracked elastic owner and closing
   restores it; an image declaring `ss_npu_queue_edges` excludes core 1 from boot. `a733_radio_events_begin` checks
   INTID 194's route against `a733_radio_irq_core` and the running core against `a733_radio_owner_mask`
   (`A733_SMP_RADIO_OWNER_MASK`). Disabling `SUNSTONE_A733_ELASTIC_POOL` restores the pinned core-5 radio placement
   (`A733_SMP_NETWORK_CORE = 5u`); `SUNSTONE_A733_RADIO_IRQ_ON_SERVICE_CORE` routes INTID 194 to core 0 while keeping
   that pinned core-5 owner. Both `os_radio_irq` and `os_bluetooth_irq` exclude their task-side masked/rearm paths
   across cores with `taskENTER_CRITICAL_FROM_ISR` / `taskENTER_CRITICAL`.

   Bluetooth stays inside `board-radio`. Its wait for the owner is measured from `os_bluetooth_irq` to `serve()`
   taking the interrupt (`ss_bluetooth_irq_wait`, reported in the all-services result). Conditions: all-services on
   3-1 with an mSBC HFP call (a 7.5 ms frame interval, 30 voice activations) while the Wi-Fi worker sends a 1,472-byte
   datagram to the host's echo every 1 ms, about 12 Mbit/s each way. Result, two runs with about 49,000 interrupts
   each during the call: 47% waited 8-32 us and 48% waited 128-256 us; about 0.3% waited over 0.5 ms; about 10 per run
   waited 4-8 ms, with the longest 5.5 and 8.2 ms. Every run that connected a call lost 1 to 7 of its 24,000 frames,
   on this placement and on the pinned core-5 one alike, and the largest frame gaps (45 to 190 ms) are an order of
   magnitude longer than any wait. The UART's automatic RTS/CTS holds the controller's bytes during a wait, so a late
   service loses nothing. A separate Bluetooth task would not remove any measured loss, so it is not built. The test
   load is UDP at 12 Mbit/s; 250 Mbit/s TCP has not been run together with a call, although the owner's passes in that
   load average 17-25 us. Two of seven loaded runs failed to connect the call (one on each placement); that failure
   is open and is not attributed to the placement.
6. Applications take every core outside the service and dedicated cores, and the real-time bar judges those cores. A
   task created without an affinity runs on their A55 part: cores 1 to 5 by default, 1 to 4 in a build that starts the
   network. The A76 cores 6 and 7 are application cores, reserved for no service, but only an explicit placement names
   them. CPU-B needs no particular point for that: a return through FEL may leave it where an earlier image raised it,
   and the CPU clock owner takes a cluster from any decodable source to a table point (`os_cpu_admit`, `apps/os/cpu.c`).

## Every service task and where it may run

The table covers the tasks of the OS image: the board's own tasks
([apps/os/main.c](../../apps/os/main.c)), the `apps/os` services and the drivers they start. Routes come from
the table in [`apps/os/image-tables.c`](../../apps/os/image-tables.c), which EL3 boot code writes once into `GICD_IROUTER`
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
| `board-pmic` | core 0, explicit (`apps/os/main.c:410`) | Owner requests notify it. Its idle deadline is 500 ms (`apps/os/main.c:522`). | none | `checks/qemu-os-boot.py`, `checks/power-domains-tree.py` | no handler | core 0 |
| `board-usb0` | core 0 (`main.patch`) | INTID 188 handler, notifications and deadlines (`apps/os/usb0-wait.h`) | 188 to core 0 | `checks/service-placement.py` | the owner rearms only after its handler returned on the same core; kernel critical section on both sides | core 0: bound to its handler's core |
| `board-typec`, `board-power` | core 0 (`main.patch`) | INTID 230 handler (PL9, the FUSB302 INT_N), notifications and deadlines (`apps/os/typec-wait.h`) | 230 to core 0 | `checks/service-placement.py` | the provider rearms only after its handler returned on the same core; kernel critical section on both sides | core 0: bound to its handler's core |
| `board-radio`, `board-net` (radio client) | owner: elastic A55 pool (`os_elastic_affinity()`, tracked) when `A733_SMP_ELASTIC_POOL`, else `1u << A733_SMP_NETWORK_CORE`; client (`board-net`, priority 2): `a733_rt_effective_app_mask()` | INTID 194 and INTID 35 handlers | 194 to `A733_SMP_RADIO_IRQ_CORE` (core 0 in elastic mode); 35 to `A733_SMP_BLUETOOTH_IRQ_CORE` (core 0 in elastic mode) | `a733_radio_events_begin` checks route against `a733_radio_irq_core` and running core against `a733_radio_owner_mask`; `checks/event-misc-sdio.py` covers one-core, dedicated, split and elastic placements; `checks/service-placement.py`; `checks/event-misc-radio-wiring.py` | kernel critical section on both sides, across cores (radio and Bluetooth) | elastic A55 pool (default) or dedicated core 5 |
| `board-usb2` (USB2 and xHCI host) | elastic A55 pool (`os_elastic_affinity()`, tracked in `apps/os/main.c`) | INTID 187 handler | 187 to core 0 | `checks/service-placement.py` | kernel critical section on both sides | elastic A55 pool (movable) |
| `board-watchdog` (the supervisor) | core 0, explicit (`main.patch:296`) | precise deadline | none | `cpu-return.c:324` fails with `0x73f` off core 0 | none | core 0 |
| `os-thermal` | default | INTID 71 handler; precise deadline | 71 to core 0 | `checks/qemu-os-boot.py:872-877,1313-1314` require `thermal_cores=='1'` | kernel critical section on both sides | movable |
| `sd-owner` | default | INTID 193 handler; requests | 193 to core 0 | `checks/event-sd.py:240` pins the route text; `checks/qemu-os-boot.py:1313` requires `sdowner_cores=='1'` | atomics and write-one-to-clear status; before it reconfigures the controller, the owner waits until INTID 193 is masked and inactive, so no handler is still running on core 0 | movable |
| `os-rtc` | core 0, explicit (`rtc.c:315`) | INTID 228 handler; precise deadline | 228 to core 0 | none | atomics and a distributor mask | core 0 |
| `os-i2c` | core 0, explicit (`i2c.c:474`) | requests; the handler wakes the application directly | 43-46 and 237 to core 0 | none | **same core only** (`i2c.c:376,401`) | core 0 |
| `os-serial` | core 0, explicit (`serial.c:580`) | requests; the handler wakes the application directly | one per port, to core 0 | `checks/serial-loopback.py:55` pins the route text | **same core only** (`serial.c:207-224,307`) | core 0 |
| `os-g2d` | elastic A55 pool (`os_elastic_affinity()`, tracked in `g2d.c`) | INTID 83 handler; precise deadline | 83 to core 0 | `checks/service-placement.py` | atomics; the handler runs in the kernel critical section, and so does the owner's timeout disarm, so a handler on core 0 cannot write the engine after the owner has gone on to close it | elastic A55 pool (movable) |
| `os-deinterlace` | elastic A55 pool (`os_elastic_affinity()`, tracked in `deinterlace.c`) | INTID 84 handler; precise deadline | 84 to core 0 | `checks/service-placement.py`, `checks/deinterlace-service.py` | atomics and distributor mask; `release()` disables INTID 84 and drains any active core-0 handler before resetting or gating DI clocks | elastic A55 pool (movable) |
| `os-video-decode` | elastic A55 pool (`os_elastic_affinity()`, tracked in `video_decode.c`) | INTID 81 handler | 81 to core 0 | `checks/service-placement.py` | atomics and a distributor mask; woken across cores | elastic A55 pool (movable) |
| `os-video-encode` | elastic A55 pool (`os_elastic_affinity()`, tracked in `video_encode.c`) | INTID 80 handler | 80 to core 0 | `checks/service-placement.py` | atomics and a distributor mask; woken across cores | elastic A55 pool (movable) |
| `os-ssh`, `os-python` | elastic A55 pool (`os_elastic_affinity()`, tracked in `ssh.c`, `python-service.c`) | socket/pipe notifications | none | none | no hardware interrupt | elastic A55 pool (movable) |
| `os-ce` | core 0, explicit (`ce.c`, `1u << A733_SMP_SERVICE_CORE`) | INTID 200 handler; requests and TRNG refill | 200 to core 0 | `ce.c` checks `portGET_CORE_ID()` against INTID 200's route; `checks/service-placement.py` | kernel critical section on both sides | core 0 |
| `os-dma` | core 0, explicit (`dma.c`, `1u << A733_SMP_SERVICE_CORE`) | INTID 143 handler; DMA0 ch0 (I2S0) and ch1 (RAM copy) requests | 143 to core 0 | `dma.c` checks `portGET_CORE_ID()` against INTID 143's route; `checks/service-placement.py` | kernel critical section on both sides | core 0 |
| `os-headset`, `bluetooth` | default | INTID 35 handler | 35 to core 0 | `configASSERT` of the binding (`headset.c:129`) | kernel critical section on both sides | movable |
| Bluetooth controller service (on the radio owner, `apps/os/bluetooth.c`) | the radio owner's core(s) | INTID 35 handler; HCI command and connection deadlines | 35 to `A733_SMP_BLUETOOTH_IRQ_CORE` (core 0 in elastic mode; measured only for Wi-Fi so far, confirmed by HFP latency under heavy Wi-Fi) | `checks/service-placement.py` | kernel critical section on both sides (`os_bluetooth_irq` and `serve()` masked/rearm handshake), with `gicv3_spi_masked` on close | shares `board-radio` |
| `os-npu-boot`, `os-npu-app`, `npu-service`, `npu-power` | `1 << OS_NPU_CORE` (core 1) | INTID 97 handler; the direct queue's producer | 97 to `OS_NPU_CORE` | `os_npu_irq_bind` (`npu_irq.c:145`), the callbacks' core test (`npu_irq.c:48-53`), `npu_service.c:1313`, `npu_runtime_queue.c:290`, `checks/latency-npu.py:180-189` | **same core only:** the queue lock is `msr daifset` (`npu_runtime_queue.c:36-42`), and the queue sets `SCTLR_EL1.UCI` on that core | bound to `OS_NPU_CORE` |
| `gpu-service` | core 0 (`os_gpu_queue_start(A733_SMP_SERVICE_CORE)`) | INTID 95 handler | 95 to core 0 | `os_gpu_queue_start_entry` refuses a route to another core | the queue send and notification are cross-core safe | core 0 |
| `os-cpu-return` terminals | `1 << c` for each core | the supervisor's notifications | none | `cpu-return.c:104` fails with `0x737` off its core | per-core by purpose | bound to each core |

`configUSE_TIMERS` is 0, so the kernel has no timer-service task, and each core's idle task is pinned to that core.
Core 0 takes the periodic tick (PPI 30) and the compare of its own precise deadlines (PPI 27)
(`platform.c:144,171,205`). Cores 1 to 7 each take their own physical timer (PPI 30, `platform.c:200-202`), armed for
that core's next deadline.

The NPU owners stay on `OS_NPU_CORE` (`apps/os/npu.h`), even when the application pins a task there. The direct
queue needs this: its producer, its lock and its `SCTLR_EL1.UCI` setting share one core with the NPU interrupt. The
GPU service and interrupt 95 are on core 0 in every image, so the GPU's interrupt work stays off cores 1 to 7. A
client on another core pays one cross-core wake for each completion wake.

## What stays on core 0, and why

- **The tick and core 0's own precise-deadline expiry.** `platform_tick_setup` asserts that the tick runs on core 0.
  Once the counter epoch is published, the tick serves core 0 alone:
  - every core reads the time from the counter (`ssKernelNow`, `freertos.c:439`);
  - the tick scans only core 0's deadlines (`ssKernelTick`, `freertos.c:2291`);
  - each of cores 1 to 7 arms its own timer for its next deadline (`ssKernelLocalArm`, `freertos.c:1468`);
  - a precise wait on cores 1 to 7 expires on the waiting core (`ss_kernel_own_deadlines`, `runtime/deadline.c:173`).

  A task's timeouts therefore expire on whichever core the task runs, and no global timekeeping work is left to move
  with a service. During a 250 Mbit/s download the tick took 1.9 ms of core 0 in 2.9 s (0.07%), and the compare of
  core 0's precise deadlines 0.7 ms.
- **The supervisor.** The CPU return's close sequence notifies the terminals of cores 1 to 7 and then its own core's
  terminal last, so the priority-7 terminal cannot preempt the other seven notifications (`cpu-return.c:322-327`).
  The sequence fails with `0x73f` on any other core.
- **The board services.** The OS Type-C and power tasks wait for INTID 230
  and their provider deadlines. They share the handler's core 0 placement.
  The standalone board image still polls for Type-C and power. The PMIC
  owner stays on core 0, and radio builds can give the radio owner a dedicated
  core. Its application client runs on an A55 application core.
  [Radio placement](../network-task.md)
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

**The cross-core wake costs about 2 µs more than a wake on the interrupt's core.** Stage 3 timed the SD loader's wake,
from the handler's notification to the loader running: a mean of 3.97 µs with the loader on core 0 and 5.91 µs with it
on core 4. The estimate below, summed from separately measured parts, predicted 0.8 to 1.1 µs plus the exit from WFI:

- The SGI write with its barrier: 454 cycles median (evidence entry `1794502169612799798-8aea3851`).
- A release to CPUs 2 to 7: 258 to 262 cycles on average, at most 366 (`1794642926946693792-c3a22eb5`,
  `1794644716545175948-2ce0b5a1`).
- The service pass on the owner's core: 959 to 1,279 cycles at the median, plus exception entry and exit.
- The wake from WFI when the owner's core is idle: unmeasured.

The sum is about 1,500 to 2,000 cycles, 0.8 to 1.1 µs at 1794 MHz, before the WFI exit. At the SD rate of about 300 to
390 interrupts/s (4,615 in a read of 512 MiB), the measured 2 µs is under 0.1% of a core.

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
- **Checks.** `checks/os-space-create.py` compiles its host case three times and checks both default affinities:
  - the default mask: services on core 0, applications on cores 1 to 5;
  - cores 0 to 4: services on that mask, applications on core 5;
  - the default mask with core 5 dedicated to the network owner: applications on cores 1 to 4.

  These must fail to compile: a mask without core 0, a mask with an A76 core, cores 0 to 5 (no A55 core left to
  applications), cores 0 to 4 with core 5 dedicated (likewise), a dedicated A76 core, and a dedicated core
  inside the service mask. The OS image built from the default must have the same scheduler and creation code as
  before, and `checks/qemu-os-boot.py` still reads `thermal_cores=='1'` and `sdowner_cores=='1'`.

### Stage 2: movable owners made safe off core 0 (implemented)

- **Changes.** `os-g2d` and `large-load` take `A733_SMP_SERVICE_MASK` in place of
  an explicit core 0. In IRQ images the USB2 owner keeps the default affinity. Every other board task in
  `apps/os/main.patch` is moved to core 0 before the start: the supervisor, the tick pollers, and USB2 when it polls
  without its interrupt. `os-video-decode` keeps its explicit core 4, where it already runs with its handler on core 0.
  Two owners gained a cross-core exclusion. The G2D handler and the owner's timeout disarm take the kernel critical
  section. Before the SD owner reconfigures the controller, it waits for INTID 193 to read inactive as well as masked.
- **A route-versus-owner check, `checks/service-placement.py`.** It reads the route table of eleven linked OS images
  and classes each entry's handler by its owner. A movable owner's interrupt must be routed to core 0. An owner bound to
  core 0 (RTC, I2C, serial, the radio) must have its interrupt routed to core 0. Its start function must also create it
  with affinity core 0 alone. The check reads that affinity from the RTC and serial images built with the mask spread
  over cores 0 to 3 (`ret-rtc-spread`, `ret-serial-spread`), where an owner created on the service mask reads 0xf.
  Cores 0 to 3, not 0 to 4: every OS image dedicates core 5 to the network owner, so cores 0 to 4 would leave no
  A55 core to applications.
  The GPU owner is in the core-0 class; the NPU owner is checked where its binding is made. A handler in no class is refused. A moved route, a
  core-0 owner on the service mask and an unclassed handler must each be refused, and an RTC owner rebuilt on the
  service mask is refused by the spread image.
- **QEMU runs.** `checks/qemu-os-boot.py` builds the storage-write image with the mask spread over cores 0 to 4. In
  the first run the SD owner and the thermal service take that mask and the write enable succeeds. The least-load
  placement left the SD owner on core 0 there, so a second run moves both services to cores 1 to 4 at the board's
  start. The SD owner then serves the application's storage calls from a core other than core 0, and the enable
  succeeds. The QEMU board
  has no A733 interrupt sources. The runs therefore cover the owners' task-side work off core 0, and the cross-core
  interrupt wake is first exercised on the board in stage 3.
- **Emulated G2D path.** `checks/os-g2d-operation.py` runs the image's handler and owner with the kernel critical
  section modeled, and requires it to be entered and left in pairs on every path.

### Stage 3: the board measurement shows no gain from spreading

Each configuration ran once on port 3-3 at CPU-L 1794 MHz, CPU-B 2002 MHz and DRAM 2040 MHz. The control uses the
default mask; the candidate sets the mask to cores 0, 4 and 5, the A55 cores that the measured images leave free. The
records are in `docs/evidence/service-placement.jsonl`. Two measurements were added for this stage:

- The latency diagnostic samples core 0's busy-phase releases whatever task they find there
  (`admitted` in `apps/latency/workload.c`). Before, it sampled only those that found core 0 idle.
- The read-only large-region loader times each SD interrupt wait, from the handler's notification to the loader running,
  in 0.5 µs bins (`struct ss_storage_owner_stats`, `include/sunstone_storage.h`).

**Core 0, the NPU and the cores 1-7 bar** come from the bar image with NPU jobs on core 0 (`ret-latency-npu`). Here the
mask moves only the thermal service, which ran on core 5 in the candidate. The NPU owners, their interrupt and the
producer stay on core 0.

| Figure | Control (mask 0x1) | Candidate (mask 0x31) |
| --- | --- | --- |
| Core 0 busy wake, maximum with NPU jobs | 41.92 µs | 44.50 µs |
| Core 0 busy wake, maximum without NPU jobs | 60.50 µs (wake 0); 34.00 µs otherwise | 44.67 µs (wake 0); 31.25 µs otherwise |
| Core 0 busy wake, mean per sub-phase | 20.8 to 28.3 µs | 19.2 to 28.6 µs |
| NPU jobs/s alone | 141,557 | 141,821 (+0.19%) |
| NPU jobs/s beside streams on cores 4-7 | 77,113 | 78,973 (+2.4%) |
| Busy-wake maximum, cores 1, 2, 3, 6, 7 | 17.46, 15.79, 15.75, 27.62, 22.50 µs | 13.62, 14.08, 12.96, 22.83, 23.08 µs |
| Busy-wake maximum, cores 4 and 5 (not judged) | 42.21, 72.17 µs | 37.29, 52.00 µs |

Core 0's means agree within 0.4 µs in every sub-phase. Its maxima differ by the first busy wake, which is slow for a
cold cache whatever the mask (open item 14 of the [scheduler status](../status/scheduler.md)); the other wakes put the
two masks within 3 µs. The NPU's rate beside the streams moved 2.4%, but within the candidate run its two NPU
sub-phases differed by 3%. Its rate alone moved 0.19%, inside the predicted 0.5%. Cores 1-3, 6 and 7 hold
the bar: each maximum is at or below the control's plus 1 µs.

**SD read throughput and the SD wake** come from the large-region test, which reads a 512 MiB card file. The candidate
placed the loader on core 4; INTID 193 stays on core 0.

| Figure | Control: loader on core 0 | Candidate: loader on core 4 |
| --- | --- | --- |
| Load time, 512 MiB | 15.311 s (35.1 MB/s) | 14.669 s (36.6 MB/s) |
| SD interrupts, all on core 0 | 4,615 | 4,615 |
| SD wake mean, p50 bin, p99 bin, maximum | 3.97, 4.5, 4.5, 41.4 µs | 5.91, 6.0, 6.5, 7.25 µs |
| Loader awake time | 2.855 s | 2.834 s |

The cross-core wake added 1.94 µs on average, inside the predicted 0.5 to 2 µs. The wake's maximum fell from 41.4 µs on
core 0 to 7.25 µs on core 4. The candidate loaded 4.2% faster, which placement cannot explain. The loader was awake for the
same time in both runs, and the wake times differ by about 9 ms in total. The 0.63 s difference lies in the time the
card took to complete its transfers. The same image class took 11.81 s on this board on 2026-11-12, so the card's own
variation is larger than this difference. A second control run would measure the card's run-to-run spread directly.

USB throughput is not measured: port 3-3 has no USB device that moves data, and the USB pollers stay on core 0.

**Verdict.** Spreading does not pay. Core 0's worst busy wake is lower in the candidate only at its first, cold
wake; its other wakes are within 3 µs of the control. No throughput figure gains more than the placement can cause: the
NPU owners do not move, and the card bounds SD reads.
The default mask stays. The candidate mask remains available as a build option
(`-DSUNSTONE_SERVICE_MASK=0x31u`) for a later workload that loads core 0 with movable services.

### Stage 4: a dedicated core for the network owner (implemented)

**Core 0's load under the network is the radio owner.** In a 250 Mbit/s internet download with the owner on core 0,
the download phase of 2.92 s divided core 0 as follows (run 1796889290263275647-7e3e0a8e; the second run with the
owner on core 0 agrees within 0.7 points):

| Work on core 0 | Time | Share |
| --- | --- | --- |
| The radio owner, which runs the network task | 1,296 ms | 44.4% |
| INTID 194, the radio's interrupt (4,837) | 8.6 ms | 0.3% |
| SGI 0, cross-core wakes (9,679) | 4.7 ms | 0.2% |
| The thermal service | 5.7 ms | 0.2% |
| The tick (2,923) | 1.9 ms | 0.07% |
| The supervisor, and core 0's precise-deadline compare | 2.0 ms | 0.07% |
| Idle | 1,604 ms | 54.9% |

The tick and deadline expiry follow the waiting core (see "What stays on core 0"). Every service other than
the owner, with the tick and its interrupts, totals under 0.5% of core 0. Spreading them over more cores would free
little, so only the owner and its interrupt move.

- **Changes.**
  - `A733_SMP_NETWORK_CORE` names the network owner's core, and `A733_SMP_DEDICATED_MASK` the dedicated cores
    (rule 5). Builds that start the network dedicate core 5.
  - `a733_radio_events_begin` reads INTID 194's route from `GICD_IROUTER`. It refuses an untargeted route and a route
    to a core other than the caller's, and records the route's core for later calls.
  - `A733_SMP_APPLICATION_MASK` excludes the service mask as well as the dedicated cores, so that a spread service
    mask and applications never share an A55 core by default.
  - `apps/os/core_load.c` publishes core 0's per-task and per-interrupt totals under a sequence count, so the network
    owner can take core 0's load report from its dedicated core.
- **Checks.** `checks/os-space-create.py` (stage 1), `checks/service-placement.py` (a route of INTID 194 to any core
  but 0 and 5 is refused), `checks/event-misc-sdio.py` (the owner's start against a route to another core, to its own
  core, and an untargeted route) and `checks/event-misc-radio-wiring.py`.
- **Board measurement.** Two images were built from the network task's source at one revision, with and without
  the dedicated core. Each ran twice on port 3-1, alternating, at the approved points. The load was an internet download of
  90,000,000 bytes. The four records are in `docs/evidence/service-placement.jsonl`, entries
  1796889290263275647-7e3e0a8e, 1796889328999417524-9b9bb7c8, 1796889427023944988-54cec735 and
  1796889468258010302-f1d435ba, in run order.

| Figure | Owner on core 0, run 1 | Owner on core 0, run 2 | Owner on core 5, run 1 | Owner on core 5, run 2 |
| --- | --- | --- | --- | --- |
| Core 0 busy in the download phase | 45.1% | 45.8% | 0.2% | 0.2% |
| INTID 194 and SGI 0 taken on core 0 | 4,837 and 9,679 | 4,997 and 10,010 | 0 and 247 | 0 and 296 |
| Download time, rate | 2.874 s, 250.5 Mbit/s | 2.871 s, 250.8 Mbit/s | 2.476 s, 290.8 Mbit/s | 2.798 s, 257.3 Mbit/s |
| Owner running, share of the phase | 40.3% | 40.7% | 45.6% | 38.7% |
| Owner time per pass | 118.7 µs | 116.9 µs | 117.4 µs | 116.2 µs |
| Owner waiting for frames from the chip | 827 ms | 671 ms | 454 ms | 871 ms |

The prediction was core 0 under 1% busy with the owner on core 5, and the download rate unchanged. Core 0 fell from
45% busy to 0.2%, which is the thermal service and the tick, so 45 points of core 0 are free. The owner's work per pass is the same
on core 5, an A55 at the same clock. Both core-5 runs finished faster than both core-0 runs. The faster core-5 run,
2.48 s, lies outside the predicted 2.6 to 3.3 s, while the other lies within the spread of earlier core-0 runs of
the same image (2.81 to 2.88 s on 2026-12-09). The difference between the runs lies in the owner's wait for frames
from the chip, which the internet path and the air set. Two runs per configuration therefore show that the rate did
not fall; they do not establish a gain.

After the network task became the image's only network, one run of the declared placement (core 5 dedicated to the
network owner) repeated the result: core 0 was 0.2% busy during a 3.085 s download, with no INTID 194 and no radio
owner on it (entry 1796892115556847192-9d93cc82).

### Not built: run-time claims by pinning

Stage 3 found no gain from spreading, so this mechanism is not built. An application task pinned to one core with the
stock FreeRTOS SMP calls would remove that core from the service mask while the pin lasts. The scheduler mechanism for that needs its own design. The caller passes the requested mask to
`os_task_create_static_affinity_set`. Task construction may block. Admission publishes the task to its owner with
interrupts masked, so any wait for services to leave a core must finish before publication. [Task admission](../../kernel/scheduler/freertos.c)
