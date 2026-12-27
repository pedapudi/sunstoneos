<a id="autonomous-card-boot-that-always-returns-the-board-to-fel"></a>

# Autonomous microSD boot and recovery to FEL

On port 3-3, an owner power cycle booted a finite application from microSD and
returned its result to FEL, the A733 boot Read-Only Memory (ROM)'s USB loader.
Both ports ran the same application in a runner-requested boot-once test using
the earlier slot format. Using the current image-only sparse-slot loader and
version 3 OS contract, port 3-3 completed runner-requested card boots and port
3-1 booted [both `ssh-shell` slots](../status/storage.md) on request.
After a physical power cycle, 3-1 booted slot A generation 3.
[Power-cycle and recovery records](../evidence/card-fel-recovery.jsonl) ·
[Sparse-slot boot records](../evidence/radio.jsonl)

The first-stage recovery gate runs before Allwinner's `boot0` loader. It sends
requested recoveries to FEL and arms Watchdog Timer 0 (WDT0) before any card
boot. Once booted, the OS serves USB0 so the host runner can reclaim the board
with `reboot usb`. The gate also limits how often a hanging OS can automatically
reboot the card.
[First-stage gate](card-fel-recovery.md) · [Watchdog chain](card-boot-chain.md) ·
[Slot layout and handoff](../boot-slots.md)

The sections below use six recurring terms.

- **First stage.** The image the ROM loads from microSD into Static RAM (SRAM)
  at `0x47000`, consisting of the pinned `boot0` (SHA-256 `829ea8e3…`,
  optionally composed with the card DRAM restore variant via
  `tools/card-fel-image.py --restore-variant`) with updated initial branch,
  length, and checksum, followed by the gate.
- **Gate.** Position-independent AArch32 code at `0x83000` at the end of the
  first stage (1,008 bytes within the 1,020-byte budget) that runs before
  `boot0` and chooses between FEL and a card boot
  ([source](../../boot/a733/card-fel-gate.S)).
- **Marker.** Real-Time Clock (RTC) register `IC_CHARA` at `0x070901f0`. It
  reads zero only after the RTC supply (`VDD_RTC`) has been lost, and any keyed
  write latches `0x16aa` into its low half. Software cannot clear it.
- **Power epoch.** The interval between two losses of `VDD_RTC`.
- **Boot-once value.** `0xb0070c02` in RTC general-purpose register 2 (`GP2`,
  `0x07090108`), requesting one normal card boot.
- **Arming and restart.** Arming writes an enabled mode to WDT0's mode register
  (`0x02050014`). Restarting writes key `0x14af` to `0x0205000c`, resetting the
  countdown without changing the mode.

## A bootable card receives control at every system reset

The runner reaches FEL through a system reset, and the ROM loads a valid card
first stage before considering FEL. ROM addresses below refer to the board's
captured ROM (SHA-256 `a8e31821…`,
`~/.cache/sunstoneos/evidence/rom-copy-20261016-084055/physical-rom.bin`).

1. **The runner enters FEL by a WDT0 reset.** `reset()` in `tools/board.py`
   arms WDT0 in mode `0x41` (4 s nominal, 4.5 s on the internal RC clock) and
   waits up to 14 s for a new FEL instance. `sanity()` verifies the ROM's
   forced-FEL entry at `0x20`, and `mark_power_epoch()` records the reset
   words. Earlier images that ended via an AArch32 warm reset through the Reset
   Management Register (`RMR`, `a733_cpu_reset_aarch32` after writing `0x20` to
   `0x08001004`) also entered ROM vector `0x44` and reached the card, leaving
   the gate's warm record in `GP2` (for example `0x0c024000` after stage 0
   capture `1796751333886765364-7fb32cab`). Current OS images end via the stop
   supervisor's system reset (`reboot usb` writes `0x5aa5a55a` to `GP2`, which
   the gate directs to FEL, as described in [failure-return.md](failure-return.md)).
   A watchdog reset, a runner reset, and a power-up all start at vector `0x44`.
2. **Two software redirects are checked first.** At `0x164`–`0x178` the ROM
   jumps to `0x070501c4` when `0x070501c0` holds `0xfa50392f`, and at
   `0x1e4`–`0x1fc` it checks bits 15–0 of `0x070501d4` for `0xefe8`. Every
   first contact recording these words (244 on port 3-1 and 21 on port 3-3 by
   2026-12-08) read them as zero.
3. **The FEL input selects FEL only when held low.** The ROM samples bit 8 of
   `0x03000024` four times and enters FEL only on four low samples (`0x10134`,
   A733 User Manual V1.00 §3.1.4.1). Both boards read `0x00000101` (high), so
   the ROM proceeds to boot media, and no register write alters this pin.
4. **The microSD card is tried first.** SD controller 0 (`SMHC0`) leads every
   row of both boot-media tables (manual Tables 3-2 and 3-4).
5. **The SD loader tries three card locations.** The routine at `0xacf4`
   selects sector 16 (`0xad38`), sector 256 (`0xad5c`), or sector 2064
   (`0xad80`), tried in order (`0xb078`, `0xb094`, `0xb0b0`). For each
   candidate it reads one sector into `0x47000` (retrying once after controller
   re-initialization), checks the magic `eGON.BT0` (`0x3228`), checks that the
   length is a 512-byte multiple within the ROM's bound (`0x27e8`), reads the
   full image, and verifies the additive checksum (`0x3244`). The first passing
   candidate runs in AArch32 (manual Figure 3-2). Only when all three fail does
   the ROM advance to other media and finally FEL.
6. **The checksum conditionally covers images over 128 KiB.** The checksum
   routine verifies images longer than 128 KiB only when bit 18 of the
   eFuse-derived word cached at `0x000f3504` (loaded from Security ID (SID)
   offset `0x10` at `0x03006210`) is set (`0x3250`, `0x2a7c`). Both stock
   `boot0` (`0x3c000` bytes) and the gated first stage (`0x3c400` bytes) exceed
   128 KiB. Stage 0 below confirmed bit 18 is set on port 3-3, and the runner
   reads both words at first contact. Whether `boot0`'s checksum covers the
   Table of Contents 1 (TOC1) payload remains unchecked.
7. **The ROM ignores RTC FEL requests.** The vendor request `0x5aa5a55a` in
   `GP2` is checked by `boot0` (`829ea8e3@0x4a990`) and by the gate, never by
   the ROM itself.

With a valid header at sector 16, 256, or 2064, card code runs before FEL on
every reset the runner uses. The board reaches FEL only when card code branches
to ROM `0x20` or triggers a reset that brings it back to code that does. Two
early card boots on port 3-3 did neither (`1794619098327285673-8466a823` on
2026-11-13 and `1794675338482809309-27c7ed0f` on 2026-11-14) and required a
physical replug.

## The gate selects a card boot or FEL

The gate inspects `GP2` and the marker before `boot0` runs.

