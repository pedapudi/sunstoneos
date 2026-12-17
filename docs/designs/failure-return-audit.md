# Registered owners govern the return to the boot ROM

Status: **implemented and host-tested**. Thirteen registered owner identities cover
the OS's services, device classes and card storage.
Selected GPU, NPU and storage-read failures return to FEL without a watchdog
reset; [the failure-return record](../evidence/failure-return.jsonl) defines their
physical scope. USB and radio failure-injection stages await reviewed USB launch
admission facts. Audio and headset accessory-dependent qualification remains open.

A failure window starts when `failure_claim` publishes `failing` and ends at the
ROM return or the shared three-second limit. The application failure leaves
`board.fatal` clear. The supervisor requests bounded owner steps in order through
[the registry](../../apps/os/quiesce.c). Each step reports DONE, PENDING or FAULT.
Hardware operations execute on their existing authorized tasks.

DONE requires the owner's stop proof. PENDING holds the next order class. FAULT
records the error and permits later classes to run, while keeping terminal
release blocked. Faulted owners retain their resources. A completion publication
cannot overwrite FAULT. This distinction preserves DMA memory and storage when
cleanup cannot establish that the hardware stopped.

After DONE, the supervisor continues bounded observations of each stopped proof
until terminal release. A late NPU interrupt or worker fault revokes DONE through
the registered callback. Completed callbacks do not restart shutdown operations
or clock work. FAULT is final.

## Every started owner has a verdict

Owners in the same class receive one collective request publication before any
of their tasks can observe it. This matters when radio and headset share a task.
Registrations precede service startup. Lazy storage startup also checks the
request before touching hardware and waits for concurrent mailbox publishers.

