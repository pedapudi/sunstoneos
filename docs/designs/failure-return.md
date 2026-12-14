# How a bench run ends: halt, read over USB0, stop

Status: **implemented and host-tested; not yet run on a board.** This replaces
the RMR warm return to the boot ROM (removed 2026-12-13; the earlier design is
in this file's history). [The owner audit](failure-return-audit.md) still
describes each owner's stop path, which the halt now runs.

A bench run used to end by parking every core, cleaning device-written DRAM,
restoring the interrupt and power state the ROM handed over and re-entering the
ROM by RMR with DRAM kept, so that the runner could read the result over FEL.
That needed a failure-return branch in every owner and a terminal per core. The
host now reads the result over USB0 while the OS still runs, so DRAM need not
survive the end of the run, and the run ends with the OS's one stop path
(`reboot`, `reboot usb`, `halt`).

## The ending

1. **The application finishes.** `ss_finish` publishes the result (status
   `SS_RESULT_FINISHED`). The OS keeps running: it has no stop at the
   application's end and no finish time.
2. **The runner halts the OS.** Over USB0 the runner polls the result
   (`SS_HOST_RESULT_OP`, 0x80) until the OS reports it ready, then sends `halt`
   on the USB0 console. The halt requests `OS_STOP_HALT`. The stop's classes
   quiesce, in order, up to the CPU clock class (`OS_QUIESCE_CLOCK`), through
   each owner's own stop path. USB0, the PMIC and thermal keep running. The OS
   then reports itself halted (`os_stop_halted`) and keeps renewing its
   watchdog while the services it keeps report. Nothing bounds how long it
   stays halted: it serves until the runner sends `reboot usb`.
3. **The host reads.** The runner reads the result and output regions and the
   OS's records with `SS_HOST_MEMORY_OP` (0x82). The OS serves memory reads
   only once it has halted, so a read cannot race the application's writes, and
   only from memory it maps as Normal.
4. **The host stops the board** with `reboot usb` on the USB0 console. The stop
   takes its remaining classes (PMIC last), parks cores 1-7 and makes the EL3
   stop call (status 6). EL3 `resident_reset` (`apps/os/boot.c`) writes GP2
   = `0x5aa5a55a`, clears the ROM redirect words, disarms WDT0 and issues WDT0's
   SRST. When that SRST does not reset the board it tries S_WDG's SRST, then the
   PMIC's restart, then re-arms WDT0. The installed gate sees the FEL request
   and enters FEL. The runner then reads the breadcrumbs and restores the rails
   over FEL.

If the application never finishes, the runner sends `reboot usb` at the end of
its own wait (`--run-seconds`), which ends the same way. A board that hangs
stops renewing WDT0, whose expiry resets it.

## Where failures end

An application failure is a board failure: `ss_fail` and `ss_fail_value`
record the first failure in the RTC breadcrumb words and close the board
(`board_fail_at`, which sets `board.fatal`). The supervisor then stops renewing
WDT0 and stops at EL3 (`a733_smp_stop`), which shortens WDT0 to 0.5 s. The
runner reads the record at FEL after the reset; no result is read over USB0.

| Path | Ending |
| --- | --- |
| `ss_finish` | The OS keeps running; the runner sends `halt`, reads the result over USB0, then sends `reboot usb` |
| `ss_fail`/`ss_fail_value`, before or after the scheduler started | Board failure: the record is in the breadcrumbs, and the board stops at EL3 with WDT0 shortened to 0.5 s |
| `<name>_main` returns | `ss_fail(0x755)`, as above |
| `platform_panic`, `configASSERT`, an unexpected interrupt, stack overflow | Board failure, as above |
| A synchronous exception in an application task (tasks run at EL1) or in the OS, SError, EL3 exception | Board failure: the vector reports it and the board stops at the watchdog (`checks/qemu-os-boot.py` case 8) |
| A device owner fault while the board is live | Board failure, as above |
| An owner that does not finish the halt's classes | The stop class's bound (`OS_FAILURE_RETURN_US`, 3 s) ends at the watchdog |

A board failure keeps its first record in the RTC breadcrumb words, which
survive the reset; the runner reads them at FEL.

## Runner

`tools/board.py` `Live.bench` runs a bench run: FEL launch, wait for the OS
device (bcdDevice `0x0100`), poll the result, send `halt` and wait for the
halt, read over USB0 (`images.capture` with USB0 memory reads), `reboot usb`
and wait for FEL, read the breadcrumbs, restore the rails. The outcome is
`returned` when the result was read and the board stopped with `reboot usb`;
otherwise `watchdog-reset`, with a failure's record from the breadcrumbs.
`--preserve-dram` is refused for a bench run, which ends with a system reset.
Standalone probe images keep their FEL read-back.

## Checks

`checks/qemu-os-boot.py` case 8 runs a data abort in an application task on the
virtual board and requires the board failure, with no stop. The owner checks
(`checks/os-quiesce-*.py`, `checks/os-gpu-untouched.py` and others) cover each
owner's stop path. `checks/ssh-info.c` covers the USB0 console's stops in a
bench run.
