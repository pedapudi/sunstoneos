# Watchdog recovery and retained failure evidence

Watchdog-reset tests are allowed and in use. Returning development images run
under the host-armed hardware watchdog WDT0. They record progress in
real-time clock (RTC) words that survive its reset.
The mechanism is implemented in [the returning transport](../tools/a733-returning-host.py),
[the image patches](../apps/os/) and
[the breadcrumb interface](../include/sunstone_crumb.h).
The coordinator uses [tools/dev-run.py](../tools/dev-run.py) and follows
[the hardware access rules](../AGENTS.md#hardware-access).

Physical evidence from 2026-10-31 is under
`~/.cache/sunstoneos/evidence/wdt-fel-return-20261031/` and
`~/.cache/sunstoneos/evidence/dev-runs-1031/`.
The latter's `3-3-cpu-return-191044/run/watchdog-report.json` records a stop,
a shortened reset interval and retained fault words. These results establish
the recorded reset paths; they do not prove escape from every peripheral stall.

## The host arms WDT0 before native execution

The returning image declares its watchdog mode
in `os_cpu_return_watchdog` in
[apps/os/cpu-return.c](../apps/os/cpu-return.c). This marker
names mode `0xb1` (16 seconds). The [bench OS launch plan](../tools/board_images.py)
uses mode `0x41` (four seconds).

[tools/a733-crumbs.py](../tools/a733-crumbs.py) supplies the arm sequence.
The host clears the breadcrumb words, then programs WDT0 at `0x02050000`
according to the launch plan.

| Register | Address | Write |
| --- | --- | --- |
| Reset output | `0x02050018` | `0x16aa0002` |
| Configuration: system reset | `0x02050010` | `0x16aa0001` |
| Mode | `0x02050014` | `0x16aa00b1` or `0x16aa0041` |
| Restart | `0x0205000c` | `0x14af` |

The upper key is `0x16aa0000`. The transport reads back the lower words and
checks for the selected mode, configuration 1 and output 2 before execution.
The image's [EL3 admission](../apps/os/boot.c) checks the same
values and requires both ROM redirect flags inactive. It does not install a
CPU redirect for watchdog recovery.

The per-port lock covers upload, launch and return classification. The shared
USB transition guard covers intentional re-enumeration. The host permits one
launch and waits for a distinct ROM instance with access, for at most the
run's length (`--run-seconds`, or the time in the image's watchdog marker)
plus one watchdog interval and ten seconds. For OS images the interval
covers the 16 s backup, even when WDT0 is set to four seconds.
A transport failure ends requests to that instance.

## The resident OS renews two watchdogs

The [CPU0 supervisor](../apps/os/main.c) checks service progress on each
pass. During normal operation, [renewal](../apps/os/services.c) waits for
all watched services to report and then runs at most once per second
(`OS_RENEW_US`). The [first reload](../apps/os/watchdog.c) arms the
CPUS-domain watchdog (S_WDG) for 16 seconds. Each reload restarts WDT0 and
S_WDG. A fatal failure, stale service or stalled supervisor ends renewals.
A requested stop continues renewal within its time limit.
[Card startup](designs/card-boot-chain.md) relies on WDT0 alone until the
first reload.

If the supervisor records the first failure, the [decoder](../tools/a733-crumbs.py)
uses the dedicated `SUNSTONE_CRUMB_BOARD_STOP` site to read the reason,
one-based task number and age in milliseconds from the caller word.
Reasons 6 and 7 identify a refused reload and a failed reset policy write,
including during shutdown. For reason 8 the value word identifies the
[worker watch](designs/app-abi.md) by registration token.
Other sites retain address decoding. An older unmarked record requires
the matching source to distinguish a supervisor report from an address.

When an OS contract was staged, the [EL3 stop](../apps/os/boot.c)
(`a733_smp_stop`) records `EL3_STOP` and the stop status/detail in LAST. It
parks with interrupts masked unless the OS requested the stop (status 6)
after admission. A parked CPU depends on watchdog expiry for recovery.
For a requested stop, EL3 disarms WDT0 and requests a system reset. If that
fails, it requests a reset through S_WDG and then through the PMIC. If both
requests fail, it restores the reset policy and arms WDT0 again.

