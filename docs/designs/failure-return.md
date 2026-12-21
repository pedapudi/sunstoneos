# Bench halt, USB0 readback and system reset

A bench run reads its result from the running OS over USB0. It then resets
the board into the boot ROM's USB loader (FEL). A resident card boot uses
the same [stop supervisor](../../apps/os/cpu-return.c) for console commands
and critical temperature. The [owner audit](failure-return-audit.md) covers
device retirement and its limits.

## The ending

1. The application calls `ss_finish`, which publishes its result after
   retiring its GPU and NPU work. The OS continues serving. It has no
   application-triggered stop or fixed run time.
2. The runner polls `SS_HOST_RESULT_OP` (0x80) and sends `halt`. The
   supervisor suspends application tasks, drains service queues, stops
   devices and lowers the CPU clock, in that order. USB0, the PMIC service
   and thermal monitoring remain available. In this state the supervisor
   renews WDT0 while those services meet their liveness windows. A halt
   can wait indefinitely for a reboot, a critical thermal reading or
   removal of power.
3. The runner reads the result, output regions and OS records with
   `SS_HOST_MEMORY_OP` (0x82). [USB0](../../apps/os/usb0.c) accepts these
   reads during a completed halt with no owner overruns. Each owner in the
   halt's stop classes must report completion or prove containment of its
   device. USB0 checks this condition before reading and again before
   returning each page. Requested pages must map as Normal memory. A
   memory refusal leaves the console available for a reset.
4. The runner sends `reboot usb`. The stop continues through thermal
   and PMIC, gives the console reply time to drain and gives cores 1–7
   time to park. Core 0 enters EL3 with status 6 and the target and stop
   flags. [EL3](../../apps/os/boot.c) attempts to disconnect USB0 before
   resetting. It checks the USB0 clock gate and reset bits before
   touching the controller and holds the pull-up off for 250 µs after
   a successful clear. A hang that never reaches EL3 leaves
   disconnection to the reset.

For a reboot without a prior halt, the supervisor runs all six classes.
`reboot` requests a card boot. `reboot usb` and a critical-temperature
stop target FEL. EL3 writes the target in the GP2 scratch word, clears
the ROM redirect words, disarms WDT0 and issues its software reset.
If execution continues, EL3 tries the CPUS watchdog software reset and
then the PMIC restart via S_TWI0 if the bus looks idle. If those calls
return, EL3 restores the watchdog boot policy and rearms WDT0. The
[card boot design](card-boot.md) describes how the gate consumes GP2.

## Where failures end

| Path | Ending |
| --- | --- |
| `ss_fail`, `ss_fail_value`, or an application entry point that returns | Before a stop, the failure closes board admission and records the first fault. After a stop starts, a tagged application task calling either failure function suspends. |
| `platform_panic`, an assertion, unexpected interrupt, stack corruption or unrecoverable exception | The fatal path records the failure and stops watchdog renewal. When EL3 is reached, it attempts USB0 disconnect and waits for expiry. |
| A fault in an owner of a device service | A recoverable board-level outcome is service unavailability, with the fault retained for inspection. A fatal core-service failure, including USB0, closes board admission. |
| A fault or overrun during a requested stop | The registry records the fault and allows later classes to run. The EL3 stop still proceeds after the reply and core-parking bounds, with flags for recorded owner faults, overruns and cores that did not park. |
| The runner reaches `--run-seconds` before a result is ready | The runner requests `reboot usb` if the OS is still serving. This is an intentional reset without a completed result. |

The failure path leaves the armed WDT0 running at its existing interval.
A bench reset takes the gate's FEL path. A serving card OS normally sets
GP2 to request a card boot on watchdog expiry, subject to the gate's boot
loop limit. Once the stop supervisor selects halt, critical temperature or
`reboot usb`, it clears that running policy before stepping the owners.

## Runner

[`Live.bench`](../../tools/board.py) identifies the native USB0 device by
bcdDevice `0x0100`. It requires captured output, a new FEL instance and a
same-epoch clean EL3 stop record for `returned`. The runner reads retained
breadcrumbs, checks that WDT0 is disarmed and records that the reset
lost DRAM. It uses `watchdog-reset` for other recovered bench
endings even when the breadcrumbs show a requested stop. An intentional
cutoff with a clean stop has `expected_reset` set. Missing FEL recovery
can leave the run unresolved. The bench path loses DRAM, so it refuses
`--preserve-dram`. Standalone probes have their own FEL readback contract.

The runner budgets 23 s for six default three-second classes, up to two
seconds for the console reply and three seconds for core parking. An owner
can declare a longer bound. In particular, storage computes its bound
after closing admission and counting the writes already accepted. A
valid stop can therefore outlast the runner's fixed estimate.

## Checks

[The stop supervisor check](../../checks/os-stop-supervise.py) exercises
the production stop flow with modeled owners. [The USB0 detach
check](../../checks/usb0-detach.py) exercises the guard, byte access and
disconnect timing. [The QEMU boot check](../../checks/qemu-os-boot.py)
covers a data abort in an application task. These checks model the
hardware. The [board evidence](failure-return-audit.md#physical-qualification)
covers successful bench endings and defines the remaining recovery work.
