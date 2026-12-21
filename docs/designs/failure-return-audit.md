# Registered owners govern halt and reboot

The [stop supervisor](../../apps/os/cpu-return.c) drives the
[registry](../../apps/os/quiesce.c) in six classes. It publishes each class's
deadline before releasing its requests. The same request publication
covers the entire class, including radio and Bluetooth, which share a task.
Only the authorized owner task performs hardware operations.

- **PENDING** holds the next class. Each owner has its own bound, defaulting
  to three seconds. The shared deadline for the class is the largest of
  those bounds and can grow once an owner counts its outstanding work.
- **DONE** records the owner's stopped proof. Subsequent passes may check
  the proof again and an owner can replace it with FAULT after a late
  failure. Completion cannot overwrite FAULT.
- **FAULT** retains the first failure and permits later classes to run. At
  an overrun the supervisor records an expired owner's progress, marks it
  FAULT and advances. An owner that proves local containment can also
  satisfy the earlier-class drain check that authorizes thermal shutdown.

The [stop ending](failure-return.md#the-ending) explains what the supervisor
keeps alive at a halt and how a subsequent reboot resumes the stop.

## Every started owner has a verdict

| Class | Owners and retirement |
| --- | --- |
| Application work | The scheduler suspends application-tagged tasks, including tasks created by the application after its main task starts. Tasks holding an OS mutex or counted OS lock remain runnable until they can release it. DONE requires the scheduler's stop pass to find no outstanding task. An overrun records the latest application progress. |
| Queues | The GPU closes admission, retires outstanding work and parks its worker. The NPU requests terminal STOP under a deadline and checks its report and native retirement. The storage service closes admission and drains accepted requests. Its pending writes determine its stop bound. |
| Devices | The USB host drains and halts xHCI, retires its interrupt and waits for Type-C source stop. The Bluetooth controller closes UART1 before radio powers down the shared module. Radio retires SDIO and its power requests. I2S capture and DMA retire transfers and interrupts. The SD owner closes the card interface once the storage transaction state permits it. I2C, serial, RTC, ADC, SPI, high-speed I/O, G2D, the video engines, PCIe/NVMe, camera, display and the cryptographic engine use device-owner stop paths for their resources. Unopened services complete without starting hardware. |
| CPU clock | The thermal task finishes its active transition and lowers CPU-B through the boot operating point before publishing DONE. |
| Thermal | The supervisor authorizes converter shutdown after the earlier classes are drained or physically contained. If they are not, the thermal owner records a fault and the reset can still proceed. |
| PMIC | The PMIC task checks for held or failed state, retained platform locks, busy request slots, borrowed IDs and held mutexes. It publishes DONE or FAULT and parks in either case. |

USB0 serves the console and carries the final reply throughout the stop.
The supervisor excludes it from device retirement. EL3 attempts the
electrical disconnect at the end of the boot.

A halt still serves the console after an owner overruns or a fault leaves
retirement unproved. USB0 refuses memory readback in either case. The
runner records the refusal and requests a reset.

## A faulted device service closes before it reports

An operation fault is recorded in the device service's own diagnostics.
The owner refuses new work and performs the service's close sequence from
the observed hardware state. A hardware master must stop before its
mappings, DMA buffers or leases can be released. The device owner's
completion result gives the supervisor one publication for the close,
so it cannot combine a new phase with an old close status.

If the close succeeds, the owner can report DONE and preserve the operation
fault. A close that cannot establish the required state retains resources
and records FAULT. An interrupted SD write, a held buffer or an uncertain
DMA drain can leave ownership unproved. The reset is bounded even then.
A stop fault records the uncertainty and supplies no proof of filesystem
consistency or safe retirement of external devices.

## Physical qualification

The December 20 [USB records](../evidence/usb.jsonl) demonstrate returned
bench captures with a webcam unplug and replug during streaming
(`1797789738527875870-cdafeb12`) and with USB keyboard input
(`1797791610197313000-702ae108`). The December 9 [serial loopback
record](../evidence/buses-rtc.jsonl) (`1796806127183691550-b6749b07`)
demonstrates UART2 and S_UART0 and normal return under its older image.
The [failure-return records](../evidence/failure-return.jsonl) cover
three older application failures after GPU compute, with an open NPU
queue, and after a 512 MiB storage read. Those images retired and returned
through the DRAM-preserving warm path. These records do not exercise the
current stop's application-fatal path, forced overruns or every EL3 reset
fallback.

Unattended operation needs physical fault and recovery coverage beyond
normal bench completion. A useful next run would isolate an owner overrun
and verify its recorded verdict, reset cause and next boot before
repeating with a retained PMIC request or a failed software reset. The
same run can verify that USB0 refuses memory readback after an overrun.
Before qualifying the PMIC restart fallback, EL3 needs an explicit ownership transfer from the OS and
a check that other cores cannot access S_TWI0. The current fallback tests
the controller's idle register state only.

## Other actors preserve the failure window

A device fault while the OS is serving can make its own service
unavailable while other services continue. Application and fatal paths
close board admission and stop watchdog renewal. Thermal monitoring
remains live during halt and can escalate to a FEL reset. A hang that
prevents supervisor execution relies on the watchdog armed at boot.

## Fault records identify owners without losing their original diagnostics

Each descriptor records its first site, value and caller in RAM. The
registry notes recorded faults in fault-number order so a consequence can
wait for its cause, and flushes available notes at the end of the stop.
RTC retains the first note. For a fault held by the stop, the note's
`QUIESCE` group identifies the owner and the original group and detail.
[The breadcrumb decoder](../../tools/a733-crumbs.py) prints these fields.

The EL3 stop record carries its target and overrun, owner fault and
unparked-core flags. When the RTC words are available, EL3 also stores the
owner fault mask and the radio state. The per-owner RAM records disappear
with DRAM at reset.

## Checks cover every registration

[The registry check](../../checks/os-failure-step.py) exercises ordered
requests, completion races and fault retention. It checks that the
registered callbacks do not directly call the platform exit. [The stop
check](../../checks/os-stop-supervise.py) runs the supervisor and application
stop step against the production registry with modeled hardware. The
individual owner checks exercise their drains and failure paths. Physical
quiescence and reset remain properties of the board and its attachments.