## RTC words retain progress and the first failure

[include/sunstone_crumb.h](../include/sunstone_crumb.h) defines the layout;
[tools/a733-crumbs.py](../tools/a733-crumbs.py) reads the definitions when decoding.
The words occupy the RTC general-purpose region at `0x07090000`:

| Offset | Meaning |
| --- | --- |
| `0x100` | Boot tag: magic `0x5c0d` and the low 16 bits of the epoch the runner gives the boot |
| `0x104` | Last stage and the value's low 16 bits |
| `0x10c` | Core number and a truncated counter sample |
| `0x110` | First failure tag: core and exception level, or software-failure level `0xb` |
| `0x114` | Exception syndrome/exit detail, or software group, site and auxiliary data |
| `0x118` | Exception return address or software caller, low 32 bits |
| `0x11c` | Fault address or software failure value, low 32 bits |

Offset `0x108` is the FEL request flag and is never used for breadcrumbs.
The boot core clears the record and tags the boot on EL3 entry.
EL1 progress calls use SVC `0x5c0d`; EL3 progress writes directly. The OS image
compiles its EL1 progress calls out, so LAST holds its stop record.
If a requested reset reaches a fallback, TIME keeps the core number but
replaces its timestamp with the last attempted step. The decoder treats
a matching time on a resident stop as a hint. An ordinary timestamp can
match the marker. The runner still checks the stop and reset request.
The last-stage word is shared across cores, so later progress can replace it.
It is not a complete event trace.

[apps/os/main.c](../apps/os/main.c) implements `board_fail_at()` and
`board_fail_note()`. An atomic claim selects the first software failure.
SVC `0x5c0e` stores its group, source line or detail, caller and value in
the RTC failure words. A contained device fault can occupy this slot before
a fatal stop, so the retained cause may precede the event that ended the
boot. [ss_fail()](../apps/os/application.c) reports group 4, its detail and
return address before ending the run.

The [vectors](../apps/os/continue.S) can record an exception or deliberate
nonzero exit when the slot is empty. They check the slot separately from
the software claim. Simultaneous exceptions on different cores can race.
A successful SMC records no fault. For software failures, bit 31 of the
site word identifies a return address. The decoder symbolizes the
preceding call instruction.
CPU-clock records also retain the owner phase, cluster and status/refusal word.

OS NPU request failures use group 10 and retain the failing source line and
statement address. Their request flag is distinct from register, startup and
sustained-measurement records. The auxiliary word holds the service operation
and the expected ticket's low eight bits. The value holds the failed
predicate's observed low 32 bits. A deadline refusal records observed time;
a counter failure has its own source line and a zero result. No additional
clock or device read follows a refusal.