| State at gate entry | Decision |
| --- | --- |
| `GP2` holds the vendor request `0x5aa5a55a` | Replace with request record, disarm WDT0, branch to ROM `0x20` (FEL) |
| `GP2` holds the boot-once value `0xb0070c02` | Cold path once: write cold record with `ONCE`, disarm WDT0, arm `0xb1`, enter `boot0` |
| `GP2` requests a [trial](../boot-slots.md#try-a-candidate-on-a-working-image) with `0x7a1a0c02` (A) or `0x7a1b0c02` (B) | Require the set marker, a clean trial stop in LAST and clear FAULT. Consume the request into a cold record for that slot or enter FEL. Host model only. |
| `GP2` holds the one-shot DRAM retrain value `0x7e7a0c02` (`A733_CARD_FEL_RETRAIN`) | Cold path once (no `ONCE` flag): replace `GP2` with plain cold record, disarm WDT0, arm `0xb1`, enter `boot0` (`card_preflight` consumes the RTC `FAULT` retrain bit and runs full training) |
| `GP2` holds the running value `0x5e7e0c02`, and the two earlier such resets were not both within 10 minutes | Cold path: record this reset's time in `TAG`, store a plain cold record showing the entry mode, disarm WDT0, arm `0xb1`, enter `boot0` |
| `GP2` holds the running value, and the older of the two earlier such resets was less than 10 minutes ago | Warm path ([boot-loop bound](#the-boot-loop-bound)): mark `TAG` held, store a warm record, branch to ROM `0x20` |
| Marker low half zero (`VDD_RTC` was lost) | Cold path: set marker, disarm WDT0, arm `0xb1`, enter `boot0` |
| Marker set, no request or allowed cold value | Warm path: store warm record in `GP2`, disarm WDT0, branch to ROM `0x20` |

The cold path sets the marker. Later resets in that power epoch return
to FEL unless GP2 requests a card boot. The runner clears stale requests
at first FEL contact.

Between 2026-11-12 and early 2026-12-08, port 3-3 recorded 60 first contacts
and 58 warm-path returns (both RMR resets and WDT0 expiries) with zero failed
returns. Twenty of those returns followed images that had written the microSD
card (`storage_boot_area` or `storage_scratch`), confirming that ROM card reads
succeed after SunstoneOS's SD driver has used the card.

Early experiments isolated the effect of re-arming WDT0 after `boot0`.

| Card boot | Epoch started by | Last WDT0 mode write before the stop (inferred) | Returned |
| --- | --- | --- | --- |
| Boot-once, 2026-11-13 | WDT0 expiry | Stage 2's `0x41` over the gate's counting `0xb1`, after `boot0` | No |
| Power-up, 2026-11-13 (`1794643114289036712-ab8b9952`) | Power-up | The gate's `0xb1` from mode 0, before `boot0` | Yes |
| Boot-once, 2026-11-14 | WDT0 expiry | Stage 2's `0x41` after its own disarm, after `boot0` | No |
| Power-up, 2026-12-08 (`1796717516668170210-162af04e`) | Power-up | The gate's `0xb1` from mode 0, before `boot0` | Yes |

In the 2026-12-08 power-up, stage 2 recorded a failed slot load (status 4, step
`0x0a`) and parked, and the gate's arming reset the board into the warm path.
Neither failed boot left readable words afterward, so the mode write in the
third column of those failed rows is inferred from the installed code. If a
hang had occurred in the ROM or `boot0` before stage 2, the gate's arming would
have remained active instead.

## The boot-loop bound

A serving OS that hangs leaves the running value in `GP2`, causing each
watchdog reset to boot the card again and reconnect USB0. On 2026-12-13 a
looping image on port 3-1 re-enumerated every 103 s, and similar loops wedged
the host USB port twice (`device descriptor read/64, error -110` until the USB
controller was rebound). Because a resident OS has no fixed run timeout, the
gate bounds the reboot rate instead.

When a reset enters with the running value, the gate reads the RTC calendar
(`DAY` at `0x10` and `HMS` at `0x14`, which run from power-up and survive
resets) and compares it with the two prior hang-reset timestamps stored in
`TAG` (`0x07090100`). If the older timestamp is less than 10 minutes ago, this
is the third hang reboot inside the window. The gate sets the held bit in `TAG`
and takes the warm path to FEL (where policy `0` disarms WDT0 so the board
waits for host recovery). Otherwise the gate replaces the older timestamp with
the current time and takes the cold path.

- **Three boots in ten minutes.** Each card boot causes 2 to 3 host USB
  connections (OS USB0, then FEL or the next boot), while the host loop guard
  ([`tools/usb_guard.py`](../../tools/usb_guard.py)) pauses a port after more
  than 2 unexplained connections in 10 minutes. An hourly hang recovers
  autonomously, while a tight crash loop stops in FEL on its third boot.
- **Scope.** Only hang resets of a serving OS increment the loop history.
  `reboot` writes `A733_CARD_FEL_BOOT_ONCE`, `reboot usb` writes `0x5aa5a55a`,
  and power-up finds the marker zero, so none of those paths count.
- **Preservation of `TAG`.** `TAG` is the only RTC general-purpose word left
  unchanged after OS EL3 startup. Stage 2 saves it at entry and restores it
  with readback right before entering the OS (returning to FEL with status 7,
  detail 6 if readback fails). The OS's EL3 start preserves a `TAG` carrying
  the loop magic.
- **Layout.** Defined in
  [`include/a733_card_fel_gate.h`](../../include/a733_card_fel_gate.h)
  (`A733_CARD_LOOP_*`), `TAG` stores magic `0xb0` in bits 31–24 (bit 24 set
  once held), the older timestamp in bits 23–12, and the newer in bits 11–0.
  Each timestamp counts calendar seconds in 4 s units modulo 4096 (always made
  nonzero, wrapping after 4.55 hours). A calendar read straddling midnight
  appears a day late and counts as outside the window. `tools/a733-crumbs.py`
  decodes the word as `card_loop`. On a boot-once run, the runner treats `TAG`
  recording a new time during the run as a failed boot because the board reset
  unexpectedly.
- **Stopped calendar fallback.** If the calendar stopped advancing, every
  interval would read zero and the third hang reset of a power epoch would
  still enter FEL, protecting the host.
- **Clock source.** The window measures 10 minutes of RTC time. On the internal
  RC oscillator an RTC second ran slower (about 1.19 s, or 0.73× real time in
  the proof below, giving about 13.7 real minutes). At OS start,
  `apps/os/rtc.c` switches to the 32.768 kHz crystal when healthy
  ([RTC design](rtc-rc-alarm.md), -72 ppm), and that selection persists across
  watchdog resets so subsequent windows track real time.

[`checks/card-fel-recovery.py`](../../checks/card-fel-recovery.py) runs the
gate in Unicorn through 103, 250, and 310 s loops, midnight rollover, 4.55 h
wrap, foreign `TAG` values, and non-counting entries. Compiling an OS image
with `-DSUNSTONE_TEST_HANG_AFTER_RUNNING_S=N` hangs the supervisor `N` seconds
after writing the running value to test the loop bound on hardware.

On port 3-1 (`1797235068947722947-f69ebead`), a boot-once run with `N = 5`
produced three OS boots 33 s apart (one USB0 connection each) and then entered
FEL at 99 s with nothing following. `TAG` read `0xb172972f` (held with the
first two times) and `GP2` read `0x0c0240b1` (warm entry from WDT0). That run
predated the crystal selection at OS start.

## Rejected escapes

- **Writing the card boot header per run and erasing it afterward.** A stranded
  run leaves the header intact because only FEL can erase it, so the next
  power-up boots the card again. It also costs two boot-area writes per run and
  conflicts with autonomous power-on boot.
- **Booting only while an RTC or PMIC flag is set.** Both lose state when
  `VDD_RTC` drains (port 3-1 read the marker as zero after power loss on
  2026-12-08), preventing hostless power-on boot. The boot-once value scopes
  this mechanism to one runner-requested reset.
- **Setting the ROM redirect at every contact** (`0x070501c0 = 0xfa50392f`,
  `0x070501c4 = 0x20`). Retention across a WDT0 reset is unmeasured, so a
  partial loss could either jump to address 0 or trigger gate refusal F2.
- **Using `S_TWD` at `0x07022000`.** The manual lists the base address without
  documenting its registers.

## The escape: one arming per card boot

Card boot keeps the gate's decision and enforces five rules for every stage
that follows.

1. **The gate decides before `boot0`**, as tabled above.
2. **The gate's cold-path arming is the only WDT0 arming in a card boot.**
   The gate writes mode `0` and then `0xb1` (16 s nominal, measured at 18.14 to
   18.17 s on port 3-1 and 16.97 s on port 3-3 on the internal RC clock). It
   does not read the cold-path arming back, so an ignored write leaves `boot0`
   unguarded (failure mode F3). `boot0` never touches WDT0
   ([boot0 analysis](../vendor-firmware/boot-rom-and-boot0.md#boot0-takes-the-same-path-after-a-watchdog-reset-as-after-a-power-up)).
   Stage 2 and the OS write only the WDT0 restart key `0x14af` during normal
   operation and never modify WDT0 mode, configuration, or output outside the
   OS stop's explicit reset sequence (`resident_reset` in `apps/os/boot.c`).
   Every stage ends either via that explicit system reset or by stopping
   restarts so the watchdog expires into the gate's warm path.
3. **The gate permits autonomous card boot and the runner reclaims a serving OS
   over USB0.** When a run finds the OS USB0 device or its boot-once wait ends,
   the runner sends `reboot usb`, and EL3 writes `0x5aa5a55a` to `GP2` so the
   gate enters FEL ([runner recovery](../board-runner.md)).

   `tools/boot-slots.py` sets the autonomous-boot flag (`bit 0`) on planned
   slots, and stage 2 enters the OS when the gate's cold record has `ONCE` set
   or the selected slot carries that flag. A pending slot also requires
   a matching trial request.

   Hang recovery uses `A733_CARD_FEL_RUNNING` (`0x5e7e0c02`) in `GP2`. The OS
   writes that value at the first renewal after every started service reports,
   and `os_watchdog_policy` (`apps/os/watchdog.c`) renews only while `GP2`
   still matches its last write. A watchdog expiry finding `0x5e7e0c02` takes
   the gate's cold path, overwriting `GP2` with a plain cold record so the next
   boot must reach serving state again to earn another automatic retry. A hang
   before serving enters FEL unless stage 2 armed one normal boot for an
   unconfirmed trial. Every stop target except `reboot` clears `GP2` before
   stepping the owners so a hang during shutdown goes to FEL. Bench boots never
   write `0x5e7e0c02`, keeping their hangs on the warm path to FEL with
   breadcrumbs intact.
4. **The bench installer writes the header sector last and re-zeros it on
   failed readback.** See
   [Writing and removing the first stage](#writing-and-removing-the-first-stage).
5. **The runner guards the gate's preconditions.** It sets the marker and
   clears stale card boot requests at every first contact, and
   refuses a boot-once run while `tools/boot_chain.py` reports an unproven
   stage. On a gated card port, images must also never write the ROM redirect
   words (`0x070501c0`, `0x070501c4`, `0x070501d4`).

The elements of a rule 2 card boot have three board records.

| Element | Record |
| --- | --- |
| The gate's `0xb1` arming, made from FEL, expires in an epoch started by a WDT0 expiry | Port 3-1, `1794675168534838087-526c0fd2` (18.158 s); port 3-3, `1796751412657024876-0fac5078` (16.973 s) |
| The gate's arming, made before a full `boot0` run, expires after stage 2 has restarted it in an epoch started by a power-up | Both power-up card boots in the table above |
| `boot0` leaves the WDT0 clock on the RC oscillator | On 2026-12-08 port 3-3 read `LOSC_CTRL = 0x401c` (bit 0 clear) after `boot0` ran, and `boot0`'s only clock-source store switches only when bit 0 reads set |

Rule 2 eliminates stage 2's post-`boot0` WDT0 mode write at the cost of a
longer hang recovery interval (at most 18.2 s rather than 4.5 s).

### What each stage does under the rules

- **Stage 2 for the OS (`a733-stage2`).** Carries no arming of its own. Under
  rule 3 it enters the OS only when the gate record carries `ONCE` or the slot
  header sets bit 0, returning to FEL through RMR (detail `0xb1`) otherwise.
  Before branching, it drains and closes `boot0`'s console `UART0` (`0x02002e00`
  reset bit 16 then gate bit 0, waiting up to 10 ms for transmitter empty so the
  OS Bluetooth driver can move the shared `APB_UART` clock parent above 24 MHz
  for 3,125,000 baud, fixing card boot `1797207788747197845-abb568fa` detail
  16). It then re-verifies WDT0 (`0xb1`, configuration 1, output 2, redirects
  clear, `GP2` clear), writes restart key `0x14af` once, marks step `0x0e`, and
  writes the version 3 OS contract (`armed_at` at that restart, `expires_at`
  16 s later). `checks/stage2-entry.py` verifies that this restart is its sole
  WDT0 write.
- **The stopping stage 2 (`a733-stage2-armed-stop` and
  `a733-stage2-expiry-stop`).** Built with `A733_STAGE2_STOP_ARMED` (and
  `A733_STAGE2_STOP_EXPIRY` for the expiry variant), neither build enters the
  OS. On a boot-once boot, `armed-stop` marks step `0x0e` and resets through
  `WDT_SRST_REG`, falling back after 100 ms to re-arming `0xb1` (step `0x0e01`),
  waiting 26 s (16 s nominal plus 10 s runner margin), and making an RMR return
  (step `0x0f`, status 8, detail `0x1b1`). `expiry-stop` stops restarting WDT0
  first and waits 26 s for the gate's expiry before falling back to
  `WDT_SRST_REG` (step `0x0e03`). Any non-boot-once cold boot returns to FEL at
  once (detail `0xb1`).
- **The OS (`apps/os/watchdog.c` and `apps/os/boot.c`).** Admits a version 3
  contract with mode `0x41` (4 s bench arming) or `0xb1` (16 s card gate
  arming) and restarts WDT0 with key `0x14af` alone. At its first normal
  renewal, `apps/os/watchdog.c` arms the independent CPUS-domain watchdog
  `S_WDG` (`0x07021000`, mode `0xb1`) and restarts both watchdogs on every
  subsequent renewal so a hang still resets the board in epochs where WDT0
  fails after `boot0`. On a fatal fault, renewal stops so hardware expiry
  resets the board. On an explicit requested stop (`resident_reset` in
  `apps/os/boot.c`), core 0 sets `GP2`, clears any redirect words, disarms
  WDT0, and issues `WDT_SRST_REG`, falling back to `S_WDG` software reset,
  AXP8191 PMIC restart (`0x55` bit 6 over `S_TWI0`), and finally re-arming WDT0
  `0xb1`.
- **The raw-extent writer (mode 10 of `apps/storage-write-test`).** Follows the
  header-last order in
  [Writing and removing the first stage](#writing-and-removing-the-first-stage)
  for every multi-sector extent outside sector 0. `checks/storage-write-guard.py`
  tests the order, body mismatch, and header mismatch cases.
- **The runner (`tools/board.py` and `tools/boot_chain.py`).** Reads the ROM
  cached word `0x000f3504` and SID word `0x03006210` at every first contact,
  starts boot-once runs with `WDT_SRST_REG`, and checks the expected warm
  record (`0x0c0240b1` on expiry). In `tools/boot_chain.py`, all three active
  stages (`boot0`, `stage2`, and `os`) specify `from-0`, mode `0xb1`, and
  `after boot0 on software reset`, matching the port 3-3 stage-2 expiry record
  `1796771435750716143-dc72d2c9` (while `after boot0 on power-up` matches
  `1794643114289036712-ab8b9952`, and `after boot0 on WDT0 expiry` remains
  unproven).

Still open under rule 5 is enforcing refusal of redirect-writing images on a
gated port in the runner.

### Failure modes

| | Condition | Result | Basis |
| --- | --- | --- | --- |
| F1 | No valid header at sectors 16, 256 or 2064 | ROM enters FEL | ROM steps 4 and 5 |
| F2 | A ROM redirect word is nonzero at a warm gate entry | The gate records `0x82` and parks with WDT0 as found, leaving the board off USB until power loss | Gate source (`refuse`), every recorded contact read zero, rule 5 removes known writers, and the stopping stage 2 clears redirect words before resetting |
| F3 | The gate's cold-path arming does not take | `boot0`, stage 2, and the OS run unguarded, so a hang needs a replug while an RMR return still reaches FEL | The cold path writes the arming with no readback (the `0x86` readback exists only on warm and request paths) |
| F4 | A hang in `boot0`, stage 2, or the OS | The arming expires within 18.2 s, entering FEL on the warm path except after the OS served (which reboots the card under rule 3) | Rule 2, board records above, and `checks/card-fel-recovery.py` running-value cases |
| F5 | The gate's arming does not expire after `boot0` | The stopping stage 2 triggers software reset and falls back to RMR after 26 s, while a hang before the stop needs a replug | Measured not to happen on port 3-3 after a software reset (`1796771435750716143-dc72d2c9`) and after power-up, while the two earlier WDT0-expiry card boots that did not return remain unexplained |
| F6 | A healthy image restarts WDT0 indefinitely | The runner reclaims it with `reboot usb` over USB0, whereas an image without USB0 would hold the board until power removal | Rule 3 and always-on USB0 in the OS |
| F7 | A first-stage write is interrupted | The header is absent (FEL) or the complete new image is present | Header-last write order |
| F8 | A header reads back wrong after its write | The writer re-zeros the header sector immediately, and if that also fails the ROM checksum refuses a damaged body and enters FEL | Step 6, with bit 18 of `0x000f3504` and `0x03006210` confirmed set on port 3-3 in stage 0 |
| F9 | Power is lost during stage 2 card reads | The next power-up repeats the cold path | Stage 2 accesses the card read-only, while OS FAT32 writes follow their own recovery policy |
| F10 | The ROM hangs, or power-up hangs before the gate arms WDT0 | Requires a physical replug | No watchdog is armed yet |
| F11 | `boot0`'s DRAM initialization fails | `boot0` branches to ROM `0x20` (FEL) with no replug | `boot0`'s built-in failure path |

A hang of a serving OS reboots the card under rule 3, while every other hang
ends in FEL so the board awaits a host command or power cycle.

## What is written where

Sectors are 512-byte card sectors. Port 3-3's scratch card (CID
`2750485344333247120000029d014c47`) holds the layout below, confirmed by the
stage 0 capture on 2026-12-08 (`1796751333886765364-7fb32cab`).

| Sectors | Contents | Constraint |
| --- | --- | --- |
| 0 | MBR, one FAT32 partition at sector 139,264 | Unchanged by the boot path |
| 16..497 | First stage, 246,784 bytes, SHA-256 `15bffc5a…` (gate `9a0c4b9d…`) | The ROM's first candidate |
| 256 | Inside the first stage | `boot0` body bytes (magic appears only in its own header), ROM's second candidate |
| 2048 | A FAT32 boot sector left from the card's earlier partition | Ignored by the ROM |
| 2064 | Zero | Must hold no `eGON.BT0` header, ROM's third candidate |
| 8192 | Slot A header | [boot-slots.md](../boot-slots.md) |
| 16384 | Slot B header | Zero at stage 0, later populated by updates |
| 24496..24499 | `boot0` parameter region | Must stay invalid because `boot0` trains from it when valid |
| 24576 | `boot0`'s second TOC1 location | Must hold no TOC1 |
| 32800.. | TOC1 package with the stage-2 monitor, at most 8,160 sectors | Held the earlier 96-sector stopping build until stage 1 |
| 40960.. | Slot payloads | Allocation record |
| 139264.. | FAT32 partition (60,928,000 sectors) holding OS files ([boot-slots.md](../boot-slots.md#the-cards-files)) and storage scratch space | `scratch-cards.json` |

The first stage's `eGON.BT0` header sits at the start of sector 16.

| Offset | Field | Value |
| --- | --- | --- |
| `0x00` | Branch | Into the gate at `0x83000` (stock branches to `boot0`'s reset stub `0x47b00`) |
| `0x04` | Magic | `eGON.BT0` |
| `0x0c` | Checksum | 32-bit sum of all words, computed with this field set to `0x5f0a6c39` |
| `0x10` | Length | `0x3c400` (stock `0x3c000`), a multiple of 512 within the ROM's `0xa7800` limit |
| `0x18` | Run address | `0x47000` |

The gate sits at file offsets `0x3c000` onward (code plus a 32-bit WDT0 policy
word of zero, padded to two sectors). Its cold path branches to `boot0`'s reset
stub at `0x47b00`. `boot0` then loads TOC1 from sector 32800 (or 24576), and
stage 2 loads the newest verified slot with fallback to the other slot.

### Port 3-1's card

The original 64 GB card removed from port 3-1 reported 122,138,624 sectors and
held the layout below. The [replacement card](../status/storage.md) uses the
[8 MiB layout](../boot-slots.md#card-layout) with both slots installed.

Before provisioning, a read-only capture of 16,193 sectors
(`1796800199025383213-1a37d087`, 2026-12-08) found an MBR with one FAT32
partition at sector 32,768 (122,105,856 sectors, whose reserved sectors
overlapped TOC1 sector 32800), a zero boot area, and one root directory
(`SUNSTO~1`). Scratch and boot-area write approvals applied to that specific
card identity only.

Provisioning followed port 3-3's order under standing approval, with every
write passing readback at status 0.

| Run | Write |
| --- | --- |
| `1796804650055437382-c554f28b` | Sectors 16..497: the first stage `15bffc5a…` |
| `1796804697702995575-720ad2e4` | Mode 9: a FAT32 volume at `[139,264, 139,264 + 121,999,360)` inside the old partition |
| `1796804746087962650-f2f75bc2` | Sector 0: MBR `93573192…` moving the partition to 139,264 for 121,999,360 sectors |
| `1796804782880067834-20ab396b` | Sectors 8192..24579 zeroed |
| `1796805116242635502-febad7b3` | Sectors 32800..32895: stage 4 TOC1 `c08f3891…` |
| `1796805189141608204-43648569`, `1796805228855775841-07526cb7` | Slot A generation 1, flagged (refused at entry due to port 3-3 SID) |
| `1796805459694309022-50264a69`, `1796805493208005679-c9dec2e6` | Slot B generation 2, flagged, header `221c6aac…`, payload `0b187cd8…` |

Formatting the FAT32 volume preceded the MBR write because mode 10 mounts the
partition named in the new MBR before closing the card. Slot allocations
matched port 3-3 (`40960:49152` and `90112:49152`).

The first card boot (`1796805360184835948-bb827a31`) returned through the gate
after stage 2 refused slot A at step `0x0c` detail `4` because that older
slot's session carried port 3-3's SID. Slot B carried port 3-1's SID and passed
(`1796805531120892377-61460dfe`, 25.297 s after reset request, `GP2 =
0x0c0240b1`, `LAST = 0x01115000`, `FAULT = 0`, `FAR = 0x7d1c0955`, `ESR = 16`,
`ELR = 0x52534c54`). Port 3-1's `0xb1` interval measured 18.16 s compared with
port 3-3's 16.97 s, and stage time budgets use the longer interval.

### Writing and removing the first stage

Because the ROM checksum over 128 KiB is fuse-conditional (step 6), multi-sector
writes outside sector 0 in mode 10 of `apps/storage-write-test` use a
header-last sequence so the card always holds either no valid header or a
complete verified image. For the first stage, the header sector is sector 16.

1. Write the first sector as zeros and verify readback, leaving sector 16
   unbootable.
2. Write the remaining sectors and verify readback. Stop immediately on any
   mismatch so the first sector stays zero.
3. Write the first sector and read the full extent back.
4. If readback differs, re-zero the first sector immediately and verify
   readback (`recoveries = 1` when zeros verify, `2` if re-zero fails).

TOC1 and slot updates follow the same order. Removing card boot takes a single
zero-sector write at sector 16, leaving no valid header at sectors 16, 256, or
2064 so the ROM enters FEL.

## The boot timeline records each handover

The gate, optional DRAM hook, stage-2 loader, and OS sample the board's 24 MHz
generic counter and divide timestamps by 24 MHz relative to counter start (the
software reset on boot-once runs). Host-side runner wall clocks include USB and
command overhead, and supervised FEL uploads start with the counter already
running (use milestone differences there).

`hash` is a duration covering only SHA-256 hashing of the selected slot's
extents. Subtracting `hash` from `handoff - header` yields card reads, any
failed slot attempt, and entry preparation. Missing samples print as `absent`.

| Field | Recorded by | When |
| --- | --- | --- |
| `gate` | FEL recovery gate (`boot/a733/card-fel-gate.S`) | Cold path, after WDT0 is armed |
| `dram_enter`, `dram_ready` | Card DRAM hook (`boot/a733/card-ddr-entry.S`) | At `boot0`'s `init_DRAM` call and return (restored or trained) |
| `stage2`, `header`, `hash`, `handoff` | Stage 2 (`boot/a733/stage2/loader.c`, report words 8, 48, 49, and 9) | Entry, after slot headers, selected-slot hash duration, and report publication before branching to the OS |
| `os`, `ready` | The OS | EL3 startup and after OS startup hooks complete |

The gate and optional DRAM hook record their timestamps in shared SRAM at
`0x86080..0x8609f` (magic `BTL1`, `include/a733_card_ddr_decision.h`). On card
entry the OS reads those words at EL3 and clears the magic.
`info diag/boot-timeline` reports the ticks alongside stage-2 bytes read, SD
bus mode, configured clock, `slot` and `generation` (when stage 2's report
matches this boot's epoch and generation), `os_ready_ticks`, `app_main_ticks`,
and `app_finished` (set when `ss_finish` publishes a result). Health checks
still inspect the application result or readiness signal. In logs,
`stage-2 handoff` prints `armed_at`, which slightly precedes stage 2's
`handoff` report timestamp.

After an autonomous restart, check `retained_stop` in the same command.
A valid supervisor record can also supply `retained_task`, `retained_age_ms`
and, for a stalled worker, `retained_worker_token`. The token belongs to the
earlier application. The record identifies neither the earlier slot nor
the physical reset source. A requested one-shot boot omits these fields.

The SD0, storage, radio, and network owners log counter timestamps for card
open, 1.8 V reopen, SDR104 tuning, card ready, `volume probed`,
`volume mounted`, radio power/firmware/scan/association, DHCP, and SSH.
[SD0 open](../../apps/os/large_sd.c) · [Volume mount](../../apps/os/storage.c) ·
[Radio milestones](../../apps/os/board-radio.c) · [DHCP milestones](../../network/net_lwip.c)

On port 3-3, a boot-once run with a remembered Wi-Fi channel and 125 ms initial
DHCP retry recorded stage-2 handoff at 0.681 s, FAT32 mount at 0.905 s, Wi-Fi
association at 2.817 s, and a DHCP lease at 2.968 s from target reset
([radio.jsonl](../evidence/radio.jsonl), `1797817209169266198-e3fe4edd`).

Separate DRAM-restore boot-once runs on port 3-3 measured host-side OS USB
enumeration at 8.531 s and 8.532 s with an admitted restore record under the
experimental unknown-temperature policy versus 13.411 s with full training
([dram-training-restore.jsonl](../evidence/dram-training-restore.jsonl)).

## Coexistence with the scratch partition and backups

- **Separate write classes.** Within the OS, the write fence
  (`include/a733_storage_fence.h`) admits `CMD25` only inside the FAT32
  partition at or above sector 139,264 for the matched CID, plus one
  explicitly opened boot window via `ss_card_boot_begin` (slot A, slot B, or
  the monitor package at `32,800..40,959`). Sector 0 and the first stage stay
  outside every OS window and are written only through FEL via the
  [native boot-write probe](../../apps/sd-boot-write-probe/README.md) under
  separate approvals.
- **Recovery data.** Follow the [card-specific rule](../goal.md#preserve-recovery-and-storage). On an
  [owner-released card](../boot-slots.md#owner-released-scratch-cards), keep
  preimages of planned extents. The first-stage writer checks sectors `0:1` and
  `16:496` against a fresh capture, and slot installation separately verifies
  monitor, headers, and payloads.
- **Slot fallback.** Updates always target the standby slot with a higher
  generation so the previous slot remains selectable.
- **Card-bound approval.** Bind write approval to CID, capacity, and port, and
  re-verify all three after any card swap.

## Qualification stages

The original tests on 2026-12-08 and 2026-12-09 used slots with a session
extent at `0x41f00000` plus asset extents. Stage 4 also covers the resident
OS on the replacement card with the current image-only format.

### Stage 0: no card boot and no card write

- **Read-only capture on port 3-3 (`1796751333886765364-7fb32cab`,
  2026-12-08).** Captured 508 sectors (`0`, `16..511`, `2048`, `2064`, `8192`,
  `16384`, `24496..24499`, `24576`, `32800`, and `40960`). Every sector
  matched prediction (MBR with FAT32 at 139,264, first stage `15bffc5a…` at
  16..497, zeros to 511 and at 2064/16384/24496..24499/24576, slot A header at
  8192, 32,360-byte stopping TOC1 at 32800, backup hash `70fe2e36…`). Passed.
- **FEL-only `--rearm-expiry gate` on port 3-3 (`1796751412657024876-0fac5078`,
  2026-12-08).** Ran the proof-policy gate from SRAM after a `0x41` session
  reset, disarming WDT0, arming `0xb1`, and returning to FEL. Expiry arrived at
  16.973 s (inside the 16–21 s window, compared with 18.158 s on port 3-1, a 7%
  RC clock difference) through the warm path
  ([board-runner.md](../board-runner.md#wdt0-re-arm-expiry-test)). Passed.
- **FEL-only `--rearm-expiry srst` on port 3-3 (`1796756299476789655-02511812`,
  2026-12-08).** Wrote `0x16aa0001` to `WDT_SRST_REG` (`0x02050008`, manual
  §8.3.6.3) with WDT0 disarmed. A fresh FEL instance appeared in 0.567 s
  through the warm path with `GP2 = 0x0c024000`, marker `0x16aa16aa`, `LAST =
  0`, `FAULT = 0`, and WDT0 in mode `0` (unlike WDT0 expiry, which left mode
  `0xb1`). Passed.
- **First-contact checksum fuse words.** `0x000f3504` read `0x000f3390` and
  `0x03006210` read `0x00040400`, both with bit 18 set, confirming that the ROM
  verifies checksums on first stages over 128 KiB (step 6, F8).

### Stage 1: card writes, no card boot

Stage 1 performed two header-last boot-area writes on port 3-3's scratch card
via mode 10 of `apps/storage-write-test` (`cc7e5667…`, backup `70fe2e36…`,
approvals under `~/.cache/sunstoneos/build/card-boot-1208/s1/`).

1. **Stopping stage 2 TOC1** (`9b7c1475…`, 96 sectors at 32800, 32,104-byte
   stopping build, `layout` direction).
2. **First stage rewrite** (`15bffc5a…`, sectors 16..497, `install` direction,
   manifest `0904c5b2…`), verifying header-last order on the ROM's boot extent.

Both initial runs (`1796752391438194120-b2ee1fd6` for TOC1 and
`1796752816653233664-809c5f2f` for the first stage) completed their card writes
(confirmed by read-only captures `1796752466317653887-c00e5614`,
`1796752734756861376-a0378089`, and `1796752916597149289-d0a2d57d`) and then
parked during core-0 ROM return after `RETURN_POWER_DOWN` on core 7, letting
WDT0 `0xb1` return the board cleanly to FEL via the warm path. Adding
`RETURN_RETAINED` identified core 0 reason `32` (`os_cpu_return_spi_restore()`
in `apps/os/cpu-return-spi.c`) caused by routing USB0 `INTID 188` in commit
`506a03ff3`.

| Images | Runs that reached the return path | Returned |
| --- | --- | --- |
| Without `506a03ff3`, every kind | 846 | 846 |
| Without it, storage-write with SD interrupt completion (modes 0, 2, 3, 9 and 10) | 26 on 3-3 | 26 |
| With it, storage-write mode 10 (`b2ee1fd6`, `809c5f2f`) | 2 on 3-3 | 0 |

**Root cause (corrected 2026-12-13).** All 1,398 return reports showed
`GICD_ISENABLER5 = 0x10000000` at handoff because the boot ROM leaves `INTID
188` enabled, causing `os_cpu_return_spi_save()` to refuse saving whenever
`INTID 188` appeared in the route table (confirmed on port 3-1 run
`1797186584737690959-9ae2fab3`). Updating the save path to preserve `INTID 188`
as ROM state (`rom_held`) fixed the return (`1797187008998876256-59903b08`).
The rewrite rerun with the fixed image (`510b8b43`, run
`1796753759973490219-66ae8fab`) passed every prediction (status 0, four write
calls, 247,296 bytes, zero mismatches, readback `15bffc5a…`, unchanged sector
0, `RETURN_ROM`, warm record `0x0c024041`), completing stage 1.

### Stage 2: one boot-once card boot to stage 2's stop

**Status: passed on 2026-12-08 after the `DMAC` mask fix (see results below).**
One boot-once run on port 3-3 booted the card and stopped in stage 2, with both
the runner and the stopping stage 2 resetting through `WDT_SRST_REG` so neither
reset depended on WDT0 expiry.

**What the card held.** The first stage `15bffc5a…` at 16..497 (gate and
`boot0`, read back in stage 1) and slot A's header (`a6e2ca91`) at 8192 with
the `hello-compute` image `0dffa6a2` of the 2026-11-14 boot-once run. At 32800
the card held TOC1 `94a0c9ff…` (96 sectors) carrying the resetting stop build
(`A733_STAGE2_STOP_ARMED`, 32,392 bytes, monitor `7b0b9624…`).

**The stopping build returns three ways.** After a boot-once boot it loads
slot A, restarting WDT0 after each read, marks step `0x0e`, publishes
`ENTERED`, and executes four steps.

1. Clear any nonzero ROM redirect word (`0x070501c0`, `0x070501c4`,
   `0x070501d4`) and mark step `0x0e02` so the gate's warm path cannot park
   (failure mode F2).
2. Disarm WDT0 and write the reset request to `WDT_SRST_REG`. Stage 0 measured
   this reset at 0.567 s from FEL, preserving `GP2` and the marker while
   leaving WDT0 in mode `0`.
3. If the board still runs 100 ms later, re-arm `0xb1` from mode `0` in the
   gate's order (output 2, configuration 1, mode `0xb1`, restart) and mark step
   `0x0e01`.
4. If no reset arrives 26 s after that restart, mark step `0x0f` and return to
   FEL through RMR (ESR detail `0x1b1`).

`finish()` resets the system the same way before parking (`FAULT` bits 15–8
equal 11 when the card controller does not stop or 12 when a CPU stays
retained). Any cold boot without the boot-once flag returns to FEL at once
through `finish()` (detail `0xb1`). `checks/stage2-entry.py --variant
armed-stop` checks every branch in a CPU model.

**Sequence.** After first contact the runner writes `0xb0070c02` to `GP2` and
reads it back with the marker. With `--boot-once-measure stage2` it verifies
WDT0 is disarmed and writes the reset request to `WDT_SRST_REG` (accepting a
USB disconnect on that request). The ROM loads the first stage, the gate takes
its cold path from WDT0 mode `0` (writing its cold record and arming `0xb1`),
`boot0` trains DRAM and loads TOC1, and stage 2 opens the card, loads the
selected slot, and resets through `WDT_SRST_REG` into the gate's warm path and
FEL. Starting from `WDT_SRST_REG` avoided the WDT0-expiry start shared by the
two earlier non-returns (2026-11-13 and 2026-11-14).

**Prediction.** The board returns through the gate's warm path with `GP2 =
0x0c024000` (WDT0 mode `0` at gate entry), marker `0x16aa16aa`, stage-2 tag
`0x53320001`, `LAST = 0x0c030e00`, and `FAULT = 0`.

**Worked time budget**, in seconds from the runner's reset request.

| Term | Expected | Bound | Source |
| --- | --- | --- | --- |
| Runner's reset request | 0.6 | 3 | Measured 0.567 s; the request's USB timeout bounds it |
| ROM card read and gate | 0.1 | 0.1 | 482-sector first stage |
| boot0: DRAM training, PMIC, TOC1 load | 5.1 | 18.2 | The `0xb1` arming resets a longer boot0; 18.2 s is the slowest measured `0xb1` interval (port 3-1) |
| Stage 2: card open, slot headers, slot A load | 1 | 30 | The loader's bound for the slot load; each read restarts WDT0 |
| Stop to reset | 0.6 | 26.1 | The reset request; else the re-armed `0xb1` (17.0 s on 3-3); the RMR return at 26 s bounds both |
| Warm path and enumeration | 2 | 2 | Every warm-path return |
| **Total** | **9.4** | **79.4** | |

The runner's deadline sums its named terms (reset request 3, gate watchdog 16,
slot load 30, stop wait 26, and enumeration margin 10) for 85 s total.

**Failure modes and recovery.**

| Failure | What the runner sees | Recovery |
| --- | --- | --- |
| GP2 or the marker does not read back before the reset | Refusal before any reset | None needed; GP2 is cleared |
| WDT0 is armed when the runner would reset | Refusal before any reset | None needed |
| The runner's reset request does not reset the board | The same FEL instance at the deadline | The runner disarms WDT0 and clears GP2; the request reset the board in stage 0 |
| The ROM refuses the first stage: no header, or a bad checksum (bit 18 is set) | FEL at once; GP2 still holds the boot-once value | F1; the runner clears GP2 |
| boot0's DRAM initialization fails | FEL at once with the gate's cold record | F11, boot0's branch to ROM `0x20` |
| boot0 or stage 2 hangs before the stop | The `0xb1` reset, GP2 `0x0c0240b1`, LAST below `0x0c030e00` | F4: the `0xb1` arming returns the board within 18.2 s, **unless F5 holds** |
| Stage 2 refuses the card, the slot or its checks | FEL at once; FAULT names the status, LAST below `0x0e` | `finish()`'s RMR return |
| `finish()` parks | A reset with GP2 `0x0c024000`, FAULT bits 15:8 = 11 or 12 | The reset request; if it fails, the re-armed `0xb1` |
| The stop's reset request does not reset the board | GP2 `0x0c0240b1`, LAST `0x0c030e01` | The re-armed `0xb1` |
| That `0xb1` does not expire either (F5) | Return after about 35 s, LAST `0x0c030f00`, FAULT status 8, ESR `0x1b1` | The stop's RMR return, which returned in all 846 runs whose last crumb was `RETURN_ROM` |
| The gate's cold-path arming does not take (F3) | The stop returns as predicted | The stop's own reset; only a hang would need a replug |
| The gate's warm path refuses (F2) | No return | Replug; the stop clears the redirect words before its resets, so only a hang return is exposed |
| Power loss (F9) | No return in this run | The next power-up takes the cold path and stage 2 returns at once (detail `0xb1`) |

F5 is the case in which the gate's `0xb1` arming fails to expire after `boot0`.
Two branches could still strand the board during stage 2.

- **A hang in `boot0` or stage 2 before the stop while F5 holds**, because
  hung code cannot trigger software reset.
- **A hang return into the gate's warm path while a redirect word is nonzero
  (F2)**, though every recorded contact read zero and rule 5 removes known
  writers.

A park while F5 holds no longer strands the board because `finish()` triggers
`WDT_SRST_REG` before parking.

**Prerequisites.** The TOC1 write of `94a0c9ff…` to 32800 completed on
2026-12-08 (`1796757210072268260-fdd2559a`, 49,664 bytes in three pieces,
status 0, returning in 19.6 s) and was confirmed by capture
`1796757255298764932-b8b952fe`, together with owner consent for the hang risk.

**Runner support.** `tools/board.py --boot-once-measure stage2` uses the
software reset, checks the predicted words, and enforces the 85 s deadline.
`tools/boot_chain.py measurable()` checks recovery for earlier stages. The run
used `--boot-once-slot` with the manifest of `1794675338482809309-27c7ed0f` and
runtime ELF `0dffa6a2`, `--lifetime resident`, and `--approved-by coordinator`.

**First result, 2026-12-08 (`1796766276219039595-2eb811dd`).** Before the run,
slot B received the resident-stop `hello-compute` image as generation 2
(payload `321ecfa6…` at 90112, header `e8d30ce1…` at 16384). The board returned
in 8.94 s with `GP2 = 0x0c024000`, the tag, and the marker, with `LAST =
0x0c030a01` and `FAULT = 0x0c040b04`. Stage 2 loaded slot B and passed entry
checks, then `card_stop()` refused, causing `finish()` to park and reset
through `WDT_SRST_REG`. Because the reset came at 8.94 s, it left F5 unmeasured.

**Cause of the refusal.** `card_stop()` and `a733_stage2_card_gate()` checked
the entire Internal DMA Controller (`IDMAC`) control register `DMAC` for zero.
A733 manual §11.3.8.25 defines only bit 31 (`DES_LOAD_CTRL`, write-only), bit 7
(`IDMAC_ENB`), bit 1 (`FIX_BUST_CTRL`), and bit 0 (`IDMAC_RST`), leaving bits
30–8 reserved. The second run measured `DMAC = 0x200` (bit 9 set, reflecting
the 8-beat burst size written to `FTRGL`, as in DesignWare SD hosts). Both stop
checks now require only bits 0 and 7 clear, and `checks/standalone-boot-loader.py`
models reserved bits 10–8 reading `0x200`. The stop build also reports `DMAC`
in `ESR` (`0xffffffff` if unread).

**Second result, 2026-12-08 (`1796767622451232592-ba45f3ca`).** TOC1 `9230a09d`
(fixed stop build, monitor `51dc63b0`) was written in
`1796767492600718999-bfe24fbe` and confirmed by `1796767523946424360-5e18a63e`.
The card boot then matched every prediction, returning in 8.948 s with `GP2 =
0x0c024000`, tag, marker, `LAST = 0x0c030e00`, `FAULT = 0`, and `ESR = 0x200`.

**Stop criteria.** Any contact word differing from stage 0 or a failed
pre-flight blocks launch. After the run, only `GP2 = 0x0c024000`, `LAST =
0x0c030e00`, and `FAULT = 0` pass. `LAST = 0x0c030e01` or `0x0c030f00`
indicates that `WDT_SRST_REG` failed after a card boot, and missing the 85 s
deadline quarantines the instance and pauses port 3-3 for replug.

### Measuring F5 before stage 3

**Status: passed on 2026-12-08 (see result below).** One boot-once run on port
3-3 booted into `a733-stage2-expiry-stop` (`A733_STAGE2_STOP_EXPIRY`), which
loaded slot B, stopped the card, marked step `0x0e00`, and stopped restarting
WDT0 so the gate's `0xb1` arming would expire after 16.97 s and enter FEL. Two
fallbacks bounded the risk.

1. If 26 s elapsed after the last restart with no reset, mark step `0x0e03` and
   reset through `WDT_SRST_REG` with WDT0 disarmed.
2. If that reset also failed, re-arm `0xb1` (step `0x0e01`), wait a second
   26 s, and take the RMR return (step `0x0f00`).

The 26 s wait (16 s nominal plus 10 s margin) covers an internal RC clock down
to 62% of 32.768 kHz (measured at 6% slow on port 3-3 and 12% slow on port 3-1)
while counting on the 24 MHz crystal counter.

Two first-contact words separate the outcomes. Hardware expiry leaves `LAST =
0x0c030e00` and `GP2 = 0x0c0240b1` (mode `0xb1` at gate entry), whereas the
software-reset fallback leaves `LAST = 0x0c030e03` and `GP2 = 0x0c024000`
(WDT0 disarmed before reset).

**Writes and runner.** TOC1 `3519e6b4` (monitor `ba4257ff`, 32,512 bytes)
replaced `9230a09d` at sectors 32800..32895 while keeping slot B generation 2.
`--boot-once-measure stage2-expiry` started with `WDT_SRST_REG` and verified
`GP2 = 0x0c0240b1`, the stage-2 tag, `LAST = 0x0c030e00`, and `FAULT = 0`.

**Time budget**, in seconds from the reset request.

| Term | Expected | Deadline term |
| --- | --- | --- |
| Reset request and reset | 0.6 | 3 |
| ROM, gate cold path, boot0 | 5.2 | 16 |
| Stage 2 to step `0x0e00` | 1.5 | 30 |
| From the last restart to the expiry | 16.97 | 26 (the build's wait) |
| The fallback's second wait, if the software reset fails | none | 26 |
| Warm path and FEL enumeration | 1 | 10 |
| Total | about 25 | 111 |

**Result, 2026-12-08 (`1796771435750716143-dc72d2c9`).** TOC1 `3519e6b4` was
written in `1796771369469631838-704d78f7` and confirmed by
`1796771403803216938-6ee10091`. The boot met every prediction (`GP2 =
0x0c0240b1`, marker, tag, `LAST = 0x0c030e00`, `FAULT = 0`, `ESR = 0x200`) and
returned 25.323 s after the reset request (predicted 25.3 s). The gate's `0xb1`
arming expired cleanly without invoking the fallback, proving F5 does not occur
in an epoch started by `WDT_SRST_REG` on port 3-3.

### Stage 3: one boot-once card boot into the OS

**Status: passed on 2026-12-08 after two fixes (see results below).** One
boot-once run on port 3-3 booted the card into the resident completion
diagnostic (`hello-compute`, built to stop on finish) so the OS ran, stopped
renewing WDT0, and let the gate's `0xb1` arming return the board to FEL.

**Writes before the run** (admitted with storage-write image `26da5ff8`).

1. TOC1 at 32800..32895 with the OS-entering stage 2 (monitor `f6132175`,
   32,464 bytes, TOC1 `6e0fbb97`).
2. Slot A payload at 40960..49170 (8,211 sectors, `591e8970`) holding runtime
   `b6e08434` at `0x41000000` and cold session `038dcfaf` at `0x41f00000`,
   generation 3.
3. Slot A header at 8192 (`dd8e5178`), written last, leaving slot B generation
   2 intact as fallback.

**Prediction.** `GP2 = 0x0c0240b1`, keyed marker, session tag, `LAST =
0x01115000` (EL3 stop, stop-on-finish), `FAULT = 0`, and return about 30 s
after the reset request.

**Time budget**, in seconds from the reset request.

| Term | Expected | Deadline term |
| --- | --- | --- |
| Reset request and reset | 0.6 | 3 (request bound) |
| ROM, gate cold path, boot0 with DRAM training | 5.2 | 16 (the gate's arming) |
| Stage 2: card open, slot load, card stop, entry | 1.5 | 30 (slot-load bound) |
| OS startup, service reports, application, supervising pass | 5.0 | 60 (the session's declared lifetime) |
| From the last restart to the `0xb1` expiry | 16.97 (port 3-3); 18.17 is the slowest measured | 16 |
| Warm path and FEL enumeration | 1 | 10 (margin, which also covers the RC clock's excess over 16 s) |
| Total | about 30 | 135 |

Unlike stage 2, a passing stage 3 run relied on WDT0 `0xb1` expiry (already
measured by the F5 run above) with no RMR fallback in the OS.

**First result, 2026-12-08 (`1796772109231632304-78184094`).** After confirmed
writes (`c850c0f3`, `629c68a2`, `b3806199`), stage 2 entered the OS from slot A
and WDT0 `0xb1` returned the board at 25.331 s (`GP2 = 0x0c0240b1`), with
`LAST = 0x01115fff` (status 5, detail `0xfff`, admission closed before renewal)
and `FAULT = 0xfa1c0000` (thermal liveness loss after an application failure).
The cause, reproduced in `checks/qemu-os-boot.py`
(`~/.cache/sunstoneos/build/card-boot-4-1208/qemu-input-stage3/`), was that the
25-byte input at `0x44000000` (`369b1ccb`) had not been included as a slot
asset, causing `apps/os/application.c` to fail digest verification with `0x753`.

| Run | Application | Failures | LAST | FAULT |
|---|---|---|---|---|
| input placed | finished, Adler-32 `55091c7d` | none | none | none |
| input absent | failed | `0x753` on core 1, then the supervisor's `board_fail` on core 0 | `0x01115fff` | `0xfa1c0000` |

To preserve application failure codes across reset, images from 2026-12-08 to
2026-12-16 encoded the application core and site in level `0xc` `FAULT`
(`0xfa1c4753`), and later images keep the application's record untouched
(`checks/crumb-fail-record.py`).

**Rerun result, 2026-12-08 (`1796773759089937026-957dc553`).** Adding the input
asset in slot B generation 4 (`77ce7a9c`, runtime `dd29f0a5`, writes
`12b65937`, `d55679fd`) returned at 25.337 s with `FAULT = 0xfa0b0400` (core 0
EL1 failure at `apps/os/thermal.c` line 351, driver fault site `0x100d3` in
`drivers/thermal/a733_thermal.c`). The cause was that `boot0` (`829ea8e3` at
`0x492fe`) leaves `APB1` (`CCU + 0x518`) at `SYS24M / 1`, whereas the FEL
session expected `0x03000005` (`PERI0 / 6`, 100 MHz). The fix updated the
thermal owner (`a733_thermal_clock_fields`) to read and adopt any valid boot
`APB1`, `GPADC24M`, and oscillator state under its clock lease, with per-line
fault sites and `resident-boot0-apb1` coverage in `checks/qemu-os-boot.py`.

**Result with the fix, 2026-12-08 (`1796778626624819975-bec3976e`).** After
verifying the fix on FEL (`1796774464669189673-3e1d992e`, port 3-1, returning
Adler-32 in 21.76 s), slot A generation 5 (`b57df615`, writes `03338b10`,
`3caadbe9`) booted into the OS, initialized thermal from `boot0`'s `APB1`,
finished `hello-compute`, stopped renewal with `LAST = 0x01115000` and
`FAULT = 0`, and returned via WDT0 `0xb1` at 25.316 s (`GP2 = 0x0c0240b1`),
qualifying stage 3.

### Stage 4: autonomous power-on

Stage 4 proved that a physical power cycle with no host command boots the card,
runs the slot image to completion, returns to FEL, and retains the result word
for the next host contact. Because software cannot clear `IC_CHARA_REG`
(`1794507398722683063-15ee0c89`), only a `VDD_RTC` power loss selects the cold
path without a boot-once value.

**Earlier finite application on 3-3.** Unplug USB power, wait 10 s for `VDD_RTC` to
drain, reconnect power, and wait one minute without touching the card. If the
next contact reads `IC_CHARA = 0x16aa` with no warm record, `VDD_RTC` did not
drain and the power-off interval must be longer.

**Code changes (implemented on 2026-12-08 and host-checked).**

1. **Autonomous-boot flag.** Bit 0 of slot header `flags`
   ([boot-slots.md](../boot-slots.md)), now set on every planned slot by
   `tools/boot-slots.py` (`checks/standalone-boot-slots.py`) since the runner
   can reclaim serving OS images over USB0.
2. **Stage 2 honours the flag.** `a733-stage2` enters the OS on a consumed cold
   gate record when either `ONCE` or header bit 0 is set, and returns via RMR
   (detail `0xb1`) otherwise. Any other nonzero flag bit fails header
   verification so the other slot is tried (`checks/stage2-entry.py` and
   `checks/standalone-boot-loader.py`).
3. **TOC1 update.** Installing the updated stage 2 requires a capture, drafted
   TOC1 write, and coordinator approval. Stopping builds admit bit 0 in headers
   while never entering the OS.

**Results on 2026-12-09.**

- **Steps 1 and 2 (both boards).** Port 3-3 installed TOC1 `c08f3891…` (stage 2
  `461e1640…` from `164d29eda` via `tools/toc_package.py`) and flagged slot A
  generation 7 (header `0d560264…`, payload `c4528727…`, confirmed by
  `1796805009531043393-c2005d79`). Its boot-once run
  (`1796805064071067327-6df8e85f`) passed in 25.325 s with `GP2 = 0x0c0240b1`,
  `LAST = 0x01115000`, `FAULT = 0`, `FAR = 0x7d1c0955` (Adler-32), `ESR = 16`,
  and `ELR = 0x52534c54` (`RSLT`). The [former port 3-1 card](#port-3-1s-card)
  passed the same check with flagged slot B generation 2. Earlier result-word
  retention checks also passed on FEL (`1796779122408269440-0c09e2bb`) and
  boot-once slot B generation 6 (`1796796651445943844-e92c094d`, 25.335 s).
- **Steps 3 and 4 (passed on port 3-3).** After the owner replugged port 3-3,
  the next unrelated first contact (`1796806319758883979-5cd2eb7e`) read
  `GP2 = 0x0c0240b1`, marker `0x16aa16aa`, `LAST = 0x01115000` with a new
  session tag, `FAULT = 0`, `FAR = 0x7d1c0955`, `ESR = 16`, and `ELR =
  0x52534c54` before issuing any write. Because no boot-once had been requested
  and only slot A generation 7 carried the autonomous flag, this confirmed
  autonomous power-on boot through the cold path (`card-boot-stage4-power-up-3-3`
  in `docs/evidence/card-fel-recovery.jsonl`). Wall-clock duration after
  power-up was not measured.

**Resident OS on 3-1, 2026-12-27.** After the owner cycled USB power,
the [runner](../board-runner.md#observe-a-running-card-image) read
the timeline, application sample and volume capacity before requesting
`reboot usb`. [Run `1798409097382379997-8d0ba81f`](../evidence/storage.jsonl)
identified slot A generation 3 without a host launch. The gate recorded the
requested return (`GP2 = 0x0c024800`, marker `0x16aa16aa`).
`LAST = 0x01116003` and `FAULT = 0` confirmed a clean stop. The reset
history showed no boot loop. This first stage used stock `boot0` without
the optional DRAM timing hook.

## Open work

1. On a card with the optional DRAM restore hook, capture the admission
   decision after a loss of `VDD_RTC`.
2. Keep a known-good matching slot on the card while qualifying slot fallback
   after a clean digest failure and operator rollback after an OS start
   failure. Stage 2 still requires the boot-once request or the selected slot's
   autonomous flag.
3. Measure ROM redirect-word retention across a WDT0 reset on port 3-1 before
   narrowing the gate's refusal to the single word ROM `0x20` reads
   (`0x070501d4`), which requires an approved first-stage write.
