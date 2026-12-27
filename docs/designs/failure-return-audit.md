# Registered owners govern halt and reboot

The [stop supervisor](../../apps/os/cpu-return.c) drives the quiesce
[registry](../../apps/os/quiesce.c) through six ordered classes (`OS_QUIESCE_WORK`
through `OS_QUIESCE_PMIC`). Before releasing stop requests for a class, the
supervisor publishes the class's absolute deadline (`stop_deadline`). One class
publication arms every peer in that class simultaneously, including Wi-Fi radio
and Bluetooth which share one task. Each owner's `step()` callback runs on the
supervisor without waiting, and only the authorized owner task performs
hardware operations.

- **`PENDING` (`OS_QUIESCE_PENDING`).** Holds later classes from starting. Each
  owner may declare its own `bound_us` or default to 3 s
  (`OS_FAILURE_RETURN_US`). The class deadline equals the largest bound in the
  class and can grow once an owner counts its accepted work.
- **`DONE` (`OS_QUIESCE_DONE`).** Records the owner's stopped proof. Later
  passes can re-check that proof, and a late failure can replace `DONE` with
  `FAULT`. Completion never overwrites `FAULT`.
- **`FAULT` (`OS_QUIESCE_FAULT`).** Retains the first failure and allows later
  classes to proceed. On an overrun, the supervisor invokes the owner's
  `expired()` callback to capture progress, marks the owner `FAULT`, and moves
  on. A faulted owner that previously called `os_quiesce_contained()` (proving
  its hardware block is in reset with gates off, or was never opened) satisfies
  `os_quiesce_drained_before()` for later classes such as thermal shutdown.

