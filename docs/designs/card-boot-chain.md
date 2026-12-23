# Watchdog recovery during card startup

**A second hang can strand the board.** If WDT0 expires while the OS is
serving, the [first-stage gate](card-boot.md#the-boot-loop-bound) can boot
the card again. Once boot0 runs after that reset, WDT0 alone cannot be
relied on to reset the board. The backup watchdog starts only at the first
OS renewal. A hang during boot0, stage 2 or early OS startup can therefore
require a power cycle.

## Watchdog ownership across the handoff

- The boot ROM disarms the CPUS-domain watchdog (S_WDG) on system reset.
  The [gate's cold path](../../boot/a733/card-fel-gate.S) replaces the
  request in RTC word GP2 with a cold record and arms WDT0 for 16 seconds
  (mode `0xb1`) before entering boot0.
- [Stage 2](../../boot/a733/stage2/loader.c) restarts WDT0 at gate admission,
  after card reads and before OS entry. It clears GP2 at admission. A reset
  before the OS marks itself as serving normally takes the warm path to
  the ROM USB loader (FEL).
- The [OS supervisor](../../apps/os/services.c) waits for the watched
  services to report before its first normal renewal. The
  [renewal code](../../apps/os/watchdog.c) arms S_WDG then and restarts
  both watchdogs. The [software reset fallbacks](../../apps/os/boot.c)
  require the CPU to reach the requested stop. A stalled CPU cannot use them.

## Measuring the OS row

The [runner](../../tools/board.py) starts ordinary boot-once runs and both
current stage-2 stop tests by software reset. The
[stage-2 expiry test](card-boot.md#measuring-f5-before-stage-3) on port 3-3
establishes WDT0 recovery after that start. The runner's `os` measurement
describes a different diagnostic that started by WDT0 expiry and armed
`0x41` in stage 2. Neither current stop build does that.

The [host model](../../tools/boot_chain.py) matches the arming sequence,
mode and execution after boot0. All three stages match the same
[power-up record](../evidence/card-fel-recovery.jsonl)
(`1794643114289036712-ab8b9952`). The model omits the reset that started
the boot. Admission therefore leaves recovery after a WDT0 expiry unproven.
The [failed card boots](card-boot.md#the-installed-gate-returns-every-warm-reset-to-fel)
left no readable stage record. Their last instruction is unknown.

## Early recovery remains open

For a boot that may hang after a WDT0 expiry, arrange physical recovery
until a watchdog has demonstrated recovery in that state. After an interrupted
update, a header read can establish which slot advertises a valid image.
Booting the surviving slot separately tests selection and startup.

To cover boot0, the gate could arm S_WDG alongside WDT0 on the cold path.
Stage 2 would restart both at each existing restart point. The card OS
would verify and renew both without disarming either. A direct return to
ROM `0x20` would need to disarm S_WDG first because that core reset skips
system reset initialization.
The ROM and gate before arming would remain outside this coverage.

Before changing the boot area, check that the longest gap between restarts
fits the watchdog interval, including DRAM training and the wait for service
reports. Follow the [backup and fallback rules](../goal.md) and
[storage-write review](../../AGENTS.md#review-gate-and-validation).
The discriminating check is a stall after boot0 and before the first OS
renewal on a card boot started by WDT0 expiry. Verify a fresh FEL return
with the retained stage record and no software reset fallback. If both
watchdogs run, the return alone cannot identify which one expired.

## Stage-2 progress words

Stage 2 writes its progress to the RTC general-purpose words
`0x07090100..0x0709011c` (`boot/a733/stage2/marks.h`). A WDT0 reset keeps
them and a power loss clears them, so the runner's first contact after a
stopped card boot reads where stage 2 stopped. Stage 2 writes no other RTC
word through them: GP2 (`0x07090108`) is cleared only by the gate-entry
code, and the cold-boot marker `0x070901f0` is never written. The stage-2
instruction models (`checks/standalone-boot-loader.py`,
`checks/remote-writers-model.py` and `checks/stage2-entry.py`) allow an
RTC write only to those words other than GP2, through
`checks/stage2_marks.py`, and each has negative cases for GP2, the marker,
a word past `0x1c`, an unaligned address and a narrow write.

| Word | Offset | Content |
| --- | --- | --- |
| TAG | `0x100` | `0x53320001`, layout version 1, written first |
| LAST | `0x104` | `0x0c03SSDD`: the step reached in `SS`, a detail in `DD` |
| GP2 | `0x108` | The gate record; not written through these words |
| SNAPSHOT | `0x10c` | The SD admission snapshot, or the CPU owner's refusal |
| FAULT | `0x110` | `0x0c04PPSS` from a finish, or `0x0c0e00VV` from an exception |
| ESR | `0x114` | The finish detail, or the low half of `ESR_EL3` |
| ELR | `0x118` | The SD driver's last error, or the low half of `ELR_EL3` |
| FAR | `0x11c` | The SD controller's interrupt status, or the low half of `FAR_EL3` |

When the gate has saved boot-loop times, stage 2 restores them to TAG
before marking OS entry. The stage-2 tag then no longer identifies the
record.

LAST encodes the following steps.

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
| `0e` | The gate's `0xb1` arming restarted; in the stop builds, the stop | 0; stop builds: 1 the system reset did not happen, 2 a ROM redirect word was cleared, 3 no expiry came |
| `0f` | Before the OS entry; in the stop builds, no reset came | 0 |

SD admission writes SNAPSHOT once, with boot0's state as it found it: the
SMHC0 module clock fields (bits 31, 26:24, 12:8 and 4:0), the PF bank
withstand mode (6:5), the bank selector (7), the detected bank level
(14:13), the SMHC0 bus gate and reset (15), PF6's pin function (30:27) and,
in 23:16, the check that refused it:

| Index | Refused check |
| --- | --- |
| 0 | None: admitted |
| 1 to 10 | Parent clock, interrupts masked, bus gate and reset, module clock, PF pin functions, PF pulls, PF bank voltage, command pending, card busy, internal DMA |
| 11 to 14 | PF6 writes, module clock writes, settle time, card absent |

A refusal by the CPU owner writes `0x0c05AAWW` to SNAPSHOT instead. `AA` is
1 once a power-policy write was made. `WW` names the step: 0 the entry
checks, 1 CLIDR, 2 the cache geometry, `0x10` plus the core number the
preflight, `0x20` plus the core number the static OFF write and wait,
`0x30` the final recheck and `0x40` the cache clean.

A finish writes FAULT `0x0c0400SS` with its status in `SS` before it stops
the card, and returns to the ROM's FEL entry at `0x20` when `PP` stays 0.
When the card does not stop, or a CPU power-policy write was made, stage 2
parks instead, and `PP` is 11 or 12. An exception writes FAULT with its
vector number and the three syndrome registers, then parks.
`tools/a733-crumbs.py` decodes the words when the tag is `0x53320001`.

## Records for the next miss

The runner reads all eight RTC general-purpose words
`0x07090100..0x0709011c` and the WDT0 interrupt status `0x02050004` at every
first contact, before any write ([board-runner.md](../board-runner.md)).
A warm return through the gate replaces GP2 with a warm record. Use TAG
and LAST to identify retained stage-2 progress. A missing record alone
cannot locate a hang.