The retained `os_npu_first_failure` snapshot keeps full request and reply
tickets, model, expected and observed operands, and atomically published
runtime/IRQ state. Watch refusals also keep sampled time, the end the watch held (the stop's deadline, or none) and the
gate used for the decision. Its ready value is two after copying completes.
An earlier provider or register record remains authoritative in RTC. Watchdog
reset may destroy this RAM snapshot; RTC alone cannot reconstruct a full
64-bit ticket, deadline or observed operand.

[checks/harness.py](../checks/harness.py) steps over progress SVC `0x5c0d` and
failure SVC `0x5c0e` in function-level models without exception vectors.
That model support establishes no physical reset result.

## A bench run returns through the stop, with WDT0 disarmed

A bench run no longer returns to the ROM with DRAM kept. The runner halts the OS
once its application has finished, reads the result over USB0 and then sends
`reboot usb`;
the EL3 stop disarms WDT0, writes the FEL request to GP2 and resets the system
([the bench ending](designs/failure-return.md#the-ending)). At FEL the host
reads WDT0 mode, disarms it, reads mode again and captures the RTC words on the
new ROM instance. The run is `returned` only when:

- The runner read the result over USB0 and its `reboot usb` stopped the board.
- The breadcrumb tag matches this run's epoch.
- The last stage is `EL3_STOP` on core 0 with the REBOOT_USB stop value, and
  GP2 holds the FEL request (or the card gate's request record).

DRAM is lost in every case; the result was read before the stop.

On a watchdog expiry the card gate may disarm WDT0 before the host reads it.
Check the mode saved by the gate and the retained stop reason. For example,
the [stalled worker](status/latency.md) left mode `0x41` in the warm gate
record and zero in the live mode register. The runner reports
`watchdog-reset` and the image run fails. A verified fresh ROM instance
can be used again. The old DRAM and its resource state are lost.

## Reset loses DRAM and preserves PMIC rail settings

After watchdog reset, treat all DRAM as uninitialized. Do not read an old
result, transcript or saved-memory image. Initialize DRAM before subsequent
DRAM access. The [DDR runner](../tools/run-ddr.py) defaults to the SID-selected
restore, using mode `0x41` and one full-training fallback after restore failure.
`--full-training` bypasses restore. The
[record runbook](board-runbooks/dram-restore-records.md) defines the outcomes.
That DDR protocol does not use the application's RETURN_ROM record.

WDT0 does not reset the PMIC rails. DCDC3 and DCDC5 can remain at 1050 and
1000 mV after failure, including after USB replug in the supplied 2026-10-31
measurement. The retained selectors are recorded in
`dev-runs-1031/3-3-rail-helper-2/rail-helper/kernel.log` under
`~/.cache/sunstoneos/evidence/`.
boot0 does not set those rails, as documented in
[the boot0 inventory](vendor-firmware/boot-rom-and-boot0.md#pmic-rails-over-twi).
CPU-return images require both rails at 800 mV. The merged
[development runner](../tools/dev-run.py) runs the two-rail helper before each
actual launch whose image links that guard, unless explicitly disabled.
The helper checks boot clocks and lowers DCDC3 and DCDC5 to 800 mV. It runs
after a validated normal return only after a new capture proves boot clocks.
A watchdog-reset outcome requires DRAM initialization first; the next launch
then normalizes rails. Check-only and captured-state preparation do not write rails.

## Unresolved transport failures quarantine the failed instance

[tools/usb-access.py](../tools/usb-access.py) records failed USB instances in
`~/.cache/sunstoneos/recovery-required.json`. `require_rom()` refuses a recorded
instance before sending a request. A cached ROM descriptor proves no recovery.
A distinct instance must pass identity, ROM and access checks.

The returning transport journals the first failed transaction and sends no
further request to that instance. It retains unresolved transitions through
the existing failure handler. A verified watchdog return follows the separate
classification above. Observation timeouts do not authorize releasing a live
run's lock or resetting repeatedly.

At `dc3d1ccd`, a host-side error after normal native return can still quarantine
the returned instance. The port 3-3 record
`dev-runs-1031/3-3-cpu-return-201331/run/session.json` shows `RETURN_ROM`,
mode 0, then a missing `return-review.json` error. Its incomplete host record
establishes no RAM-restoration proof. The fix remains on the unmerged
`work/quarantine-scope-1031` branch.

## Launchers arm the watchdog for runtime images

The runner arms WDT0 for four seconds (`0x41`) for a bench OS launch.
The [card loader](../boot/a733/stage2/loader.c) passes the gate's
16-second mode (`0xb1`) to the OS. Both use the resident reload path.
Returning probes use the host-armed watchdog under their own launch
contract. The isolated [expiry diagnostic](watchdog-expiry.md) has its
own save/restore driver.

## Choose the boot-input guard from the reset path

A CPU-local normal return enters forced FEL at ROM address `0x20`; it bypasses
the normal storage-boot input sample. A watchdog reset follows the system reset
path. Admit its recovery destination independently under the board rules.
Neither a normal return nor a successful configuration-only test establishes
recovery from a stalled device transaction.

## Captured board ROM and reset ownership

The [ROM inventory](vendor-firmware/boot-rom-and-boot0.md) records the captured
ROM, redirect flags and storage/FEL dispatch. The
[reset-evidence investigation](watchdog-reset-evidence.md) separates reset
causes from ordinary CPU return. These source and model results supplement
the measured watchdog returns; they do not replace a current target check.

The focused host check uses modeled transport and optional instruction-model
execution; it opens no USB node:

```sh
~/.cache/sunstoneos/venv/bin/python -B checks/returning-watchdog.py \
  --out ~/.cache/sunstoneos/build/docs-current-1031/watchdog-check
```