The [stop ending](failure-return.md#the-ending) explains what stays live during
a halt and how a subsequent reboot finishes the stop.

## Every started owner has a verdict

| Class | Owners and retirement |
| --- | --- |
| Application work (`OS_QUIESCE_WORK`) | The scheduler suspends all application-tagged tasks, including worker tasks created after `main`. Any task holding an OS mutex or counted lock stays runnable until it releases that lock. `DONE` requires the scheduler's stop pass to find no remaining runnable application task. An overrun records the latest application progress. |
| Queues (`OS_QUIESCE_QUEUES`) | The Graphics Processing Unit (GPU) closes admission, retires outstanding work, and parks its worker. The Neural Processing Unit (NPU) requests terminal `STOP` under a deadline and verifies its report and hardware retirement. The storage service closes admission and drains accepted requests, setting its stop bound from pending writes. |
| Devices (`OS_QUIESCE_DEVICES`) | The USB host drains and halts the eXtensible Host Controller Interface (xHCI), retires its interrupt, and waits for Type-C source shutdown. Bluetooth closes UART1 before radio powers down the shared module. Radio retires SDIO and its power requests. I2S capture and Direct Memory Access (DMA) retire transfers and interrupts. The SD owner closes the card interface once transaction state permits. I2C, serial, Real-Time Clock (RTC), ADC, SPI, high-speed I/O, G2D, video codecs, PCIe/NVMe, camera, display, and the Crypto Engine use device-owner stop paths. Unopened services report `DONE` without touching hardware. |
| CPU clock (`OS_QUIESCE_CLOCK`) | The thermal task completes any active clock transition and lowers CPU-B to its boot operating point before publishing `DONE`. |
| Thermal (`OS_QUIESCE_THERMAL`) | The supervisor authorizes sensor shutdown once all earlier classes are drained or physically contained. Otherwise the thermal owner records `FAULT` while allowing the reset to continue. |
| PMIC (`OS_QUIESCE_PMIC`) | The Power Management Integrated Circuit (PMIC) task verifies no held or failed state, no retained platform locks, no busy request slots, no borrowed IDs, and no held mutexes, then publishes `DONE` or `FAULT` and suspends. |

USB0 stays excluded (`os_quiesce_exclude(1u << OS_QUIESCE_USB0)`) so it can
carry the console reply and accept a follow-up reboot command during halt.
Exception Level 3 (EL3) performs the electrical USB0 disconnect right before
reset.

During a halt, an overrun or an uncontained fault still leaves the USB0 console
active so the runner can read status and send `reboot usb`, while USB0 refuses
`SS_HOST_MEMORY_OP` memory readback because unretired DMA masters could still
modify RAM.

## A faulted device service closes before it reports

When an operation fails during normal execution, the device owner records the
fault in its diagnostics, refuses new work, and runs its close sequence from
the observed hardware state. Any DMA master must stop before its mappings, DMA
buffers, or clock/rail leases are released. Because the owner publishes one
completion state for the close, it never mixes a new request phase with an old
close status.

If the close succeeds, the owner reports `DONE` while keeping the original
operation fault recorded. If closing cannot establish safe retirement (such as
an interrupted SD write, a held buffer, or an uncertain DMA drain), the owner
retains its resources and reports `FAULT`. The overall stop still finishes
within its bounded reset window, and the recorded `FAULT` marks that filesystem
consistency or external-device retirement was unproved.

## Physical qualification

The December 20 [USB records](../evidence/usb.jsonl) confirm returned bench
captures across a webcam unplug and replug during streaming
(`1797789738527875870-cdafeb12`) and with USB keyboard input
(`1797791610197313000-702ae108`). The December 9
[serial loopback record](../evidence/buses-rtc.jsonl)
(`1796806127183691550-b6749b07`) confirmed UART2 and `S_UART0` with normal
return on an older image. The
[failure-return records](../evidence/failure-return.jsonl) cover three older
application failures (after GPU compute, with an open NPU queue, and after a
512 MiB storage read) that returned through the retired DRAM-preserving warm
path. On the current path, removing the input from `hello-compute` on 3-1
retained application error 2 and reset to FEL (`1798402827326377332-1bc64370`).
The same [image ran again](../evidence/application.jsonl) after restoring the
input. With GPU failure injection after both clients submitted, the same
port retained application detail `0x770` and value `0x47505501` through reset
(`1798403271017822040-d0e35f18`). A [fresh GPU session](../evidence/gpu-compute-queue.jsonl)
completed on the next launch. Submission establishes acceptance only.
The fatal path yielded no pre-reset DMA or retirement evidence. Forced
overruns and EL3 fallbacks remain open.

Unattended operation requires physical fault and recovery evidence beyond
nominal bench completion. A focused next test should inject an owner overrun to
verify the recorded verdict, USB0 refusal of memory readback after overrun,
reset cause, and subsequent boot, then repeat with a retained PMIC request or a
failed software reset. Before qualifying the EL3 PMIC restart fallback over
`S_TWI0`, EL3 needs an explicit ownership transfer from the OS and verification
that no other core can access `S_TWI0`, because the current fallback checks
only `S_TWI0`'s idle register state.

## Other actors preserve the failure window

A contained device fault during normal operation marks that device service
unavailable while other services keep running. Application failures and fatal
core faults close board admission and stop watchdog renewal. Thermal monitoring
stays active during a halt and can escalate to a critical-temperature FEL
reset. A hang that stops the supervisor relies on the hardware watchdogs.

## Fault records identify owners without losing their original diagnostics

Each `struct os_quiesce` descriptor stores its first fault `site`, `value`,
`caller`, and monotonic `fault_order` in RAM. The registry tracks fault numbers
1 through 64 so knock-on faults wait for lower-numbered root causes before
claiming the single RTC first-fault slot, and flushes all remaining notes at
the end of a stop. For faults held by a stop, `os_quiesce_note_recorded()`
wraps the note in breadcrumb group `QUIESCE` (`0xc`), preserving the owner ID,
original group, and detail so
[the breadcrumb decoder](../../tools/a733-crumbs.py) prints both.

The EL3 stop record encodes the stop target plus overrun, owner-fault, and
unparked-core flags in `LAST`. When neither `FAULT` nor an application `RSLT`
occupies `ESR`/`ELR`/`FAR`, EL3 stores the `os_quiesce_faulted()` owner mask in
`ESR`, the radio state in `FAR`, and `'STOP'` (`0x53544f50`) in `ELR`. Per-owner
RAM records are lost with DRAM on reset.

## Checks cover every registration

[The registry check](../../checks/os-failure-step.py) verifies ordered class
requests, completion races, fault retention, and that registered callbacks
never call `platform_exit` directly.
[The stop check](../../checks/os-stop-supervise.py) runs the supervisor and
application stop step against the production registry with modeled hardware.
Per-owner host checks test individual drains and failure paths. Physical
quiescence and reset behavior remain properties to qualify on hardware.