| Owner | Admission source and order | Return behavior | Verdict and remaining gap |
| --- | --- | --- | --- |
| NPU | NPU open (`ss_npu_open`); application queues | The stop's application step parks the application, so the NPU's step asks the NPU's own terminal STOP (`os_npu_thermal`, as a CRITICAL reading does): the worker drains or cancels the admitted job in hardware by the stop's QUEUES deadline, then the client, the queue's sole owner, fails and closes the queue and stops the NPU. A finished application closed it in `ss_finish`. Retained native callbacks park their task and publish FAULT. | DONE requires the stopped report and native retirement proof. Forced recognition failure with an open queue is board-qualified. Every OS submission carries a submit deadline (`call` in `apps/os/npu.c`), so the terminal STOP covers each admitted job (`runtime_thermal_stop`). |
| GPU | GPU queue open; application queues | Closes queue admission, finishes accepted work on the worker, acknowledges completed outputs and executes CLOSE/PARK. | DONE requires a suspended worker and native stopped proof. The selected compute failure is board-qualified, including its abandoned output receipt. Reserved, locked or lost ownership remains FAULT. |
| USB host | USB host service open; device owners | Closes class admission, drains and halts xHCI, retires its interrupt, revokes stopped transport loans, restores the local platform and waits for Type-C source stop. | Host-tested DONE requires every stop proof. Active borrowed JPEG work or uncertain controller, interrupt or source state remains FAULT. An empty-port diagnostic stops before xHCI starts and cannot qualify controller drain. |
| USB0 device | USB0, a core service; device owners | Atomically seals startup before inspecting the original provider state. Stop guards and the provider failure hook record their reason and park during a return window. | Host-tested DONE requires no startup, token, PMIC request, provider fault or controller access. Any claimed startup or uncertain state remains FAULT with resources retained. Returning USB0 stop remains excluded; enabling it requires earlier registration and a proven native close path. |
| Radio | Radio service open; device owners | Drains the accepted SDIO operation, stops partial startup or a scan through DOWN readbacks, and erases permitted credential copies. Shared Bluetooth must release the module before physical shutdown. | Host-tested DONE covers partial startup, scan-only shutdown and association shutdown with no outstanding transport, PMIC request or credential; association also requires the crypto engine (CE) drained, reset-held and gated, its token released and its page freed. A failed scan station closes before it reports. Its failure shutdown drives PM1 low, retires the SDC1 interrupt, gates the module and bus clocks with the reset asserted, and powers BLDO5 off and reaps the PMIC request, each read back. The return then completes with the fault in the radio record, after the association stage's CE retirement and the credential wipe. The SDIO host moves data through its CPU FIFO with DMA disabled, so a transport fault leaves no bus master to stop first. A shutdown step that does not read back keeps FAULT with the failure site, and so does a headset session, whose Bluetooth client never released the module before that shutdown. Full station and entropy-only ownership retain FAULT value `0x905`: their CE retirement is unproved. |
| I2S audio | Capture open (`ss_capture_open`); device owners | Returns borrowed periods, cancels, drains, reaps and closes capture; retires the DMA worker and interrupt; verifies the controller; then retires local and shared audio leases. | Host-tested DONE covers partial startup and complete capture. Uncertain drain or a conflicting shared clock consumer retains FAULT. |
| Bluetooth headset (retired 2026-12-13; the Bluetooth controller closes UART1 before the radio quiesce powers the module down, `apps/os/radio.c`) | Headset grant; device owners | Closes capture and protocol channels, completes HCI Reset, waits for the module owner to assert and verify PM2 reset, then drains and closes UART. | Host-tested DONE requires every protocol, peer-stop and UART proof. Profile version 4 supplies explicit PM2 authority; legacy profiles retain FAULT. Returning headset admission remains excluded pending physical qualification, including the reset route and an attached headset. |
| SD storage | The SD and storage core services; device owners | Finishes the issued transfer, refuses further requests and uses its own transaction record to decide whether native close is safe. | DONE covers reads, untouched write sessions and completed consistent transactions. Unsafe phases immediately publish FAULT with the session ID and detail `0x921` through `0x92c`. Failure after a verified 512 MiB read is board-qualified; interrupted filesystem writes are not. |
| DMA | DMA copy open; device owners | For a parked application, the pool's return first abandons its client (`dma_service_abandon`): the worker cancels its running copy, waits for the drain, reaps, closes its channel and drops its uncollected reply. Then it stops admission under the sender reservation and retires the idle worker queue, interrupt and controller through read-only final verification. | Host-tested DONE requires closed channels, no queued request or uncollected reply, and the admitted cold or adopted controller state. Closed streams are supported. Device memory and its platform reservation remain held through FEL. Active or abandoned work retains FAULT. |
| G2D | G2D open; device owners | A failed open or operation records the failure with the OS (the service becomes unavailable) and its owner task closes the engine at once, in the vendor's order, touching engine registers only while the bus clock and reset read open. An engine that may be running is stopped with the vendor's AHB reset pulse and read idle before master 10 is detached ([docs/g2d-os.md](../g2d-os.md#operations)). A close that failed is tried again by the application's close and by the stop. | DONE when every close step reads back; the fault stays in the application's record. A failed close step publishes FAULT (site `0x931`). Host-tested by [os-g2d-fault-return.py](../../checks/os-g2d-fault-return.py); the owner's queue and stop by [device-owner.py](../../checks/device-owner.py). |
| I2C | Opened I2C buses; device owners | Closes each open bus on its owner task: controller reset, pins and clock returned. | Already follows the rule below. An open that fails is undone through the same teardown and leaves the bus CLOSED with its fault in `ss_i2c_info`; a timed-out transfer is aborted with the bus still open. A bus is FAULT only when a teardown step fails, or when the pin manager returns RECOVERY at the open: every RECOVERY marks the manager failed, and a failed manager refuses the pin release that the close needs. Either way the close cannot complete, so `0x911` is published, after every other bus has been closed, with the first retained bus, its step and its detail. |
| RTC | every image; device owners | A fault that the close can settle is closed by the owner task within the call that met it (an armed alarm cancelled through `a733_rtc_finish`, INTID 228 masked, the clock lease released); a stop closes an open service the same way. | The close settles a fault when the driver holds no uncertain write: the driver is not RETAINED, or it was RETAINED by a read-only operation (the open, step 2; a calendar read, steps 4 and 5) with no alarm owned. The step is in `ss_rtc_fault`. A driver RETAINED after a write (calendar, alarm, acknowledgment, crystal selection) or a failed close step keeps the service retained and publishes FAULT (`0x921`), once. An invalid calendar or alarm delay is a refusal. Host-tested by [os-rtc-fault-return.py](../../checks/os-rtc-fault-return.py). |
| ADC, SPI, deinterlacer, PCIe with NVMe, camera and display | Each service's first open; device owners | The owner task finishes the call it is running, then closes its device (`apps/os/device-owner.c`): a running NVMe drive gets its normal shutdown before the port goes into reset, a camera stream and the display end, and later calls return -1. | DONE when every step of the close held, or when the service was never opened. The PCIe owner's bound covers a command that is running, the two queue deletions and the drive's own reported shutdown time. `checks/device-owner.py` and the services' own checks; no board run with a drive. |
| Video decode | Video decode open; device owners | A FAULT service gets one vendor-order close from its owner task: module gate, bus gate, reset, then PLL_VE0, writing only CCU words. A failure whose effect is unknown is not touched. | DONE when every close step reads back; the fault stays in the application's record. A failed close step or an uncertain failure publishes FAULT (site `0x941`). Host-tested by [os-vdec-fault-return.py](../../checks/os-vdec-fault-return.py). |
| CPU clock | Speed-bin top points; clock lowering | The thermal task finishes an active transition and lowers CPU-B through the boot-point return path. | DONE is published once. Subsequent passes perform no clock work; refusal publishes FAULT. |
| Thermal | Every OS boot; thermal stop | Continues readings until earlier owners drain. A separately published authorization permits bounded interrupt masking and converter stop. | DONE requires converter stop. An earlier device FAULT keeps sampling active and prevents thermal retirement. |
| PMIC | Every OS boot; PMIC stop | Its owner verifies idle slots, borrowed IDs and locks, publishes its result and parks. | DONE requires no held, retained or failed PMIC state. A refusal is recorded without closing board admission. |
| Per-core terminals | Every OS boot; last | The supervisor releases the eight terminal tasks only after every earlier owner reports DONE. | FAULT never authorizes cache, RAM or power ownership release. The shared timeout retains the watchdog ending. |

The six order classes are queues, device owners, CPU clock, thermal, PMIC and
terminals. Native hardware remains on its authorized owner task. The USB, radio,
audio, headset and storage retirement changes have design and code review for
simplicity, hardware performance and correctness. Their host evidence does not qualify
physical timing or fault recovery.

The supervisor publishes one absolute deadline before requesting any owner. It
allows at most three seconds.
Shared lock waiters recheck that deadline on each existing wait tick and after
acquisition; shared pin callbacks refuse register access after expiry. A startup
task that sees closing before the deadline is published yields without starting
more hardware work. Normal transaction deadlines remain in force when earlier.

## A faulted device service closes before it reports

A device service that enters FAULT after its first register write does not publish FAULT to the registry until a
close has failed. A FAULT owner blocks the terminal release (above) until the shared three-second bound, so a service
that publishes FAULT at once ends every run in which it failed at the watchdog reset (site `0x742`), and the
runner loses the run's DRAM and result record. The G2D stage-2 run and the decoder stage-1 run on port 3-1 both
ended this way after a fault that left their hardware idle.

The service behaves as follows:

1. The fault is recorded in the service's own fault record (step and word), which the application reads and returns
   in its result. The service keeps its leases and gates; it starts no new operation.
2. When the application closes the service, or when its quiesce step is first requested, the owner task runs the
   service's vendor-order close once, from the state the fault left. A step that needs a clock, a reset or a power
   domain runs only while that resource reads open. A master that may still be running is stopped, and the stop is read
   back, before any step that widens what it can reach: for example, a DMA master is reset or drained before its IOMMU
   master returns to bypass or its tables are freed.
3. When every close step reads back, the service is closed. Its quiesce step reports DONE without a fault note, so the
   failure return or normal return completes, and the fault reaches the host inside the application's record.
4. When a close step fails, the service stays FAULT with its resources retained, and its quiesce step publishes FAULT
   with the first fault's site and value. The run then fails at the bound.

The quiesce step runs on the supervisor's core while the owner task closes, so it decides from a single word that the
owner task publishes after writing the fault record: set when a close step fails, or when the fault is one the close
cannot settle. It never combines two words such as the phase and a "close started" flag. Two separate loads can fall
on either side of the close's stores in either load order, and the step then reports a fault while a close that will
succeed is still running. That report is sticky and ends the run at 0x742. The video decoder
check places the quiesce step at every point among the close's stores to the words it reads. A service on the shared device owner ([device-owner.h](../../apps/os/device-owner.h)) has no such words: its quiesce step reads the one result the owner stores when its close has ended (`os_owner_closed`), so there is nothing to place it among.

The video decoder and encoder services share this protocol through `struct os_device_fault` in
[apps/os/device-fault.h](../../apps/os/device-fault.h). The owner task writes the fault step and value, stores FAULT,
then stores the word `reported` with release order; the quiesce step loads `reported` with acquire order. The fault
note's value is `step << 24 | value` for these services and the G2D. [os-device-fault.py](../../checks/os-device-fault.py)
runs the helper on two threads, with the quiesce step's loads at every point among the owner's stores, and refuses
mutants in which the step reads the phase, `reported` is stored before the fault fields, or either order is dropped.

A service whose hardware cannot be stopped by its vendor close (an interrupted SD write transaction, active DMA work,
an unproved crypto-engine retirement) retains FAULT under step 4; the table above names those cases.

## Physical qualification

[The failure-return records](../evidence/failure-return.jsonl) qualify three
selected failures on port 3-3: GPU compute, NPU recognition with an open queue, and
failure after reading and hashing 512 MiB from storage. Each preserves its
expected application first record, reports no secondary owner fault, retires all
eight cores and returns to FEL without a watchdog reset. These cases establish
healthy-device retirement after application failure. They do not establish
recovery from a device fault or an interrupted filesystem write.

USB and radio failure-injection stages await reviewed USB launch admission facts.
The USB empty-port diagnostic can exercise partial startup and Type-C stop only;
started-xHCI retirement needs an admitted attachment. Audio and headset require
accessories for their external capture paths. Headset return also needs physical
version 4 reset authority ([Bluetooth return](bluetooth-return.md)). The pre-launch
host refusal in the record contains no native execution and supplies no
device-failure verdict.

## Other actors preserve the failure window

- The claim, application tasks and application fault stubs publish the first
  failure once. `ss_fail` and `ss_fail_value` use one failure-record path even
  when a return claim is refused; their fallback does not add a board note.
  Later application failures preserve the first record.
- The supervisor restarts the watchdog and enforces one three-second budget
  for the complete return. Each driver's per-operation timeouts continue to bound execution.
- Thermal and device interrupt handlers retain their existing source masking
  and notification protocols. An interrupt that proves lost device ownership
  publishes the owner's fault; it does not certify drain.
- Unexpected interrupts, stack corruption, masked scheduler contexts and EL1/EL3
  exceptions retain the exceptional endings described in
  [the return design](failure-return.md). They are not device stop proofs.
- Liveness renewal and application algorithms keep their own rules. This
  registry runs only after the supervisor begins closing.

## Fault records identify owners without losing their original diagnostics

Each descriptor keeps its first site, value and caller in RAM, with release and
acquire publication. The supervisor reports these records even when an earlier
owner remains PENDING. It also flushes available records at the global timeout.

The RTC retains one secondary record after an application first record, at level
`0xc`. Its group is `QUIESCE` (`0xc`); the separate USB0 guard group is `0xb`.
Bits 23:16 identify the registered owner. Bits 27:24 identify the original
failure group, and bits 11:0 retain its detail or
source line. The value and caller retain their original meanings. The descriptor
keeps the full original site, including auxiliary bits. The
[decoder](../../tools/a733-crumbs.py) prints the owner, source group and code.

Additional owner records remain separate in RAM; the limited RTC slot keeps the
first reported secondary fault. A watchdog reset invalidates those RAM records.
The original application failure remains in the application result record when
the image returns normally. Non-application first records retain the existing
RTC replacement policy.

## Checks cover every registration

`checks/os-failure-step.py` requires a registration for every actor and
executes the production registry. It checks ordered progress, collective request
publication, completion races, fault retention, later faults behind a pending
owner and the shared timeout. Removing each registration or inserting
`platform_exit` into each registered callback must fail the check. The source
scan covers direct callbacks; it is not a complete C call-graph proof.

The owner checks (`checks/os-quiesce-*.py`) exercise native adapters or extracted
production steps with modeled hardware. The USB0 check uses the actual provider
layout and registry. It tests both orders of starting and sealing the owner,
and protects provider memory against access after startup wins. GPU and DMA checks execute their actual
worker retirement paths under QEMU. The linked failure-return fixture executes
the image's claim, registry, supervisor and terminal code, with modeled hardware
and owner publications. QEMU OS boot covers startup, application faults and the
storage task composition. None of these host results establishes physical drain.
