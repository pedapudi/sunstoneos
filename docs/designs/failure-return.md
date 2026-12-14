# How a bench run ends: halt, read over USB0, stop

Status: **implemented and host-tested; not yet run on a board.** This replaces
the RMR warm return to the boot ROM (removed 2026-12-13; the earlier design is
in this file's history). [The owner audit](failure-return-audit.md) still
describes each owner's stop path, which the halt now runs.

A bench run (the returning lifetime, contract magic
`A733_OS_RETURN_CONTRACT_MAGIC`) used to end by parking every core, cleaning
device-written DRAM, restoring the interrupt and power state the ROM handed over
and re-entering the ROM by RMR with DRAM kept, so that the runner could read the
result over FEL. That needed a failure-return branch in every owner and a
terminal per core. The host now reads the result over USB0 while the OS still
runs, so DRAM need not survive the end of the run, and the run ends with the
same stop as the resident lifetime.

## The ending

1. **The application finishes or fails.** `ss_finish` publishes the result;
   `ss_fail` and `ss_fail_value` after the scheduler started publish the failure
   record (status `SS_RESULT_FAILED`, payload `struct ss_failure`,
   `os_cpu_return_failure` in `apps/os/cpu-return.c`). The first record is
   kept; later failures do not replace it.
2. **The OS halts.** Either record requests `OS_STOP_HALT`. The stop's classes
   quiesce, in order, up to the CPU clock class (`OS_QUIESCE_CLOCK`), through
   each owner's own stop path. USB0, the PMIC and thermal keep running. The OS
   then reports itself halted (`os_stop_halted`) and keeps renewing its
   watchdog while the services it keeps report. The session has no time
   bound: the OS serves until the host sends `reboot usb`.
3. **The host reads.** Over USB0 the runner polls the result
   (`SS_HOST_RESULT_OP`, 0x80) until the OS reports it ready, then reads the
   result and output regions and the OS's records with `SS_HOST_MEMORY_OP`
   (0x82). The OS serves memory reads only once it has halted, so a read cannot
   race the application's writes, and only from memory it maps as Normal.
4. **The host stops the board** with `reboot usb` on the USB0 console. The stop
   takes its remaining classes (PMIC last), parks cores 1-7 and makes the EL3
   stop call (status 6). EL3 `resident_reset` (`apps/os/boot.patch`) writes GP2
   = `0x5aa5a55a`, clears the ROM redirect words, disarms WDT0 and issues WDT0's
   SRST. When that SRST does not reset the board it tries S_WDG's SRST, then the
   PMIC's restart, then re-arms WDT0. The installed gate sees the FEL request
   and enters FEL. The runner then reads the breadcrumbs and restores the rails
   over FEL.

If the host does not stop the board, the OS's deadline supervision requests
`OS_STOP_DEADLINE` at the session's cutoff, which ends the same way. A board
that hangs stops renewing WDT0, whose expiry resets it.

## Where failures end

| Path | Ending |
| --- | --- |
| `ss_finish`, or `ss_fail`/`ss_fail_value` after the scheduler started | Halt; the host reads the result or failure record over USB0, then `reboot usb` |
| `<name>_main` returns in a bench run | `ss_fail(0x755)`, as above |
| `ss_fail` before the scheduler (`<name>_init`) | Board failure: EL3 stop with status 4, WDT0 shortened to 0.5 s; the record is in the breadcrumbs |
| `platform_panic`, `configASSERT`, an unexpected interrupt, stack overflow | Board failure, as above |
| A synchronous exception in an application task (tasks run at EL1) or in the OS, SError, EL3 exception | Board failure: the vector reports it and the board stops at the watchdog (`checks/qemu-os-boot.py` case 8) |
| A device owner fault while the board is live | Board failure, as above |
| An owner that does not finish the halt's classes | The stop class's bound (`OS_FAILURE_RETURN_US`, 3 s) ends at the watchdog |
| The session deadline | `OS_STOP_DEADLINE`: the stop's reset to FEL |

A board failure keeps its first record in the RTC breadcrumb words, which
survive the reset; the runner reads them at FEL.

## Runner

`tools/board.py` `Live.bench` runs a bench run: FEL launch, wait for the OS
device (bcdDevice `0x0100`), poll the result, wait for the halt, read over USB0
(`images.capture` with USB0 memory reads), `reboot usb` and wait for FEL, read
the breadcrumbs, restore the rails. The outcome is `returned` when the result
was read and the board stopped with `reboot usb` (a failed result still exits
1, with the record in `first_failure`); otherwise `watchdog-reset`, with
`expected_reset` set for the OS's own DEADLINE stop. `--preserve-dram` is
refused for a bench run, which ends with a system reset. Standalone probe images
keep their FEL read-back.

## Checks

`checks/qemu-os-boot.py` case 8 runs a data abort in an application task on the
virtual board and requires the board failure, with no stop. The owner checks
(`checks/os-quiesce-*.py`, `checks/os-gpu-untouched.py` and others) cover each
owner's stop path. `checks/ssh-info.c` covers the USB0 console's stops in a
bench run.
