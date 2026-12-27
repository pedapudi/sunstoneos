# Watchdog recovery during card startup

**A second hang can strand the board.** When Watchdog Timer 0 (WDT0) expires
while the OS is serving normally, the
[first-stage gate](card-boot.md#the-boot-loop-bound) can boot the card again.
On hardware runs after a WDT0 expiry reset, WDT0 alone failed to reset the
board once `boot0` ran. Because the OS arms the backup CPUS-domain watchdog
(`S_WDG`) only at its first service renewal, a hang during `boot0`, stage 2, or
early OS startup in that post-expiry boot can require a physical power cycle.

## Watchdog ownership across the handoff

- The boot ROM disarms the CPUS-domain watchdog (`S_WDG` at `0x07021000`) on
  every system reset. The
  [gate's cold path](../../boot/a733/card-fel-gate.S) replaces the request in
  Real-Time Clock (RTC) general-purpose register 2 (`GP2`, `0x07090108`) with a
  cold record, disarms WDT0, and arms WDT0 for a nominal 16 s interval (mode
  `0xb1`) before branching to `boot0`.
- [Stage 2](../../boot/a733/stage2/loader.c) restarts WDT0 at gate admission,
  after every microSD read, and once more immediately before entering the OS.
  It clears `GP2` at admission. Before the OS serves, a reset returns to
  the ROM's USB recovery loader (FEL). For a [pending slot](../boot-slots.md#try-a-candidate-on-a-working-image)
  only, stage 2 instead arms one normal boot just before OS entry.
- The [OS supervisor](../../apps/os/services.c) waits for every watched service
  to report before performing its first normal renewal. At that first renewal,
  [watchdog.c](../../apps/os/watchdog.c) arms `S_WDG` in the same 16 s mode
  (`0xb1`) on the RTC 32 kHz clock and restarts both WDT0 and `S_WDG` on every
  subsequent renewal. The
  [software reset fallbacks](../../apps/os/boot.c) (`resident_reset`: WDT0
  `WDT_SRST_REG`, `S_WDG` software reset, Power Management Integrated Circuit
  (PMIC) restart via AXP8191 register `0x55` bit 6, then WDT0 re-arm) require
  core 0 to reach the stop handler, so a stalled CPU cannot invoke them.

## Measuring the OS row

The [runner](../../tools/board.py) starts ordinary boot-once runs and both
current stage-2 stop tests with a software system reset (`WDT_SRST_REG`). The
[stage-2 expiry test](card-boot.md#measuring-f5-before-stage-3) on port 3-3
(`1796771435750716143-dc72d2c9`) established WDT0 recovery after that software
reset. The runner's historical `os` measurement describes an older diagnostic
that started by WDT0 expiry and replaced the arming with `0x41` in stage 2,
which neither current stop build does.

The [host model](../../tools/boot_chain.py) matches each stage's arming
sequence (`from-0` vs `rearm`), mode, and reset origin (`fel`,
`after boot0 on power-up`, `after boot0 on software reset`, or
`after boot0 on WDT0 expiry`). All three active stages in `STAGES` (`boot0`,
`stage2`, and `os`) specify `from-0`, mode `0xb1`, and
`after boot0 on software reset`, matching the port 3-3 stage-2 expiry record
`1796771435750716143-dc72d2c9` (while `after boot0 on power-up` matches the
power-up record `1794643114289036712-ab8b9952` in
[card-fel-recovery.jsonl](../evidence/card-fel-recovery.jsonl)). By contrast,
`after boot0 on WDT0 expiry` has no passing board record in `MEASURED`, so
recovery from a hang during `boot0`, stage 2, or early OS startup in an epoch
started by WDT0 expiry remains unproven. The
[earlier failed card boots](card-boot.md#the-gate-selects-a-card-boot-or-fel)
left no readable stage record, so their last executed instruction is unknown.

## Early recovery remains open

For any card boot that may hang after a WDT0 expiry, arrange physical power
recovery until an early watchdog demonstrates recovery in that state. After an
interrupted slot update, a read-only header capture establishes which slot
advertises a valid image, and booting the surviving slot separately tests
selection and startup.

To cover `boot0` and stage 2 after a WDT0 expiry, the gate's cold path could
arm `S_WDG` alongside WDT0. Stage 2 would restart both watchdogs at each
existing restart point, and the card OS would verify and renew both without
disarming either. Any direct return to boot ROM `0x20` would need to disarm
`S_WDG` first because a core warm reset skips the ROM's system-reset
initialization. The ROM and gate instructions before arming would still remain
outside watchdog coverage.

Before changing the boot area, verify that the longest gap between restarts
fits inside the watchdog interval, including full DRAM training and the wait
for service reports. Follow the [backup and fallback rules](../goal.md#preserve-recovery-and-storage) and the
[storage-write review gate](../../AGENTS.md#review-gate-and-validation). The
discriminating board test is a deliberate stall after `boot0` and before the
first OS renewal on a card boot started by WDT0 expiry, confirming a fresh FEL
return with the retained stage record and no software-reset fallback. If both
watchdogs run simultaneously, the return alone cannot tell which watchdog
expired.

## Stage-2 progress words

Stage 2 records its progress in the eight RTC general-purpose words
`0x07090100..0x0709011c` (`boot/a733/stage2/marks.h`). A WDT0 reset preserves
those words and a loss of RTC supply clears them, letting the runner read where
stage 2 stopped at its first FEL contact. Stage 2 writes no other RTC word
through `a733_mark_word()`. `GP2` (`0x07090108`) is cleared only by
`a733_stage2_gate_entry()`, and the cold-boot marker `0x070901f0` is never
written by stage 2. The stage-2 instruction models
(`checks/standalone-boot-loader.py`, `checks/remote-writers-model.py`, and
`checks/stage2-entry.py`) enforce this through `checks/stage2_marks.py`,
including negative cases for `GP2`, the cold-boot marker, addresses past
`0x1c`, unaligned addresses, and narrow writes.

| Word | Offset | Content |
| --- | --- | --- |
| `TAG` | `0x100` | `0x53320001`, layout version 1, written first |
| `LAST` | `0x104` | `0x0c03SSDD`, holding the step reached in `SS` and detail in `DD` |
| `GP2` | `0x108` | The gate record or trial rollback request. Progress marks leave this word untouched. |
| `SNAPSHOT` | `0x10c` | The SD admission snapshot, or the CPU owner's refusal |
| `FAULT` | `0x110` | `0x0c04PPSS` from `finish()`, or `0x0c0e00VV` from an EL3 exception |
| `ESR` | `0x114` | The finish detail, or the low 32 bits of `ESR_EL3` |
| `ELR` | `0x118` | The SD driver's last error, or the low 32 bits of `ELR_EL3` |
| `FAR` | `0x11c` | The SD controller's interrupt status, or the low 32 bits of `FAR_EL3` |

When the gate stored boot-loop timestamps in `TAG`, stage 2 saves them at entry
and restores them to `TAG` right before entering the OS. Once restored, the
stage-2 tag `0x53320001` is replaced by the boot-loop word.

`LAST` encodes the following stage-2 steps.

| Step | Code | Detail |
| --- | --- | --- |
| `01` | Gate entry | 0 no gate record, 1 record consumed, 2 GP2 clear did not read back |
| `02` | Counter check | 0 |
| `03` | Remote-writer exclusion | 0 |
| `04` | CPU owner and cache clean | 0 |
| `05` | Card open | 0 |
| `06`, `07` | Slot A and slot B headers | 0 |
| `08` | Slot load | Slot index |
| `09` | Entry policy and entry state | Slot index |
| `0a` | Card stop | Slot index |
| `0d` | OS entry decision | 0 |
| `0e` | The gate's `0xb1` arming restarted (in stop builds, the stop) | 0 (in stop builds, 1 means system reset did not happen, 2 means a ROM redirect word was cleared, 3 means no expiry came) |
| `0f` | Before OS entry (in stop builds, no reset came) | 0 |

SD admission writes `SNAPSHOT` once with `boot0`'s inherited SD state. That
word packs the SMHC0 module clock fields (bits 31, 26–24, 12–8, and 4–0), the PF
bank withstand mode (bits 6–5), the bank selector (bit 7), the detected bank
level (bits 14–13), the SMHC0 bus gate and reset (bit 15), PF6's pin function
(bits 30–27), and the refusing check index in bits 23–16.

| Index | Refused check |
| --- | --- |
| 0 | Admitted (no refusal) |
| 1 to 10 | Parent clock, interrupts masked, bus gate and reset, module clock, PF pin functions, PF pulls, PF bank voltage, command pending, card busy, internal DMA |
| 11 to 14 | PF6 writes, module clock writes, settle time, card absent |

A refusal by the secondary-CPU owner (`boot/a733/stage2/cpu.c`) writes
`0x0c05AAWW` to `SNAPSHOT`. `AA` is 1 once a power-policy write has been
attempted and 0 before any write. `WW` identifies the stopping point (0 entry
checks, 1 `CLIDR_EL1`, 2 cache geometry, `0x10 | core` preflight, `0x20 | core`
static `OFF` write and wait, `0x30` final recheck, `0x40` cache clean).

`finish()` writes `FAULT` as `0x0c0400SS` (with loader status in `SS`) before
stopping the card and returns to ROM FEL entry `0x20` when `PP` remains 0. If
the card fails to stop or a CPU policy write was attempted, stage 2 updates
`PP` to 11 or 12 and parks. An EL3 exception writes `0x0c0e00VV` (vector number
`VV`) plus the low 32 bits of `ESR_EL3`, `ELR_EL3`, and `FAR_EL3`, then parks.
`tools/a733-crumbs.py` decodes these words when `TAG` holds `0x53320001`.

## Records for the next miss

At every first FEL contact before issuing any write, the runner reads all eight
RTC general-purpose words (`0x07090100..0x0709011c`) and the WDT0 interrupt
status (`0x02050004`), as documented in [board-runner.md](../board-runner.md).
A warm return through the gate replaces `GP2` with a warm record, while `TAG`
and `LAST` preserve retained stage-2 progress. A missing record alone cannot
pinpoint where a hang occurred.
