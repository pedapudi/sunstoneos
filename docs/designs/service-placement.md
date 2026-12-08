# OS services on core 0 and on every A55 core that no application reserves

Status: **proposed design for review.** Nothing in it is implemented. Today every OS service task that is created
without an explicit affinity runs on core 0 alone. Placement follows `os_space_default_affinity` in
[os_space.h](../../include/os_space.h) and the constants in
[a733_smp_placement.h](../../include/a733_smp_placement.h). The design below lets those tasks run on any A55 core
that no application has reserved. It keeps the real-time bar on reserved cores unchanged.

Terms used throughout:

- **Service task.** A task of the kernel's address space: a task created with no application tag, such as the SD owner,
  the thermal service or the radio owner.
- **Application task.** A task of an application's address space (its `pxTaskTag` is set).
- **Claim.** An application task whose affinity names a single core claims that core.
- **Reserved core.** An A55 core other than core 0 that at least one application task claims, or that the build
  reserves.
- **Service mask.** Core 0 plus every A55 core that is not reserved.
- **Floating service.** A service task whose affinity follows the service mask.
- **Bound service.** A service task with an explicit affinity, which the service mask never changes.

## The rule

1. An application task pinned to one core with the stock FreeRTOS SMP calls (`xTaskCreateAffinitySet`,
   `xTaskCreateStaticAffinitySet`, `vTaskCoreAffinitySet`, or the kit's `ss_task_create_static_affinity_set`) claims
   that core. The reference points are VxWorks CPU reservation, Zephyr CPU masks, RTEMS clustered scheduling and Linux
   `isolcpus`. A task with a wider mask claims nothing. Nothing else declares a claim: no manifest field and no new call.
2. Floating services may run on the service mask. With no claim, they spread over cores 0 to 5 like ordinary SMP
   tasks. With every A55 core claimed, the service mask is core 0 alone, which is today's placement.
3. Claims change at run time. A newly reserved core loses its floating services before the pin call returns. A released
   core rejoins the service mask, and idle pull or the next creation places services on it.
4. A build can reserve cores permanently with `configSS_RESERVED_CORES` in `FreeRTOSConfig.h`, next to
   `configTASK_DEFAULT_CORE_AFFINITY`.
5. Core 0 is always in the service mask. It keeps the tick, the precise-deadline expiry, the supervisor, the PMIC and RTC
   owners and every device interrupt whose owner floats.
6. A device interrupt's route is always one of its owner's allowed cores. A floating owner's interrupt stays on core 0,
   which every service mask contains, and the handler wakes the owner across cores. A bound owner's interrupt is routed
   to the owner's core.

A claim on core 0 or on an A76 core (6 or 7) is counted but changes nothing. Core 0 is always a service core, and
services never run on the A76 cores.

## Every service task and its placement assumptions

The table covers the tasks of the OS image: `apps/board/main.c` as patched by
[main.patch](../../apps/os/main.patch), the `apps/os` services and the drivers they start. Routes come from
the table that `tools/sunstone-manifest.py` generates (lines 773-792), which EL3 boot code writes once into
`GICD_IROUTER` (`a733_irq_table_route`, [irq_table.c](../../platform/a733-smp-cached/irq_table.c)). Every route is
targeted (`Interrupt_Routing_Mode` 0). Nothing rewrites a route while the scheduler runs, except the CPU return, which
restores the boot value. An interrupt delivered to a core other than its table entry's core stops the board with
status 4 (`a733_irq_table_dispatch` and `platform.c:220`).

The last column gives each task's class under this design. The handler-exclusion column states how the owner and its
interrupt handler keep each other out of shared state. Only exclusion that holds across cores lets an owner float. The
kernel critical section on both sides is such a form (`taskENTER_CRITICAL` in the owner, `taskENTER_CRITICAL_FROM_ISR`
in the handler), and so are atomics with a distributor mask. A local interrupt mask excludes a handler only when the
handler runs on the same core.

| Task | Affinity today | Wake source | Route | Checks that assert route or core | Handler exclusion and per-core data | Class |
| --- | --- | --- | --- | --- | --- | --- |
| `board-pmic` | core 0, explicit (`apps/board/main.c:410`), priority 3 | tick-paced polling (`ulTaskNotifyTake` with a timeout); requests from other owners | none | source-text pins in `checks/qemu-os-boot.py:608-611` and `checks/power-domains-tree.py:100-105` | no handler | bound to core 0 |
| `board-usb0` | default (core 0), priority 4 | polls every tick (`vTaskDelay(1)`) | none | none | no handler | floating |
| `board-typec`, `board-power` | default (core 0), priority 5 | polls every tick; client notifications | none | none | no handler | floating |
| `board-usb2` (USB2 and xHCI host) | core 0, explicit in IRQ images (`apps/board/main.c:413`), priority 4 | INTID 187 handler `board_host_irq` | 187 to core 0 | `host_irq.c:39-45` checks priority and state, not the route | kernel critical section on both sides | floating |
| `board-radio`, `board-net`, the TCP/IP task | core 0: explicit for the owner in IRQ images (`main.patch:299`), default for the others; priorities 4, 4, 3 | INTID 194 handler (`a733_radio_events.c:50-62`); precise deadline | 194 to core 0 | `a733_radio_events_begin` requires `portGET_CORE_ID()==0` and `IROUTER<194>==0` (`a733_radio_events.c:35,43`); `checks/event-misc-radio-wiring.py:46-47` pins the route and affinity text | kernel critical section on both sides; `owner_cores` and `ip_cores` are report fields only | floating once the core-0 test is removed |
| `board-watchdog` (the supervisor) | core 0, explicit in resident and returning lifetimes (`main.patch:296`), priority 4 | precise deadline (`os_supervisor_wait_next`) | none | `cpu-return.c:324` fails with `0x73f` off core 0; `checks/resident-linked.py:156` pins the text | none | bound to core 0 |
| `os-thermal` | default (core 0), priority 4 | INTID 71 handler (`thermal.c:273-281`); precise deadline | 71 to core 0 | `checks/qemu-os-boot.py:872-877,1313-1314` require `thermal_cores=='1'` | kernel critical section on both sides. It also owns CPU DVFS and parks the A55 cluster's clock mux, which stalls cores 0-5 wherever the task runs | floating |
| `sd-owner` | default (core 0), priority 2 | INTID 193 handler (`large_sd.c:330-344`); requests | 193 to core 0 | `checks/event-sd.py:240` pins the route text; `checks/qemu-os-boot.py:1313` requires `sdowner_cores=='1'` | atomics and the device's write-one-to-clear status; `irq_entry_count[core]` and the core masks are diagnostics | floating |
| `large-load` | core 0, explicit (`large_load.c:177`), priority 2 | notifications from the SD owner | none | `checks/os-quiesce-storage.py:181` checks creation order | none | floating |
| `os-rtc` | core 0, explicit (`rtc.c:315`), priority 4 | INTID 228 handler (`rtc.c:99-107`); precise deadline | 228 to core 0 | none | atomics and a distributor mask | bound to core 0 |
| `os-i2c` | core 0, explicit (`i2c.c:474`), priority 4 | requests; the handler wakes the application task directly | 43-46 and 237 to core 0 | none | **same core only:** the owner's `taskENTER_CRITICAL` (`i2c.c:376,401`) excludes the handler, which takes no lock, only because both run on core 0 | bound to core 0 |
| `os-serial` | core 0, explicit (`serial.c:580`), priority 4 | requests; the handler wakes the application task directly | one SPI per declared port, to core 0 | `checks/serial-loopback.py:55` pins the route text | **same core only,** as for I2C (`serial.c:207-224,307`) | bound to core 0 |
| `os-g2d` | core 0, explicit (`g2d.c:847`), priority 4 | INTID 83 handler (`g2d.c:784-821`); precise deadline | 83 to core 0 | none | atomics; cache maintenance by virtual address | floating |
| `os-video-decode` | core 4, explicit (`video_decode.c:47,694`), priority 3 | INTID 81 handler (`video_decode.c:660-670`) | 81 to core 0 | none | atomics and a distributor mask; already wakes its owner across cores | floating |
| `os-audio` | default (core 0), priority 4 | notifications from the DMA worker | none | none | none | floating |
| `dma-boot`, `dma-service` | core 0, explicit through the owner's configuration (`dma.c:129`, `audio.c:485`), priorities 4 and 5 | INTID 143 handler (`dma_service_i2s_irq.c:22-31`) | 143 to core 0 | `dma_service.c:579` requires a nonempty mask | kernel critical section on both sides | floating |
| `os-headset`, `bluetooth` | default (core 0), priority 4 | INTID 35 handler (`headset.c:115-127`) | 35 to core 0 | `configASSERT` of the binding (`headset.c:129`) | kernel critical section on both sides | floating |
| `os-npu-boot`, `os-npu-app`, `npu-service`, `npu-power` | `1 << OS_NPU_CORE` (core 1; core 0 in the latency NPU image), priorities 4, 3, 4 | INTID 97 handler; the direct queue's producer | 97 to `OS_NPU_CORE` | `os_npu_irq_bind` refuses unless `IROUTER<97>` equals `OS_NPU_CORE << 8` (`npu_irq.c:145`); callbacks require the calling core (`npu_irq.c:48-53`); `npu_service_bind_irq` and the queue claim require affinity equal to the route (`npu_service.c:1313`, `npu_runtime_queue.c:290`); `checks/latency-npu.py:180-189` compares them in the linked image | **same core only:** the queue lock is `msr daifset` (`npu_runtime_queue.c:36-42`), which excludes the handler, the EL0 producer and the power task only on one core. The queue also sets `SCTLR_EL1.UCI` on that core so the producer can clean caches from EL0 | bound to the application's grant core |
| `gpu-service` | `1 << grant->main_core` (core 2, or 6 for an A76 application), priority 4 | INTID 95 handler (`pvr_gpu_service.c:224-226`) | 95 to core 2 or 6 | `os_gpu_queue_start_entry` refuses unless the route core equals the grant's main core (`gpu.c:693-695`) | the queue send and notification are cross-core safe; the route check binds it | bound to the application's grant core |
| `os-cpu-return` terminals, one per core | `1 << c` for each of cores 0-7, priority 7 | the supervisor's notifications | none | `cpu-return.c:104` fails with `0x737` off its core | per-core by purpose | bound to each core |
| `tlbi-issuer` (measurement fixture) | `1 << SUNSTONE_TLBI_CORE` (core 5) | sleeps | none | none | none | bound |

The kernel adds no other service task. `configUSE_TIMERS` is 0, so there is no timer-service task, and each core's idle
task is pinned to that core. The tick (PPI 30) is handled only on core 0, and `platform_tick_setup` asserts that it runs
there (`platform.c:144,169`). The precise-deadline compare (PPI 27) is also handled only on core 0
(`platform.c:205`). `sunstone_deadline_kick` reaches it with SGI 0 (`runtime/deadline-a733.c:15`), so a waiter on any
core is already woken across cores.

The bound services that tie a device to the application's own core are the NPU owners and the GPU service. The
grant places them on the core of the application's producer or main task (`apps/os/application.c:440-455`), and they
move only when a new session's grant changes that core, before the scheduler starts. These owners are part of the
application's own work on the core it claimed, and a claim does not evict them.

## The reservation mechanism

### State and where it lives

All of it is in `kernel/scheduler/freertos.c`, written only under the administration lock (`ssKernelAdminEnter`).
That lock already serializes registration, creation and deletion. No wake, context switch, tick or idle-pull path
takes it.

- `ssKernelClaimCore[SS_OWNER_SLOTS]`: for each task slot, the core it claims, or none.
- `ssKernelClaims[configNUMBER_OF_CORES]`: the number of application tasks claiming each core.
- `ssKernelServiceSlots[2]`: a 128-bit set of the slots of floating services.
- `ssKernelServiceMask`: an atomic 64-bit word holding the current service mask. It is written under the lock and read
  by the control callback described below.

The service mask is computed from the counts:

```text
reserved     = configSS_RESERVED_CORES | { c : ssKernelClaims[c] > 0 }
service_mask = (1 << A733_SMP_SERVICE_CORE) | (A733_SMP_A55_MASK & ~reserved)
```

A compile-time check refuses a `configSS_RESERVED_CORES` that contains core 0 or names a core outside
`configNUMBER_OF_CORES`.

### How a task becomes a floating service

`os_space_default_affinity` returns `SS_AFFINITY_SERVICES`, a bit above the core bits (bit 31), for a task of the
kernel's table. It still returns `A733_SMP_A55_MASK` for an application's task. A driver that creates its owner with
an explicit affinity can pass `SS_AFFINITY_SERVICES` to `xTaskCreateStaticAffinitySet` or `vTaskCoreAffinitySet` to
make the owner float.

`ssKernelAddTask` already strips bits above `configNUMBER_OF_CORES`. Under the administration lock it first sees
`SS_AFFINITY_SERVICES`. It replaces that bit with the current service mask, then chooses the owner core from that mask
by the existing least-load rule (`ssKernelLoad`). Last, it records the slot in `ssKernelServiceSlots`. An application
task that passes the bit is refused. A later `vTaskCoreAffinitySet` with an explicit mask removes the slot from the
set, so the task becomes bound.

### How claims are recorded

Each of the three slow paths updates the claim under the administration lock:

- **Creation** (`ssKernelAddTask`). `traceTASK_CREATE` gives the task its space inside the locked section. Right after
  that call the code knows the tag and the final mask. If the tag is set and the mask has one bit, the task claims that
  core.
- **Affinity change** (`ssKernelCommand` with `SS_K_AFFINITY`). The command takes the administration lock before
  `ss_control_publish`. This is the documented lock order (administration, then the slot's control FIFO). It moves
  the slot's claim from the old core to the new one, or releases it.
- **Deletion.** The slot's claim is released in `ssKernelCleanup`, which already retires the slot under the same lock.
  Between the delete call and the cleanup, the core stays reserved, so services return to it only after the cleanup.

When a count crosses between zero and one, the code recomputes the service mask. If the mask changed, it stores the new
value with release ordering, while still holding the lock.

### How the mask reaches running services

After the caller leaves the administration lock and restores its interrupt mask, it publishes one control request to
each slot in `ssKernelServiceSlots`. Each publication is the ordinary path that `vTaskCoreAffinitySet` uses: a
descriptor pin, the slot's control FIFO, one release store, a hint and an SGI to the owner core. The mutation callback
of this request, `SS_K_SERVICE`, does two things. It checks that the slot is still in `ssKernelServiceSlots`, and it
sets `state->affinity` to the value of `ssKernelServiceMask` at that moment, rather than a value the caller carried.
Two concurrent claim changes can publish in either order: every publication after the last mask store writes the last
mask, so the final state is the same. A publication that finds the slot removed from the set changes nothing, so it
cannot overwrite an explicit affinity.

The owner core applies the request with the existing code. `ssKernelApplyMasked` finds the core ineligible. A queued
task leaves the ready list at once. A running task is parked, and the same interrupt exit selects another task:
`ssKernelSwitch` saves the frame and does not requeue a task whose detach is pending. The control layer then moves the
task through the acknowledged transfer to `destination()`, the lowest eligible core, which is core 0. Idle pull later
spreads it again among eligible cores.

The task that narrowed the mask waits for each changed request with `ssKernelWait`, with interrupts enabled and no
lock held. It waits only on the pin call: `vTaskCoreAffinitySet`, or the creation call of a pinned application task.
When that call returns, no floating service runs on the claimed core or waits in its ready lists. A call that widens
the mask, which is an unpin or a deletion, does not wait.

Before the scheduler starts, which covers an application's init hook, the boot path of `ssKernelCommand` applies the
changes. Nothing waits, because no service has run yet.

### Cost

**Pin call, only when the reservation changes.** The call takes the administration lock once. It then publishes one
control request per floating service, about 15 at most in the full OS image and fewer in an image that starts fewer
services. The estimate per publication is 500 to 1,500 cycles. That is the SGI with its barrier, measured at 454 cycles
median, plus the slot FIFO and one release store. So the publications cost about 4 to 13 µs at 1794 MHz, unmasked
between requests. The eviction wait comes on top. For a service that is running on the core, it is one maintenance
pass, the service's longest preemption-disabled span, a transfer and an adoption. The span is unmeasured. Both numbers
are estimates for stage 1 to measure.

**A pin that changes no reservation** costs the administration lock and a count update. Examples are a second task
pinned to a reserved core, or a pin to core 0 or to an A76 core.

**Creation of any task** gains a few loads and stores inside the administration section that `ssKernelAddTask`
already holds with interrupts masked. The added work is bounded: at most one count update and one eight-entry mask
recomputation.

**Hot paths gain no instruction.** The wake path, `ssKernelMakeReady` and the remote wake through the outbox are
unchanged. So are the context switch, the local timer, CPU0's tick and the band masks. They read each task's affinity
word, which they read today, and they never read the claim state. No scheduler-state lock is added to local wake or
context switch, which the [partitioned scheduler](scheduler-partitioned.md) requires.

**Idle pull runs more often.** A floating service is migratable, so a core where one waits behind a running task
publishes nonzero `pull_targets` and reads the idle bitmap. Its targets never include a reserved core, because the
service's affinity excludes it. An idle reserved core keeps today's behaviour: its `ssKernelPullIdle` scan finds no
owner that targets it, and it requests nothing. Each pull is an acknowledged transfer. The default fork measured 3,939
to 6,722 pulls per 25 s under the mimus load (evidence entry `1793617020998598953-a6ecdfc1`). The cost of one transfer
is unmeasured.

### Invariants

1. Core 0 is in every service mask.
2. After its last acknowledged update, a floating service's affinity equals the service mask. A service never becomes
   ready on a core outside its affinity: `ssKernelMakeReady` already enqueues only on an eligible core.
3. When a pin call returns, its core runs no floating service and holds none in its ready lists or detached sets.
4. No claim state is read on a wake, context switch, tick or idle-pull path.
5. Claim and service-mask changes take the administration lock before any slot's control FIFO, and they never hold
   the lock while waiting for an acknowledgment.

A reservation isolates a core's execution, its interrupt deliveries and its private L1 and L2 caches. It does not
isolate state that every core shares. One such state is the two global object locks and the public critical-section
lock. With services on several cores, more than one service can hold or wait for those locks at a time, which today's
placement on core 0 prevents. The other is the shared L3, which the approved
[L3 way-group partition](scheduler-realtime.md#a-declared-real-time-core-set-keeps-a-private-l3-way-group) covers. The
board runs in stage 3 measure the lock wait on reserved cores for this reason.

## Interrupt routing per owner

### Choice: routes stay where the table puts them; a floating owner takes a cross-core wake

A floating owner's interrupt stays routed to core 0. Its handler runs there and wakes the owner on whatever core the
owner occupies, through the ordinary notification publication and an SGI. A bound owner's interrupt stays routed to its
own core, as today. No route changes while the scheduler runs.

The choice follows from the interrupt rates against the cost of a cross-core wake. A local wake enqueues the woken task
on the handler's own core, and the same interrupt exit selects it. A cross-core wake adds three costs:

- **The publication on the handler's core:** an outbox entry and the SGI. The SGI write with its barrier measured 454
  cycles median (`1794502169612799798-8aea3851`). A release to CPUs 2 to 7 averaged 258 to 262 cycles, at most 366
  (`1794642926946693792-c3a22eb5`, `1794644716545175948-2ce0b5a1`).
- **The service pass on the owner's core:** 959 to 1,279 cycles at the median, plus exception entry and exit.
- **The wake from WFI,** when the owner's core is idle. This is unmeasured.

Summed, the parts come to about 1,500 to 2,000 cycles, or 0.8 to 1.1 µs at 1794 MHz, before the WFI exit. This is an
estimate from separately measured parts. No run has yet timed the same wake local and remote (stage 3 does).

| Device | Measured rate | Cross-core cost at that rate | Owner class |
| --- | --- | --- | --- |
| SD (193) | about 390 interrupts/s: 4,615 interrupts in an 11.81 s read of 512 MiB (`1794487832614151591-483ff689`) | about 0.04% of a core; under 1.1 µs added to completions whose budgets are milliseconds | floating |
| Thermal (71), RTC (228), I2C, UART, headset UART (35), G2D (83), video decoder (81), DMA0 (143) | not recorded; one interrupt per transfer, alarm or sample | at most about 0.1% of a core at 1,000/s | floating, or bound to core 0 |
| USB2 host (187), radio SDIO (194) | not recorded; a high-speed USB stream completes at most once per 125 µs microframe, 8,000/s | at most about 0.9% of a core at 8,000/s | floating |
| GPU (95) | about 9,558 jobs/s (`1794707177945351013-cb244af9`) | about 1% of a core | bound to the grant core |
| NPU (97) | 143,000 to 177,768 jobs/s; whether each job raises one interrupt is unconfirmed | about 11 to 20% of a core, and about 1 µs on a 5.63 µs job | bound to the grant core |

Routing each interrupt with its owner was the other option, and the table rules it out for floating owners. It would
need a writable route table, a run-time `GICD_IROUTER` write at EL1 and a device-specific handshake on every
migration: mask the source, drain the active interrupt, reroute, then unmask. Idle pull moves tasks hundreds of times
per second under load. The handshake would add device work to the scheduler's transfer path and couple the scheduler to
every driver. That would save about 1 µs per interrupt on devices whose rates make it worth less than 1% of a core. The
two devices whose rates do matter, the NPU and the GPU, are bound to the application's core with their routes, and
they stay that way.

### Requirements for an owner to float

An owner may float only when all four hold. Owners that fail one stay bound to their route's core until they are
changed:

1. The handler wakes the owner with a notification or another kernel object, so the wake works across cores.
2. The owner and the handler exclude each other by a cross-core form. Allowed forms are the kernel critical section on
   both sides, atomics, or the distributor enable bit (`gicv3_spi_mask` and `gicv3_spi_rearm`) with a check that the
   interrupt is not active. A local interrupt mask alone excludes nothing across cores.
3. The owner makes no `portGET_CORE_ID()` test for correctness.
4. The owner relies on no per-core register state, such as `SCTLR_EL1.UCI` or a core-local timer.

Under these rules I2C and serial stay bound to core 0. Their owners' critical sections exclude the handler only on the
same core. They gain nothing by moving, since their handlers wake the application directly and the owner only opens,
starts, aborts and closes. Making them float would need a per-bus lock taken by both sides.

### Route checks after the change

- **`a733_irq_table_dispatch` and the status-4 stop.** Unchanged. A fixed route means an interrupt always arrives on
  its table core.
- **`os_npu_irq_bind`, the NPU callbacks' core test, `npu_service_bind_irq`, the queue claim and
  `checks/latency-npu.py`.** Unchanged. The NPU owners remain bound to the route core, because the queue's lock and
  `SCTLR_EL1.UCI` are per-core. The board failure that prompted this concern is entry
  `1794766775350069931-da297888`. There, the route table and the owner affinity were compiled from different values of
  `OS_NPU_CORE`; the link-time comparison in `checks/latency-npu.py` already refuses that case. A future design that
  moves the NPU owner would have to change the grant core before the scheduler starts, where the bind runs today.
- **The GPU route check (`gpu.c:693-695`).** Unchanged; the GPU service is bound.
- **`a733_radio_events_begin`.** The `portGET_CORE_ID()==0` test goes. The `IROUTER<194>==0` test stays: it checks the
  route, which does not move.
- **`checks/qemu-os-boot.py` (`thermal_cores`, `sdowner_cores`) and the source-text pins** in
  `checks/event-misc-radio-wiring.py`, `checks/resident-linked.py` and `checks/power-domains-tree.py`. These change to
  require the service-mask marker for floating owners and the explicit core for bound ones.
- **A new host check, `checks/service-placement.py`.** It reads the linked image's route table and the affinity
  argument of every service creation. It refuses three cases. The first is a floating owner whose route core is not
  `A733_SMP_SERVICE_CORE`. The second is a bound owner whose route core differs from its affinity, which generalizes
  the placement refusal of `checks/latency-npu.py` to the GPU and to every owner. The third is a service that is
  neither floating nor in the bound list that the check keeps, each entry with its reason. Mutants with a moved route
  and with a floating owner that keeps a core test must fail it.

## What stays on core 0, and why

- **The tick (PPI 30).** Core 0 alone advances global time with one writer and an atomic increment
  (`ssKernelTick`). `platform_tick_setup` asserts that it runs on core 0. CPUs 1 to 7 already arm their own one-shot
  timers for their deadlines. The tick needs one fixed core, and core 0 is the one core that no reservation removes.
- **Precise-deadline expiry (PPI 27).** The 16-slot deadline table shares core 0's compare
  (`sunstone_deadline_wait_until`). Owner-local precise waits are open work in the scheduler-waits workstream. Until
  they land, every precise wait of a floating service expires on core 0 and wakes the service across cores. This is
  correct today, and it adds about the cross-core cost above to each deadline wake.
- **The supervisor.** The CPU return's close sequence runs on it. It notifies the terminal tasks of cores 1 to 7 and
  then its own core's terminal last, so the priority-7 terminal cannot preempt the other seven notifications
  (`cpu-return.c:322-327`). The sequence fails with `0x73f` on any other core. The supervisor also restarts WDT0, and
  it must never compete with a reserved core's work.
- **The PMIC owner.** No code requires core 0 for it. It is a tick-paced poller and the sole owner of the PMIC bus,
  which sets the CPU rails. It stays bound because moving it gains nothing measurable, and floating it would put a
  periodic poller on unreserved cores where an application's unpinned tasks run. It meets the floating requirements,
  so it can float later if a measurement shows a reason.
- **The RTC owner.** No code requires core 0 for it either: its handler masks the line and uses atomics. It stays
  bound for the same reason as the PMIC owner. Alarms are rare, so moving it changes nothing measurable.
- **The interrupts of floating owners.** They are routed to core 0 because core 0 is in every service mask. So a
  handler's masked time and its cache footprint never land on a reserved core.
- **The I2C and serial owners.** They stay until each has a cross-core exclusion with its handler (see above).

Core 0 is not held to the real-time bar (ruling of 2026-11-14, [handoff](../handoff.md)). It is still measured and
reported.

## How to judge it on the board

Every run uses the approved operating points: CPU-L 1794 MHz, CPU-B 2002 MHz, DRAM 2040 MHz. Every comparison pairs a
candidate image with a control built from the same recipe on the base commit. The control places every service on
core 0, which is today's placement. Each figure is the maximum over three runs unless stated. A run's prediction goes
in its evidence record before the run.

### With no pinning

This shows whether spreading services helps when no application reserves cores. The image runs a test application
with three parts:

- One probe task pinned to core 0, so that core 0's worst busy wake is measured. A claim on core 0 reserves nothing.
- Streams pinned to cores 6 and 7. A76 claims do not affect the service mask.
- Services under load during the busy phase: an SD read through the storage service, a USB transfer through the host
  owner, and NPU jobs through the queue.

Cores 1 to 5 are left unpinned. One fix comes first: core 0's samples must include releases that find it busy. Today
`admitted` in `apps/latency/workload.c` drops them, so core 0's wake latency under service work is unmeasured (open
item 12 of the [latency status](../status/latency.md)).

Measured, candidate against control:

- **Service wake latency.** For the SD owner, the time from the SD handler's entry to the owner running, as p50, p99
  and maximum. Prediction: the median rises by 0.5 to 2 µs, the cross-core wake. A rise above 5 µs would mean the
  cost model above is wrong.
- **Throughput.** SD read MB/s, USB transfer rate and NPU jobs/s. Prediction: SD and USB within 2%, since bus time
  limits them. The NPU rate should be unchanged or higher: its owner and producer stay on the grant core, which the
  producer claims.
- **Core 0's worst busy wake.** Today it is 42.33 to 50.79 µs across the three stage-3b runs (entries
  `1794768349005512237-d9663a1e`, `1794768381004364085-1649bff4`, `1794768411282102304-ff080e61`). Prediction: lower,
  because fewer services run there. The size of the drop is uncertain.
- **Where services ran.** The per-core run counts that `sd_owner.c` and the radio already record, and a count of
  idle-pull transfers of service tasks.

### With cores reserved

- **Every core reserved.** The cores 1-7 bar image (`ret-latency-bar` in `tools/gate_images.py`) pins a probe to every
  core and streams to cores 4 to 7, so every core is claimed and the service mask is core 0 alone. The candidate passes
  when each of cores 1 to 7 has a worst busy wake, as the maximum of three runs, no more than the baseline's maximum
  plus 1 µs. This shows that the mechanism costs nothing when every core is reserved.
- **Some cores reserved, services active beside them.** The new recipe has probes pinned to cores 1 to 3 and streams
  pinned to cores 6 and 7. Cores 4 and 5 are unpinned. SD reads and USB traffic keep the floating services busy on
  cores 0, 4 and 5 through the busy phase. Cores 1 to 3 pass when each has a worst busy wake, as the maximum of three
  runs, within the control's maximum plus 1 µs. The run also reports the task-lock wait maxima on cores 1 to 3, the
  shared-lock risk named under the invariants.
- **A claim at run time.** In the same image, a task pins itself to core 4 during the busy phase while a service runs
  there. Measured: the pin call's duration; the time until the last service leaves core 4; and core 4's first wake
  after the call returns, judged against cores 1 to 3. Prediction: the call takes 5 to 50 µs, depending on the
  evicted service's preemption-disabled span.

## Staged implementation

### Stage 1: the mechanism, with today's placement in every image

- **Changes.** The claim state, the service set, `SS_K_SERVICE`, the pin-call wait and `SS_AFFINITY_SERVICES`, in
  `kernel/scheduler/freertos.c` and the creation and affinity wrappers of `patches/freertos-partitioned-api.patch`.
  `os_space_default_affinity` returns the service marker for kernel tasks. Both OS platforms' `FreeRTOSConfig.h` set
  `configSS_RESERVED_CORES` to cores 1 to 5, so the service mask is core 0 alone and every service runs where it runs
  today.
- **Checks.** `checks/os-space-create.c` updated for the marker. A new case in the linked eight-core QEMU fixture
  (`checks/scheduler-control-linked.py`), built with no build-time reservation, covers these behaviours:
  - a pinned application task evicts a running and a queued service before its pin call returns;
  - an unpin and a deletion widen the mask;
  - concurrent pins from two cores end with the right mask;
  - an explicit `vTaskCoreAffinitySet` on a service survives a later broadcast;
  - idle pull never moves a service onto a reserved core.

  The perturbation sweep adds a site between the mask store and the publications.
  `checks/tick-footprint-budget.py` must show an unchanged tick footprint. `checks/scheduler-kernel-api-audit.py` must
  accept the changed wrappers.
- **Done.** The checks pass, and the OS image's placement is unchanged. `checks/qemu-os-boot.py` still reads
  `thermal_cores=='1'` and `sdowner_cores=='1'`. No board run is needed, because no image places a task differently.

### Stage 2: owners made placement-independent, still on core 0 on the board

- **Changes.** The floating owners in the inventory switch to the service marker. These are the DMA owner's
  configured affinity, `os-g2d`, `os-video-decode`, `large-load` and the radio and USB2 owners in IRQ images. The radio
  owner's core-0 test goes. `checks/service-placement.py` is added. The source-text pins and the QEMU core checks move
  to the service-mask rule.
- **Checks.** `checks/service-placement.py` with its mutants. A QEMU OS boot built with `configSS_RESERVED_CORES` 0
  runs each floating owner with its handler on core 0 and the owner on another core. Its result records the cores each
  owner ran on.
- **Done.** Every floating owner passes on QEMU with services spread over cores 0 to 5. The A733 images still reserve
  cores 1 to 5 at build, so board placement is unchanged.

### Stage 3: services spread on the board

- **Changes.** The A733 OS image sets `configSS_RESERVED_CORES` to 0. The no-pinning and partial-reservation recipes
  are added to `tools/gate_images.py`. `apps/latency/workload.c` samples core 0's busy releases.
- **Checks.** The board runs of the previous section, three of each, against controls built from the stage-2 commit,
  with an evidence record per run.
- **Done.** Cores 1 to 7 pass the bar in the all-reserved image. Cores 1 to 3 pass it beside active services in the
  partial image. The service wake latency, the SD, USB and NPU rates, the pin-call and eviction times, and core 0's
  worst busy wake are recorded against the control. A regression in a throughput figure without an explanation blocks
  the landing.

## Decisions for the owner

1. **A claim moves OS services only.** The application's own device owners stay on its grant core. The NPU owners and the GPU service stay on the
   core that the application's grant names, even when the application pins a task to that core. The NPU queue needs
   this: its producer must share a core with the NPU interrupt.
2. **Some owners stay bound to core 0:** PMIC, RTC, I2C and serial. The PMIC and RTC owners could float now, and I2C
   and serial could float after a per-bus lock is added. None gains a measurable benefit from moving.
3. **A pin call waits until services have left the claimed core.** The alternative is to return at once and let
   services leave at their next maintenance entry. That makes the call faster but leaves a window of tens of
   microseconds in which a service can still run on a reserved core.
