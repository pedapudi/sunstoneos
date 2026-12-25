# Watchdog recovery and retained failure evidence

Watchdog-reset tests are active in SunstoneOS. Supervised bench images run
under the host-armed hardware Watchdog Timer 0 (WDT0) and record their stop
reason and first failure in Real-Time Clock (RTC) words that survive reset.
Launch admission and board control live in [tools/board.py](../tools/board.py),
with [tools/dev-run.py](../tools/dev-run.py) and
[tools/a733-returning-host.py](../tools/a733-returning-host.py) providing
compatibility wrappers, [apps/os/](../apps/os/) implementing OS supervision and
stop handling, and [sunstone_crumb.h](../include/sunstone_crumb.h) defining the
breadcrumb ABI. All board runs follow
[the hardware access rules](../AGENTS.md#hardware-access).

Early physical evidence from 2026-10-31 is archived under
`~/.cache/sunstoneos/evidence/wdt-fel-return-20261031/` and
`~/.cache/sunstoneos/evidence/dev-runs-1031/` (whose
`3-3-cpu-return-191044/run/watchdog-report.json` recorded a stop, shortened
interval, and retained fault words). Those runs establish the recorded reset
paths while leaving recovery from every peripheral bus stall unproven.

## The host arms WDT0 before native execution

An OS image declares its watchdog marker `os_cpu_return_watchdog` in
[apps/os/cpu-return.c](../apps/os/cpu-return.c) (version 4, naming mode `0xb1`
for 16 s and the RTC base). On bench launches,
[tools/board_images.py](../tools/board_images.py) and
[apps/os/bench-launch.c](../apps/os/bench-launch.c) arm WDT0 in mode `0x41`
(4 s).

[tools/a733-crumbs.py](../tools/a733-crumbs.py) defines the WDT0 register
arming sequence. Before launching an image, the host clears the RTC breadcrumb
words and programs WDT0 at `0x02050000`.

| Register | Address | Write |
| --- | --- | --- |
| Reset output | `0x02050018` | `0x16aa0002` |
| Configuration (system reset) | `0x02050010` | `0x16aa0001` |
| Mode | `0x02050014` | `0x16aa00b1` or `0x16aa0041` |
| Restart | `0x0205000c` | `0x14af` |

The upper 16 bits hold write key `0x16aa`. The runner reads back the lower
16 bits to verify the selected mode, configuration `1`, and output `2` before
launch. Exception Level 3 (EL3) admission in
[apps/os/boot.c](../apps/os/boot.c) re-checks those exact registers plus clear
ROM redirect words (`0x070501c0`, `0x070501c4`, `0x070501d4`) and clear `GP2`,
installing no CPU redirect for watchdog recovery.

The per-port lock guards upload, launch, and return classification, and the
shared USB transition guard covers intentional re-enumeration. After launching,
the runner waits for a distinct accessible boot Read-Only Memory (ROM) instance
up to `--run-seconds` plus one watchdog interval and 10 s (for OS images, using
the 16 s backup interval even when WDT0 is armed at 4 s). Any transport error
stops further requests to that USB instance immediately.

## The resident OS renews two watchdogs

The core 0 supervisor ([apps/os/main.c](../apps/os/main.c)) checks watched
services on every 20 ms pass. During normal operation,
[apps/os/services.c](../apps/os/services.c) waits until every started service
reports and then renews at most once per second (`OS_RENEW_US`). On its first
renewal, [apps/os/watchdog.c](../apps/os/watchdog.c) arms the independent
CPUS-domain watchdog (`S_WDG` at `0x07021000`, mode `0xb1`, 16 s) and restarts
both WDT0 and `S_WDG` on every subsequent renewal. A fatal fault, stale
service, expired worker watch, or hung supervisor stops renewals. Requested
stops continue renewing within each quiesce class deadline.
[Card startup](designs/card-boot-chain.md) relies on WDT0 alone until that
first OS renewal.

When the supervisor records the first failure,
[tools/a733-crumbs.py](../tools/a733-crumbs.py) recognizes the dedicated
`SUNSTONE_CRUMB_BOARD_STOP` (`0x53541000`) site and decodes the reason (bits
31–28), one-based task index (bits 27–24), and saturated age in milliseconds
(bits 23–0) from the caller word (`ELR`). Reasons 6 and 7 denote a refused
watchdog reload and a failed `GP2` policy write (including during shutdown),
and reason 8 puts the stalled [worker watch](designs/app-abi.md) registration
token in the value word (`FAR`). Other failure sites decode `ELR` as a code
address.

When an OS contract was staged, `a733_smp_stop` in
[apps/os/boot.c](../apps/os/boot.c) records `EL3_STOP` (`0x0111`) with the stop
status and detail in `LAST`, detaches USB0, and parks with interrupts masked
for fatal stops so hardware watchdog expiry resets the board. For a requested
stop after admission (status `6`), EL3 writes the next-boot target in `GP2`,
disarms WDT0, and triggers `WDT_SRST_REG`, falling back to `S_WDG` software
reset, AXP8191 Power Management Integrated Circuit (PMIC) restart (`0x55` bit 6
over `S_TWI0`), and finally restoring `GP2` and re-arming WDT0 `0xb1`.

## RTC words retain progress and the first failure

[sunstone_crumb.h](../include/sunstone_crumb.h) defines the RTC layout at base
`0x07090000`, and [tools/a733-crumbs.py](../tools/a733-crumbs.py) parses those
definitions directly when decoding.

| Offset | Meaning |
| --- | --- |
| `0x100` | Boot tag (`0x5c0d` plus low 16 bits of boot epoch, or card gate boot-loop times) |
| `0x104` | `LAST`: last stage (bits 31–16) and value (bits 15–0) |
| `0x10c` | `TIME`: core index (bits 31–29) and truncated 24 MHz counter (42.7 µs units) |
| `0x110` | `FAULT`: first failure tag (`0xfa`, core, exception level or software level `0xb`) |
| `0x114` | `ESR`: exception syndrome/exit detail, or software group, source line, and auxiliary bits |
| `0x118` | `ELR`: low 32 bits of exception return address or software caller (or stop record) |
| `0x11c` | `FAR`: low 32 bits of fault address or software failure value |

Offset `0x108` (`GP2`) holds the FEL request and card-gate record and is never
written by breadcrumb helpers. Core 0 clears the breadcrumb words and writes
`TAG` at EL3 entry (preserving any card boot-loop timestamps in `TAG`). On
non-OS probes, EL1 progress calls use Supervisor Call (`SVC #0x5c0d`), while in
the OS image (`SUNSTONE_A733_OS`) EL1 progress calls compile to no-ops so
`LAST` keeps the EL3 stop record. If a requested stop reaches a reset fallback,
`TIME` preserves bits 31–29 (core) and writes `0x1253xxxx` for the fallback
step. Because an ordinary timestamp could coincide with that pattern, the
decoder treats it as a hint while the runner validates the stop and reset
record independently.

`board_fail_at()` and `board_fail_note()` in
[apps/os/main.c](../apps/os/main.c) use an atomic claim to select the first
software failure and record its group, source line or detail, caller, and value
via `SVC #0x5c0e`. A contained device fault can claim that slot before a later
fatal stop. [`ss_fail()`](../apps/os/application.c) records group `4` with its
detail and return address before ending the run.

The exception vectors in [apps/os/continue.S](../apps/os/continue.S) record an
EL1/EL3 exception or nonzero deliberate exit when `FAULT` is still empty. A
successful Secure Monitor Call (`SMC`) records nothing. On software failures,
bit 31 of `ESR` marks `ELR` as a return address so the decoder symbolizes
`ELR - 4`. CPU-clock failures also pack owner phase, cluster, and status words
([NORMAL-RETURN.md](../apps/os/NORMAL-RETURN.md)).

Neural Processing Unit (NPU) request failures use group `10` (`0xa`) with the
failing source line, statement address, service operation, low 8 bits of the
expected ticket, and low 32 bits of the observed operand. The in-RAM
`os_npu_first_failure` snapshot preserves full 64-bit tickets, deadlines,
models, operands, and runtime/IRQ state (marked ready with value `2`), though
watchdog reset discards DRAM so RTC alone cannot reconstruct full 64-bit
operands.

[checks/harness.py](../checks/harness.py) steps past `SVC #0x5c0d` and
`SVC #0x5c0e` in function-level Unicorn models that omit exception vectors,
testing logic without modeling physical reset.

## A bench run returns through the stop, with WDT0 disarmed

Bench runs no longer return to ROM while preserving DRAM. Once an application
finishes, the runner halts the OS, reads the result over USB0, and sends
`reboot usb`. EL3 disarms WDT0, writes `0x5aa5a55a` to `GP2`, and resets the
system ([the bench ending](designs/failure-return.md#the-ending)). At the fresh
FEL instance, the runner reads WDT0 mode, disarms it, verifies readback, and
captures the RTC words. The runner classifies a bench run as `returned` only
when three conditions hold.

- The runner captured the result over USB0 and stopped the board via
  `reboot usb`.
- The RTC `TAG` matches the run's boot epoch.
- `LAST` records `EL3_STOP` on core 0 with the `REBOOT_USB` target and `GP2`
  holds the FEL request or the card gate's request record.

DRAM is lost on every bench reset because the result was already fetched over
USB0 before stopping.

After a watchdog expiry, an installed card gate disarms WDT0 before returning
to FEL, so the runner checks both the entry mode saved in `GP2`'s warm gate
record and the retained stop reason. For example, the
[stalled worker run](status/latency.md) left mode `0x41` inside the warm gate
record and `0` in the live WDT0 register. The runner classifies any watchdog
expiry as `watchdog-reset` (a failed run), after which a verified fresh FEL
instance can be reused once DRAM is re-initialized.

## Reset loses DRAM and preserves PMIC rail settings

Treat all DRAM as uninitialized after any watchdog or system reset and never
read stale results from prior boots. [tools/run-ddr.py](../tools/run-ddr.py)
defaults to Security ID (SID)-selected DRAM restore under mode `0x41` with one
automatic full-training fallback on restore failure. Pass `--full-training` to
skip restore (see
[dram-restore-records.md](board-runbooks/dram-restore-records.md)).

WDT0 reset does not reset PMIC regulator voltages. In the 2026-10-31
measurement (`dev-runs-1031/3-3-rail-helper-2/rail-helper/kernel.log` under
`~/.cache/sunstoneos/evidence/`), `DCDC3` and `DCDC5` stayed at 1,050 mV and
1,000 mV across watchdog reset and USB replug, and `boot0` does not rewrite
those two rails
([boot0 PMIC inventory](vendor-firmware/boot-rom-and-boot0.md#pmic-rails-over-twi)).
The runner therefore runs the two-rail helper before launches that require
800 mV baselines on `DCDC3` and `DCDC5`, normalizing both rails after DRAM
initialization whenever a prior run ended in watchdog reset. Check-only and
capture preparation steps never write PMIC rails.

## Unresolved transport failures quarantine the failed instance

[tools/usb-access.py](../tools/usb-access.py) records failed USB instances in
`~/.cache/sunstoneos/recovery-required.json`, and `require_rom()` refuses any
recorded instance before sending USB traffic. A cached USB descriptor never
proves ROM liveness, so recovery requires a distinct new instance passing
identity, ROM, and permission checks.

On the first failed USB transaction, the runner records the failure and sends
zero further requests to that instance, holding the port lock rather than
retrying or clearing quarantine after an observation timeout. An older
returning-ROM record at commit `dc3d1ccd`
(`dev-runs-1031/3-3-cpu-return-201331/run/session.json`) also quarantined an
instance after a missing `return-review.json` host file. Current bench runs no
longer use that returning-ROM path.

## Launchers arm the watchdog for runtime images

The bench runner arms WDT0 for 4 s (`0x41`), while the
[stage-2 card loader](../boot/a733/stage2/loader.c) passes the card gate's
16 s arming (`0xb1`) to the OS. Both paths share the resident dual-watchdog
renewal code. Standalone returning probes use their own host-armed launch
contract, and the deferred [expiry diagnostic](watchdog-expiry.md) uses its own
SRAM save/restore wrapper.

## Choose the boot-input guard from the reset path

A CPU-local warm return enters forced FEL at ROM `0x20` and skips sampling the
`BOOT` pin, whereas a watchdog reset enters the full system reset path. Each
recovery destination must therefore be admitted independently, and neither a
clean return nor a configuration-only check proves recovery from a stalled
peripheral bus transaction.

## Captured board ROM and reset ownership

The [ROM inventory](vendor-firmware/boot-rom-and-boot0.md) documents the
captured ROM, redirect flags, and media-versus-FEL dispatch. The
[reset-evidence audit](watchdog-reset-evidence.md) documents why no hardware
reset-cause latch is claimed. These source and model checks supplement physical
watchdog observations without replacing hardware tests.

Run the host watchdog and breadcrumb check (using modeled transport and
optional ELF execution, opening no USB device).

```sh
~/.cache/sunstoneos/venv/bin/python -B checks/returning-watchdog.py \
  --out ~/.cache/sunstoneos/build/docs-current-1031/watchdog-check
```
