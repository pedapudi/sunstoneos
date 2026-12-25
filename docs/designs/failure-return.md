# Bench halt, USB0 readback and system reset

A bench run reads its application result from the running OS over USB0 and then
resets the board into FEL, the boot ROM's USB recovery loader. A card-booted OS
uses the same [stop supervisor](../../apps/os/cpu-return.c) for console stop
commands and critical-temperature shutdowns. The
[owner audit](failure-return-audit.md) documents device retirement rules and
their limits.

## The ending

1. **Application completion.** The application calls `ss_finish`, which retires
   its Graphics Processing Unit (GPU) and Neural Processing Unit (NPU) work and
   publishes its result record. The OS continues serving with no automatic
   finish-time shutdown or fixed run duration.
2. **Halt.** The host runner polls `SS_HOST_RESULT_OP` (`0x80`) until the
   result is ready, then sends `halt`. The stop supervisor steps the first four
   classes in order (application work, queues, devices, and CPU clock) to
   suspend application tasks, drain service queues, stop devices, and lower CPU
   clocks to boot operating points. USB0, the Power Management Integrated
   Circuit (PMIC) service, and thermal monitoring stay running, and secondary
   cores 1–7 remain in idle `WFI` with interrupts enabled so tasks or locks
   held on those cores cannot stall core 0. If pin `PL7` is in its reset state,
   the supervisor flashes the status LED at 0.5 Hz (1 s on, 1 s off). While
   kept services stay within their liveness windows, the supervisor renews
   Watchdog Timer 0 (WDT0). A halted board waits indefinitely for `reboot`,
   `reboot usb`, a critical thermal trip, or power removal.
3. **Memory readback.** While halted, the runner reads the result, output
   regions, and OS records via `SS_HOST_MEMORY_OP` (`0x82`).
   [USB0](../../apps/os/usb0.c) serves these reads only when
   `os_stop_snapshot_ready()` holds (halt completed, no owner overrun, every
   owner in the halt's stop classes reported completion or proved local device
   containment, no fatal fault, and stop target still `OS_STOP_HALT`). USB0
   verifies that predicate both before copying and again before queuing the
   reply page, and verifies that every requested byte maps identically as
   Normal memory (write-back or non-cacheable). Refusing a memory request
   returns an `SS_HOST_REFUSED` frame while leaving the USB0 console open for a
   reset.
4. **Reset to FEL.** The runner sends `reboot usb`. The supervisor resumes
   stopping through thermal and PMIC, waits up to `STOP_REPLY_US` (2 s) for the
   console reply and USB0 transmit buffer to drain, and wakes high-priority
   terminal tasks on cores 1–7 to mask interrupts, disable timers and Generic
   Interrupt Controller (GIC) group 1, and park at Exception Level 1 (EL1)
   within 3 s. Core 0 writes `os_stop_record` and enters Exception Level 3
   (EL3) via `a733_smp_exit_privileged` with status `6` (`OS_STOP_STATUS`) and
   a detail word packing the stop target (bits 2–0) plus flags for owner
   overrun (bit 3), owner fault (bit 4), and unparked secondary cores (bit 5).
   [EL3](../../apps/os/boot.c) attempts a soft USB0 disconnect
   (`a733_usb0_detach`), checking USB0's clock gate and reset bits before
   touching controller registers and holding the pull-up off for 250 µs after a
   successful clear. A hang that never reaches EL3 leaves disconnection to the
   hardware reset.

For a reboot without a prior halt, the supervisor steps all six classes.
`reboot` requests a one-shot card boot (`0xb0070c02`), while `reboot usb` and
critical-temperature stops request FEL (`0x5aa5a55a`). EL3 writes the target
code into Real-Time Clock (RTC) general-purpose register 2 (`GP2`), clears the
three ROM redirect words, disarms WDT0, and triggers `WDT_SRST_REG`. If the
board is still executing 100 ms later, EL3 tries the CPUS-domain watchdog
(`S_WDG`) software reset (`0x07021008`) and then the AXP8191 PMIC restart
(register `0x55` bit 6 over `S_TWI0`, if the bus registers read idle). If all
three return, EL3 restores `GP2` to the watchdog boot policy and re-arms WDT0
in mode `0xb1`. The [card boot design](card-boot.md) describes how the
first-stage gate acts on `GP2`.

## Where failures end

| Path | Ending |
| --- | --- |
| `ss_fail`, `ss_fail_value`, or an application entry point that returns | Before a stop, closes board admission and records the first fault. Once a stop begins, a tagged application task calling either failure function suspends. |
| `platform_panic`, assertion, unexpected interrupt, stack corruption, or unrecoverable exception | Fatal path records the failure and stops watchdog renewal. When EL3 is reached, it attempts USB0 disconnect and parks for watchdog expiry. |
| Fault in a device-service owner | A contained device fault marks that service unavailable while keeping the rest of the OS running and retaining the fault record. A fatal core-service failure (including USB0) closes board admission. |
| Fault or overrun during a requested stop | The quiesce registry records the fault and lets later classes run. The EL3 stop still proceeds after the reply and core-parking bounds, setting flags for recorded owner faults, overruns, and unparked cores. |
| Runner reaches `--run-seconds` before a result is ready | Sends `reboot usb` if the OS is still serving, producing an intentional reset without a completed result. |

Any fatal failure leaves the armed watchdogs running so hardware expiry resets
the board. A bench reset takes the card gate's warm path to FEL. A serving card
OS writes `A733_CARD_FEL_RUNNING` (`0x5e7e0c02`) to `GP2` so a hang reboots the
card under the gate's boot-loop bound. As soon as the stop supervisor enters
`halt`, `reboot usb`, or critical thermal stop, it clears `GP2` to zero before
stepping the owners so a shutdown hang returns to FEL.

## Runner

[`Live.bench`](../../tools/board.py) identifies the native USB0 device by
`bcdDevice = 0x0100`. It classifies a bench run as `returned` only when it
captured output, connected to a distinct new FEL instance, and read a
same-epoch clean EL3 stop record. The runner reads retained RTC breadcrumbs,
verifies WDT0 is disarmed, and records that the reset lost DRAM. Other
recovered bench endings are classified as `watchdog-reset` even when
breadcrumbs show a requested stop, with `expected_reset` set for an intentional
cutoff that ended cleanly. Missing FEL recovery leaves the run unresolved and
quarantined. Because bench reset discards DRAM, the runner refuses
`--preserve-dram`. Standalone returning probes keep their own FEL readback
contract.

The runner budgets 23 s for six default 3 s classes (18 s) plus up to 2 s for
console drain and 3 s for secondary-core parking. Individual owners can declare
longer bounds (the storage service computes its bound after closing admission
and counting accepted writes), so a valid stop can outlast the runner's fixed
23 s estimate.

## Checks

[The stop supervisor check](../../checks/os-stop-supervise.py) tests the
production stop flow with modeled owners.
[The USB0 detach check](../../checks/usb0-detach.py) tests the clock/reset
guard, byte accesses, and 250 µs disconnect timing.
[The QEMU boot check](../../checks/qemu-os-boot.py) tests a data abort inside
an application task. All three are host software models. The
[board evidence](failure-return-audit.md#physical-qualification) records
physical bench endings and remaining recovery qualification work.
