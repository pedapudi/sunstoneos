# Autonomous card boot that always returns the board to FEL

**Status: autonomous card boot is board-qualified on port 3-3 (stage 4
passed on 2026-12-09).** Stages 0 to 3 ran on port 3-3 on 2026-12-08. Port
3-1 holds the same layout and passed stage 4's boot-once run; its power
cycle has not been run. It
builds on the first-stage gate that the port 3-3 card has held since
2026-11-12 ([card-fel-recovery.md](card-fel-recovery.md)), the WDT0 chain
analysis in [card-boot-chain.md](card-boot-chain.md), the slot layout in
[boot-slots.md](../boot-slots.md).

The qualified runs used slots that carried a session beside the image. Since
2026-12-13 a slot holds only the image, the slot header names the image's
build ID, and stage 2 writes version 3 of the OS contract with
`boot_source` 1 ([boot-slots.md](../boot-slots.md#the-entry-path-writes-the-os-contract)).
The image reads its configuration and firmware as files from the card's FAT32
partition. Stage 2's watchdog behaviour, described by rule 2 below, is
unchanged. This stage 2 passes its host checks and has not run on a board
([open work](#open-work)).

The goal is a board that powers on and runs a SunstoneOS image from its
microSD card with no host. The test runner (`tools/board.py`) needs the
opposite: every board it serves must reach FEL, the boot ROM's USB loader,
whenever it resets the board. Nobody can remove a card or replug a board, so
a card boot that never gives control back would lock the runner out of that
board. This design shows that a bootable card does receive control at every
reset, and specifies how the card boot always hands control back.

Terms used throughout:

- **First stage.** The image that the ROM loads from the card into SRAM at
  `0x47000`: the pinned boot0 (SHA-256 `829ea8e3…`), optionally composed with
  the card DRAM restore variant (`tools/card-fel-image.py --restore-variant`),
  with its initial branch, length and checksum changed, followed by the gate.
- **Gate.** 928 bytes of AArch32 code at `0x83000`, at the end of the first
  stage, that runs before boot0 and chooses between FEL and a card boot
  ([source](../../boot/a733/card-fel-gate.S)).
- **Marker.** RTC register IC_CHARA at `0x070901f0`. It reads zero only after
  the RTC supply (VDD_RTC) has been lost, and any keyed write sets its low
  half to `0x16aa`; software cannot clear it.
- **Power epoch.** The interval between two losses of VDD_RTC.
- **Boot-once value.** `0xb0070c02` in RTC general-purpose register 2 (GP2,
  `0x07090108`), which the runner writes to request one card boot.
- **Arming.** A write of an enabled mode to WDT0's mode register
  `0x02050014`. A **restart** is a write of the key `0x14af` to
  `0x0205000c`, which restarts the interval without changing the mode.

## A bootable card receives control at every system reset

The runner reaches FEL through a system reset, and the ROM loads a valid card
first stage before it considers FEL. Each step below cites its source; ROM
addresses are in the board's captured ROM (SHA-256 `a8e31821…`,
`~/.cache/sunstoneos/evidence/rom-copy-20261016-084055/physical-rom.bin`).

1. **The runner enters FEL by a WDT0 reset.** `reset()` in `tools/board.py`
   arms WDT0 in mode `0x41` (4 s nominal, 4.5 s at the RC rate) and waits up
   to 14 s for a new FEL instance. `sanity()` then checks the ROM's
   forced-FEL words at `0x20`, and `mark_power_epoch()` records the reset
   words. Until 2026-12-13 an image that ended normally made an AArch32
   warm reset through RMR (`a733_cpu_reset_aarch32`) after writing `0x20` to
   `0x08001004`. That reset also started at the ROM reset vector `0x44` and
   reached the card: on port 3-3 every normal return left the gate's warm
   record in GP2 (for example `0x0c024000` after the stage 0 capture,
   `1796751333886765364-7fb32cab`). An OS image now ends with its stop's
   system reset (`reboot usb`: GP2 = `0x5aa5a55a`, which the gate turns into
   FEL; [the ending](failure-return.md)). A watchdog reset of a hung image, the
   runner's reset between runs and a power-up start at the same vector.
2. **Two software redirects are checked first.** At `0x164`–`0x178` the ROM
   loads the program counter from `0x070501c4` when `0x070501c0` holds
   `0xfa50392f`; at `0x1e4`–`0x1fc` it tests the low half of `0x070501d4`
   for `0xefe8`. Every first contact that records these words (244 on
   port 3-1 and 21 on port 3-3 by 2026-12-08) read them as zero.
3. **The FEL input selects FEL only when held low.** The ROM samples bit 8 of
   `0x03000024` four times and enters FEL on four low samples (`0x10134`;
   A733 User Manual V1.00 §3.1.4.1). The boards read `0x00000101`, so the
   input is high and the ROM continues to the boot media. No register write
   changes this input.
4. **The microSD card is tried first.** SMHC0 heads every row of both
   boot-media tables (manual Tables 3-2 and 3-4).
5. **The SD loader tries three card locations.** The routine at `0xacf4`
   selects sector 16 (`0xad38`), sector 256 (`0xad5c`) or sector 2064
   (`0xad80`), and its caller tries them in that order (`0xb078`, `0xb094`,
   `0xb0b0`). For each candidate it reads one sector into `0x47000`, retrying
   once after a controller re-initialization; requires the magic `eGON.BT0`
   (`0x3228`); requires a length that is a multiple of 512 and within the
   ROM's bound (`0x27e8`); reads the whole image; and checks the additive
   checksum (`0x3244`). The first candidate that passes is entered in
   AArch32 (manual Figure 3-2). Only when all three fail does the ROM move to
   the next medium and, with none present, to FEL.
6. **The checksum does not always protect the body.** The checksum routine
   verifies an image longer than 128 KiB only when bit 18 of the
   eFuse-derived word that the ROM caches at `0x000f3504` is set (`0x3250`,
   `0x2a7c`); the ROM fills that word from SID offset `0x10`
   (`0x03006210`, read at `0x2aa0`). The stock boot0 (`0x3c000` bytes) and
   the first stage (`0x3c400` bytes) are both longer. Until the bit is read,
   a first stage with a valid header and a damaged body may run, and it
   would run at every reset, because the header stays valid. The runner
   reads both words at first contact once its change lands (stage 0).
   Whether boot0's own checksum covers the TOC1 payload is unchecked.
7. **The ROM honours no RTC FEL request.** The vendor request `0x5aa5a55a`
   in GP2 is tested by boot0 (`829ea8e3@0x4a990`) and by the gate. The ROM
   never reads GP2, so the request works only when card code honours it.

**Conclusion.** With a valid header at sector 16, 256 or 2064, card code runs
before FEL at every reset the runner uses. The board reaches FEL only when
that code branches to ROM `0x20`, or when a reset it causes or leaves to a
watchdog brings the board back to code that does. Two card boots on port
3-3 did neither (2026-11-13, `1794619098327285673-8466a823`, and
2026-11-14, `1794675338482809309-27c7ed0f`); each needed a user replug.

## The installed gate returns every warm reset to FEL

The gate reads GP2 and the marker and decides before boot0 runs:

| State at gate entry | Decision |
| --- | --- |
| GP2 holds the vendor request `0x5aa5a55a` | Clear it, disarm WDT0, branch to ROM `0x20` (FEL) |
| GP2 holds the boot-once value | Cold path once: record, disarm WDT0, arm `0xb1`, enter boot0 |
| GP2 holds the one-shot DRAM retrain value `0x7e7a0c02` (`A733_CARD_FEL_RETRAIN`) | Cold path once (no ONCE flag): plain cold record replaces GP2, disarm WDT0, arm `0xb1`, enter boot0 (`card_preflight` consumes the RTC `FAULT` retrain bit and runs full training) |
| GP2 holds the running value `0x5e7e0c02`, and the two earlier such resets were not both within 10 minutes | Cold path: record this reset's time in TAG, record (a plain cold record whose mode bits show the expiry), disarm WDT0, arm `0xb1`, enter boot0 |
| GP2 holds the running value, and the older of the two earlier such resets was less than 10 minutes ago | Warm path ([boot-loop bound](#the-boot-loop-bound)): mark TAG held, store a warm record, branch to ROM `0x20` |
| Marker low half zero (VDD_RTC was lost) | Cold path: set the marker, disarm WDT0, arm `0xb1`, enter boot0 |
| Marker set, no request or boot-once value | Warm path: store a warm record in GP2, disarm WDT0, branch to ROM `0x20` |

The marker is set by the gate's cold path or by the runner at its first
contact, so without a boot-once or running value the card boots at most once
per power epoch. The runner also clears a leftover boot-once or running value
at first contact. The running value is the OS's claim that it was serving
when the reset came ([rule 3](#the-escape-one-arming-per-card-boot)); every
other warm reset, including a hang before the OS served, still enters FEL.

The board queue's run records for port 3-3 from 2026-11-12 to the start
of 2026-12-08 hold 60 first contacts and 58 returns that passed through the
warm path, and none failed to return. Most returns are the RMR warm resets of
step 1; the rest are WDT0 expiries. Twenty of those returns followed images that
had written the card (`storage_boot_area` or `storage_scratch`), so the ROM's
card read works after SunstoneOS's SD driver has used the card.

Every card boot that went past the gate is listed below:

| Card boot | Epoch started by | Last WDT0 mode write before the stop (inferred) | Returned |
| --- | --- | --- | --- |
| Boot-once, 2026-11-13 | WDT0 expiry | Stage 2's `0x41` over the gate's counting `0xb1`, after boot0 | No |
| Power-up, 2026-11-13 (`1794643114289036712-ab8b9952`) | Power-up | The gate's `0xb1` from mode 0, before boot0 | Yes |
| Boot-once, 2026-11-14 | WDT0 expiry | Stage 2's `0x41` after its own disarm, after boot0 | No |
| Power-up, 2026-12-08 (`1796717516668170210-162af04e`) | Power-up | The gate's `0xb1` from mode 0, before boot0 | Yes |

In the 2026-12-08 power-up, stage 2 recorded a failed slot load (status 4,
step `0x0a`) and parked; the gate's arming reset the board into the warm path.
The cause of that load failure is unexplained. Neither failed boot left a
word that the runner read afterwards, so the mode write in the third column
of the failed rows is inferred from the code that was installed, not
observed. If stage 2 ran as written, it made the arming that was live when
the reset was due; a hang in the ROM or boot0 before stage 2 would leave the
gate's arming live instead.

## The boot-loop bound

A serving OS that hangs keeps the running value in GP2, so every WDT0 reset
boots the card again, and the OS joins the host's USB again each time. On
2026-12-13 an image on port 3-1 did that every 103 s, and loops like it
wedged the host's port twice (`device descriptor read/64, error -110` until
the controller was rebound). A timeout cannot bound this, because an OS
is meant to run until it is told to stop. The gate bounds
the rate instead.

When a reset finds the running value, the gate reads the RTC calendar
(`DAY` 0x10, `HMS` 0x14, which run from power-up and survive resets).
It compares the time with the times of the previous two such resets, which it
keeps in the crumb TAG word `0x07090100`. If the older of the two is less than
10 minutes old, this is the third boot in the window: the gate marks TAG held
and takes the warm path to FEL. The production policy word disarms WDT0, so the
board stays in FEL until the host acts. Otherwise it records this reset's time
in place of the older one and takes the cold path.

- Three boots in ten minutes: each card boot costs the host 2 to 3 connects
  (the OS's USB0, then FEL or the next boot), and the host's loop guard
  ([`tools/usb_guard.py`](../../tools/usb_guard.py)) pauses a port after more
  than 2 connects in 10 minutes that no recorded event explains. A board that
  hangs once an hour recovers by itself; a loop stops after its third boot.
- Only hangs of a serving OS count. `reboot` writes the boot-once value,
  `reboot usb` the FEL request, and a power-up finds the marker zero; none of
  them reaches the count.
- TAG is the one RTC general-purpose word that nothing writes during an OS's
  life after its EL3 start. Stage 2 replaces it with its own tag while it runs
  and puts the times back, read back, just before it enters the OS; it returns
  to FEL (status 7, detail 6) if they do not read back. The OS's EL3 start keeps
  a TAG with the times.
- Layout ([`include/a733_card_fel_gate.h`](../../include/a733_card_fel_gate.h),
  `A733_CARD_LOOP_*`): magic `0xb0` in bits 31:24 (bit 24 set once held), the
  older time in 23:12, the newer in 11:0. Each time is the calendar in 4 s
  units modulo 4096, never 0, so the window wraps after 4.55 h. An hourly hang
  is therefore never miscounted. A calendar read that straddles midnight comes
  out a day late, and that reset counts as outside the window.
  `tools/a733-crumbs.py` decodes it as `card_loop`. Because the OS's TAG
  then holds no epoch tag, the runner's boot-once (which does not know the
  epoch) takes the words as the boot's when LAST holds one of the OS's own
  stages. It reads TAG before its reset, and a boot during which the gate
  recorded a new time does not pass: the board reset and booted the card again.
- If the calendar did not run, every interval would read as zero, and the third
  hang reset of a power epoch would enter FEL. That still protects the host.
- The window is ten minutes of RTC time. On the internal RC an RTC second is
  about 1.19 s; in the board proof below the calendar ran at 0.73 of real time,
  so the window was about 13.7 minutes. The RTC service selects the 32.768 kHz
  crystal at OS start when it is healthy (`apps/os/rtc.c`;
  [RTC design](rtc-rc-alarm.md), -72 ppm), and the RTC domain keeps that
  selection across watchdog resets. From the first boot of a power epoch, the
  window is therefore real time. The window is not scaled for the RC.

[`checks/card-fel-recovery.py`](../../checks/card-fel-recovery.py) runs the gate
under Unicorn through loops 103, 250 and 310 s apart, midnight and the wrap,
foreign TAG values, and the entries that must not count. A test build with
`-DSUNSTONE_TEST_HANG_AFTER_RUNNING_S=N` hangs its supervisor N seconds after it
writes the running value; it is the board proof's deliberately hanging image.

On 3-1 (run `1797235068947722947-f69ebead`), a boot-once of a slot with that
image (N = 5) took three OS boots 33 s apart, with one USB0 connection each,
and then FEL at 99 s. Nothing followed. TAG read `0xb172972f` (held, with the
first two times), and GP2 `0x0c0240b1` recorded a warm entry from WDT0. That run
predates the selection at OS start.

## Rejected escapes

- **The runner writes the card's boot header only for a run and erases it
  afterwards.** A run that strands leaves the header in place, because only a
  FEL session can erase it, and the next power-up boots the card again. Each
  run would also cost two boot-area writes, and the autonomous target needs a
  header that stays on the card.
- **The card boots only while an RTC or PMIC flag is set.** Both lose their
  contents with VDD_RTC: on 2026-12-08 port 3-1's first contact read the
  marker as zero after a power loss. A flag of this kind cannot enable a
  power-on boot without a host. The runner keeps the boot-once value as its
  one-boot request, which is this mechanism scoped to one reset.
- **The runner sets the ROM redirect at every contact** (`0x070501c0` =
  `0xfa50392f`, `0x070501c4` = `0x20`), so that the ROM enters FEL before
  reading the card. Retention of these words across a WDT0 reset is
  unmeasured. If the flag survived and the entry did not, the ROM would
  branch to address 0 and back to the reset vector; if the entry survived and
  the flag did not, the gate would refuse and park (failure mode F2 below).
- **A second, independent watchdog.** The manual places S_TWD at
  `0x07022000` but documents no registers for it.

## The escape: one arming per card boot

The card boot keeps the gate's decision and adds one rule for everything that
runs after it:

1. **The gate decides before boot0**, as tabled above. Its first stage is
   already installed on port 3-3 and needs no change.
2. **The gate's cold-path arming is the only WDT0 arming in a card boot.**
   The gate writes mode 0, then `0xb1` (16 s nominal; 18.14 to 18.17 s
   measured at the RC rate on port 3-1 and 16.97 s on port 3-3). It does
   not read the arming back (`card-fel-gate.S`, the cold path's last WDT0
   writes), so an arming that did not take leaves boot0 and everything
   after it unguarded (failure mode F3). boot0 never accesses WDT0 (no
   literal of `0x0205xxxx`;
   [boot0 analysis](../vendor-firmware/boot-rom-and-boot0.md#boot0-takes-the-same-path-after-a-watchdog-reset-as-after-a-power-up)).
   Stage 2 and the OS write only the restart key; neither writes the mode,
   configuration or output register, and neither disarms outside the OS
   stop's own reset. Every stage ends either with that stop's system reset
   (`apps/os/boot.patch` `resident_reset`) or by ceasing restarts, after
   which the arming expires within 18.2 s and the reset enters the gate's
   warm path.
3. **Every slot boots on a power-up; a serving OS that hangs boots again;
   the host reclaims a serving OS over USB0.** A host power loss cold-boots
   the card without warning, as on 2026-12-08, and nobody can replug the
   bench. The bench stays reachable because the OS serves USB0 on every boot
   and the runner can end it: it sends `reboot usb` (the OS stops, EL3 writes
   the vendor request and the gate enters FEL), at the start of a run that
   finds the OS device instead of FEL and at the end of a boot-once run's
   wait (`--run-seconds`)
   ([board runner](../board-runner.md), reclaiming a serving OS). So
   `tools/boot-slots.py` sets the slot header's autonomous-boot flag on
   every slot, and stage 2 enters the slot's image on any cold record
   (`loader.c` still also requires ONCE or the flag; the check goes at its
   next rewrite).

   Hang recovery uses one fact the OS can state and the gate can read: the
   OS was serving when the reset came. The OS writes the running value
   `A733_CARD_FEL_RUNNING` (`0x5e7e0c02`) to GP2 at the first renewal after
   every service it started has reported, and the watchdog renews only while
   GP2 holds the word it last wrote (`apps/os/watchdog.c`,
   `os_watchdog_policy`). A WDT0 expiry that finds the running value takes
   the gate's cold path: the card boots again with a cold record in GP2,
   which replaces the running value. The next boot must serve again to earn
   it, so a hang before serving (a bad slot, a service that never reports)
   ends in the warm path and FEL after one retry, and the board never loops
   on a boot that cannot serve. No count is needed: the proof is spent by
   the reset that uses it. The stop clears the running value for every
   target except `reboot` (the `reboot usb`, thermal and halt stops end
   serving, so a hang in them goes to FEL); EL3's software-reset fallback
   keeps the running value only for a `reboot`. A bench boot never writes
   the value, so its hangs keep the warm path to FEL with the breadcrumbs
   intact for the runner.
4. **Card writes put the header sector last and re-zero it on a failed
   read-back.** See
   [Writing and removing the first stage](#writing-and-removing-the-first-stage).
5. **The runner guards the gate's preconditions.** It already sets the marker
   and clears a boot-once value at every first contact, and refuses a
   boot-once run while `tools/boot_chain.py` names an unproven stage. It must
   also refuse, on a port whose card holds the gate, any image whose launcher
   writes the ROM redirect words: the SMP, storage, device and observer
   launchers of that time wrote `0x070501c0` and GP2 before
   arming WDT0.

Under rule 2 a card boot has one arming from mode 0, made before boot0's
board setup and DRAM training, then restarts by stage 2, then either the RMR
return or expiry. The elements of that history have these board records:

| Element | Record |
| --- | --- |
| The gate's `0xb1` arming, made from FEL, expires in an epoch started by a WDT0 expiry | Port 3-1, `1794675168534838087-526c0fd2`, 18.158 s; port 3-3, `1796751412657024876-0fac5078`, 16.973 s |
| The gate's arming, made before a full boot0 run, expires after stage 2 has restarted it, in an epoch started by a power-up | Both power-up card boots in the table above |
| boot0 leaves the WDT0 clock on the RC oscillator | The 2026-12-08 port 3-3 contact read `LOSC_CTRL` `0x401c`, bit 0 clear, after boot0 had run; boot0's only clock-source store switches only when bit 0 reads set |

The combination without a record is the gate's arming, made before a full
boot0 run, expiring in an epoch that a WDT0 expiry started: the boot-once
path (failure mode F5). The 2026-11-14 boot-once failure may have been this
case, since it left no word to tell. Stage 2 of the qualification measures
it with a stage 2 that falls back to the RMR return if the arming does not
expire.

Rule 2 removes the mode write by stage 2 after boot0, which the installed
code would have made in both failures. It costs hang recovery time: a hung
card image resets after at most 18.2 s instead of 4.5 s. A shorter interval
would need an arming after boot0, the inferred cause of both failures.

### What each stage does under the rules

- **Stage 2 for the OS** (`a733-stage2`) has no arming of its own. Under
  rule 3 it enters the OS only when the gate record carries ONCE or the
  slot header carries the autonomous-boot flag, and otherwise makes the RMR
  return (detail `0xb1`). It reads the gate's state again (mode `0xb1`,
  configuration 1, output 2, no redirect word, GP2 clear), writes the restart
  key once, marks step `0x0e` and writes a contract that names mode `0xb1`,
  configuration 1 and output 2, with `armed_at` at that restart and
  `expires_at` 16 s later. `checks/stage2-entry.py` runs these paths on the
  linked code and requires the restart to be its only WDT0 write. Before the
  restart it closes the console UART0 that boot0 opened (reset asserted, then
  gate closed, bit 16 and bit 0 of `0x02002e00`), after at most 10 ms for its
  transmitter to empty, so the OS starts with UART0 as a FEL entry leaves
  it. The Bluetooth controller's UART1 needs the shared APB_UART parent above
  24 MHz for 3,125,000 baud, and the OS will not move that parent under an
  open UART0: card boot `1797207788747197845-abb568fa` failed the controller
  with detail 16 (`parent_setup` in `apps/os/bluetooth.c`, UART0 open).
  Stage 2 itself never writes UART0.
- **The stopping stage 2** (`a733-stage2-armed-stop`, built with
  `A733_STAGE2_STOP_ARMED`) never enters the OS. In a boot-once boot it
  writes step `0x0e` and resets the system through the watchdog's software
  reset register. If that reset does not happen, it writes the gate's `0xb1`
  arming again and waits 26 seconds after its last restart, the nominal 16 s
  interval plus the runner's 10 s margin. If no reset has come by then, it
  writes step `0x0f` and makes the RMR return (status 8, detail `0x1b1`). Any
  other cold boot makes the RMR return at once (detail `0xb1`). The expiry
  build (`a733-stage2-expiry-stop`) stops restarting instead and waits for
  the gate's expiry first.
- **The OS** admits the contract with mode `0x41` and a 4 s expiry (the
  bench runner's arming) or mode `0xb1` and a 16 s expiry, and renews either
  mode with the restart key alone. Its stop ends renewal and writes no WDT0
  register.
- **The raw-extent writer** (mode 10 of `apps/storage-write-test`) follows
  the write order in
  [Writing and removing the first stage](#writing-and-removing-the-first-stage)
  for every extent longer than one sector that does not start at sector 0;
  `checks/storage-write-guard.py` covers the order, a body that reads back
  wrong and a header that reads back wrong.
- **The runner** (`tools/board.py`) reads the ROM's cached word
  `0x000f3504` and SID word `0x03006210` at every first contact. It starts
  every full boot-once run with the software reset and expects the gate's
  warm record of the `0xb1` expiry (GP2 `0x0c0240b1`).
  `tools/boot_chain.py` gives the OS row the gate's arming, which the
  2026-11-13 power-up record covers.

Still open: the runner's refusal of redirect-writing images on a gated port
(rule 5).

### Failure modes

| | Condition | Result | Basis |
| --- | --- | --- | --- |
| F1 | No valid header at sectors 16, 256 or 2064 | ROM enters FEL | ROM steps 4 and 5 |
| F2 | A ROM redirect word is nonzero at a warm gate entry | The gate records `0x82` and parks with WDT0 as found; the board stays off USB until a power loss | Gate source, `refuse`; every recorded contact read zero; rule 5 removes the known writers; the stopping stage 2 clears the words before its own resets |
| F3 | The gate's cold-path arming does not take | boot0, stage 2 and the OS run unguarded; a hang needs a replug, and the RMR return still reaches FEL | The cold path writes the arming with no read-back; the code `0x86` read-back exists only on the warm and request paths |
| F4 | A hang in boot0, stage 2 or the OS | The arming expires within 18.2 s; the warm path enters FEL, except after the OS served: then the gate's cold path boots the card again (rule 3) | Rule 2; elements in the table above; `checks/card-fel-recovery.py` running-value cases |
| F5 | The gate's arming does not expire after boot0 | The stopping stage 2 resets the system itself and falls back to the RMR return after 26 s; a hang in boot0 or stage 2 in this case needs a replug | Measured not to happen on port 3-3 in an epoch started by a software reset (`1796771435750716143-dc72d2c9`) and in one started by a power-up; the two card boots that started from a WDT0 expiry and did not return remain unexplained |
| F6 | A healthy image restarts WDT0 indefinitely | The runner reclaims it with `reboot usb` over USB0. An image that does not serve USB0 would hold the board until power is removed, and every power-up would repeat the boot | Rule 3; the OS serves USB0 on every boot |
| F7 | A first-stage write is interrupted | The header is absent (FEL) or the complete new image is present | Header-last order |
| F8 | A header reads back wrong after its write | The writer writes the header sector as zeros again in the same write; if that also fails, the ROM's checksum refuses a damaged body and enters FEL | Step 6; bit 18 of `0x000f3504` and `0x03006210` read set on port 3-3 (stage 0) |
| F9 | Power is lost during a card boot | The next power-up repeats the cold path; the boot path writes nothing to the card | Stage 2 and the OS card path issue no card write |
| F10 | The ROM hangs, or a power-up hangs before the gate arms WDT0 | A replug | Nothing is armed yet |
| F11 | boot0's DRAM initialization fails | boot0 branches to ROM `0x20` (FEL); no replug | boot0's failure path |

A hang of an OS that was serving boots the card again (rule 3); any other
hang ends in FEL, where the board waits for a power cycle or a host.

## What is written where

Sectors are 512-byte card sectors. The port 3-3 card (CID
`2750485344333247120000029d014c47`) holds this layout; the stage 0 capture
of 2026-12-08 (`1796751333886765364-7fb32cab`) confirmed every row it read.

| Sectors | Contents | Constraint |
| --- | --- | --- |
| 0 | MBR, one FAT32 partition at sector 139,264 | Unchanged by the boot path |
| 16..497 | First stage, 246,784 bytes, SHA-256 `15bffc5a…` (gate `9a0c4b9d…`) | The ROM's first candidate |
| 256 | Inside the first stage | boot0 body bytes; the pinned boot0 holds the magic only in its own header; the ROM's second candidate |
| 2048 | A FAT32 boot sector left from the card's earlier partition | Not a ROM candidate |
| 2064 | Zero | Must hold no `eGON.BT0` header; the ROM's third candidate |
| 8192 | Slot A header | [boot-slots.md](../boot-slots.md) |
| 16384 | Slot B header | Zero today |
| 24496..24499 | boot0 parameter region | Must stay invalid; boot0 trains from it when valid |
| 24576 | boot0's second TOC1 location | Must hold no TOC1 |
| 32800.. | TOC1 package with the stage-2 monitor, at most 8,160 sectors | The earlier stopping build (96 sectors, arms `0x41`) until stage 1 |
| 40960.. | Slot payloads | Allocation record |
| 139264.. | FAT32 partition, 60,928,000 sectors: the image's files ([boot-slots.md](../boot-slots.md#the-cards-files)) and the scratch area of the storage tests | `scratch-cards.json` |

The first stage's eGON.BT0 header, at the start of sector 16:

| Offset | Field | Value |
| --- | --- | --- |
| `0x00` | Branch | Into the gate at `0x83000` (stock: boot0's reset stub `0x47b00`) |
| `0x04` | Magic | `eGON.BT0` |
| `0x0c` | Checksum | 32-bit sum of all words, computed with this field set to `0x5f0a6c39` |
| `0x10` | Length | `0x3c400` (stock `0x3c000`), a multiple of 512 within the ROM's `0xa7800` limit |
| `0x18` | Run address | `0x47000` |

The gate occupies file offsets `0x3c000` onward: its code, then a 32-bit WDT0
policy word of zero, padded to two sectors. The gate's cold path continues at
boot0's reset stub `0x47b00`; boot0 then loads the TOC1 at sector 32800 (or
24576), and stage 2 loads the slot with the newest valid generation and falls
back to the other.

### Port 3-1's card

The port 3-1 card (CID `2750485344363447606832ea2f01a61d`, a Phison SD64G of
122,138,624 sectors) has held this layout since 2026-12-09. Before the
set-up, a read-only capture of 16,193 sectors in one run
(`1796800199025383213-1a37d087`, 2026-12-08) found an MBR with one FAT32
partition at sector 32,768 of 122,105,856 sectors, whose reserved sectors
covered the TOC1 location 32800, a zero boot area, and a root directory
holding one directory, `SUNSTO~1`, from earlier storage tests. The owner
treats both cards as scratch, so the coordinator listed the card in
`scratch-cards.json` and wrote its record with `boot_area`.

The set-up repeated port 3-3's order, one run each under the card's standing
approval. Every write read back equal, with status 0:

| Run | Write |
| --- | --- |
| `1796804650055437382-c554f28b` | Sectors 16..497: the first stage `15bffc5a…` |
| `1796804697702995575-720ad2e4` | Mode 9: a FAT32 volume at [139,264, 139,264 + 121,999,360) inside the old partition, ending at its end |
| `1796804746087962650-f2f75bc2` | Sector 0: the MBR `93573192…`, the partition moved to 139,264 for 121,999,360 sectors |
| `1796804782880067834-20ab396b` | Sectors 8192..24579 zeroed |
| `1796805116242635502-febad7b3` | Sectors 32800..32895: the TOC1 `c08f3891…` of stage 4 |
| `1796805189141608204-43648569`, `1796805228855775841-07526cb7` | Slot A generation 1, flagged; refused at entry, see below |
| `1796805459694309022-50264a69`, `1796805493208005679-c9dec2e6` | Slot B generation 2, flagged, header `221c6aac…`, payload `0b187cd8…` |

The volume comes before the MBR move because mode 10 mounts the partition
that the new MBR names before it closes the card. The slot allocation is
40960:49152 and 90112:49152, as on port 3-3, recorded against a model of
this card.

The first card boot (`1796805360184835948-bb827a31`) returned through the
gate but stage 2 refused the entry at step `0x0c` with detail 4. The slot
format of that time carried a session bound to one board's SID words, and
slot A's session named port 3-3's. Slot B's session named port 3-1's, and its
card boot
(`1796805531120892377-61460dfe`) passed as port 3-3's did: GP2 `0x0c0240b1`,
LAST `0x01115000`, FAULT 0, FAR `0x7d1c0955`, ESR 16, ELR `0x52534c54`,
25.297 s after the reset request. Port 3-1's `0xb1` arming lasts 18.16 s
against port 3-3's 16.97 s; the stage budgets already use the longer
interval.

### Writing and removing the first stage

The ROM may not verify the body (step 6), so every write order keeps either
no valid header or a complete image. Mode 10 of `apps/storage-write-test`
writes every extent longer than one sector, other than at sector 0, in this
order; for the first stage the header sector is sector 16:

1. Write the extent's first sector as zeros and read it back. The card is
   now unbootable at sector 16.
2. Write the rest of the extent and read it back. If it differs, stop; the
   first sector stays zero.
3. Write the first sector and read the extent back.
4. If that read-back differs, write the first sector as zeros again in the
   same write and read it back. The report's `recoveries` word is 1 when
   the zeros read back and 2 when they did not.

The same order serves the TOC1 and slot headers. Removing card boot takes one
write: sector 16 as zeros. The ROM then finds no header at sector 16, none at
sector 256 (boot0 body bytes) and none at sector 2064 (zero in the stage 0
capture), and enters FEL. No other restore files are kept for the first
stage.

## The boot timeline records each handover

Every card boot records the generic counter (24 MHz, counting from reset) at
each handover, and the OS prints them as one line of its boot log:

```
boot timeline gate=0.066 dram_enter=0.148 dram_ready=0.406 stage2=0.418 header=0.440 hash=7.019 handoff=7.948 os=7.958 ready=7.998
```

Each value is seconds since reset, except `hash`, which is how long stage 2
spent computing SHA-256 over the slot's extents. The card read time is
`handoff - header - hash`. A value that no stage recorded prints as `absent`.

| Field | Recorded by | When |
| --- | --- | --- |
| `gate` | FEL recovery gate (`boot/a733/card-fel-gate.S`) | cold path, after WDT0 is armed |
| `dram_enter`, `dram_ready` | card DRAM hook (`boot/a733/card-ddr-entry.S`) | at boot0's `init_DRAM` call and its return, restored or trained |
| `stage2`, `header`, `hash`, `handoff` | stage 2 (`boot/a733/stage2/loader.c`, report words 8, 48, 49 and 9) | entry, after the slot headers, total hash time, branch to the OS |
| `os`, `ready` | the OS at EL3 and after its services start | |

The gate and the hook write the shared SRAM words at 0x86080..0x8609f (magic
`BTL1`; layout in `include/a733_card_ddr_decision.h`). The OS reads them once
at EL3 and clears the magic. `info diag/boot-timeline` gives the same values in
ticks, with the bytes stage 2 read and the card's bus mode and clock. The
milestones that follow are separate lines of the same log, each with its
counter value. The card's open and mount log `card open started` (the SD0
owner has the PMIC service), `card reopening at 1.8 V` (only when the card
still signals 1.8 V from an earlier boot and is identified a second time),
`card tuning started` (the first CMD19 of the SDR104 sweep), `card identified`
(identified, switched and tuned), `volume probed` (the
volume's boot sector is read) and `volume mounted` (`apps/os/large_sd.c`,
`apps/os/storage.c`); a gap between the last two is the recovery of a dirty
volume. The network's are `radio power on`, `radio firmware ready`,
`Wi-Fi init started`, `Wi-Fi firmware configured` (the firmware's RF
calibration is the 1.06 s between them), `Wi-Fi scan started`, `Wi-Fi scan done`,
`Wi-Fi connecting`, `Wi-Fi handshake started`, `Wi-Fi associated`,
`DHCP request sent`, `SSH listening` and `address leased`; while the station
acquires its lease each DHCP message sent and each reply received adds
`DHCP tx discover`, `DHCP tx request`, `DHCP rx offer`, `DHCP rx ack` or
`DHCP rx nak` (at most 12 transmissions per acquisition). The measured
timeline of the boot-time work, one record per run, is in
[the radio records](../evidence/radio.jsonl); on port 3-3 the network is
reachable 2.97 s after reset.

## Coexistence with the scratch partition and backups

- **Separate write classes.** From an OS image the card's write fence admits
  CMD25 only inside the partition at 139,264 for this CID, and below it only
  the window of one boot target that `ss_card_boot_begin` opens: slot A's or
  slot B's header and payload area, or the monitor package at 32,800..40,959
  (`include/a733_storage_fence.h`). Sector 0 and the first stage are outside
  every window; replacing them takes FEL and a host card writer.
- **Backup before every boot-area write.** Goal section 4 requires a host
  backup of the card and the backup-first update path with slot fallback. A
  read-only capture immediately before each write supplies the backup of
  sector 0 and sectors 16..511, whose hash the OS re-reads and compares
  before its first write; the admission (`admit_boot_area` in
  `tools/storage_bounds.py`) requires exactly those sectors. Layout extents
  from sector 512 (the TOC1, slot headers and payloads) are outside that
  backup; on this scratch card they hold only images that the repository
  rebuilds, and slot fallback protects the slot being replaced.
- **Slot fallback.** A new image goes into the slot that is not current, with
  a higher generation, so the other slot remains the fallback.
- **Both ports take card boots.** Port 3-1's card is set up like port 3-3's
  ([Port 3-1's card](#port-3-1s-card)), so the two boards can run card
  experiments in parallel. Neither board loses FEL: the gate returns every
  warm reset to FEL, and one write, sector 16 as zeros, removes card boot.

## Qualification stages

Each stage is one board run per stated cause, stops at the first miss, and
reuses the records above. The stages are the record of the runs of 2026-12-08
and 2026-12-09. Their slots carried a session as an extent at `0x41f00000`
and their inputs as further extents, and the stage 2 of that time checked the
session before entry. Session, input and SID details in the stages below
describe those slots. The gate, the watchdog behaviour and the timings they
measured are those of the current chain.

### Stage 0: no card boot and no card write

- **Board, read-only capture on port 3-3.** Run
  `1796751333886765364-7fb32cab`, 2026-12-08: 508 sectors (0, 16..511,
  2048, 2064, 8192, 16384, 24496..24499, 24576, 32800 and 40960). Every
  predicted sector matched: the MBR with the FAT32 partition at 139,264; the
  first stage `15bffc5a…` at 16..497 and zeros to 511; no `eGON.BT0` magic at
  sector 256; zeros at 2064, 16384, 24496..24499 and 24576; slot A's header
  at 8192; at 32800 the TOC1 header of the 32,360-byte stopping build. The
  backup of sector 0 and sectors 16..511 hashes to `70fe2e36…`. Verdict:
  passed.
- **Board, FEL-only `--rearm-expiry gate` on port 3-3**
  ([board-runner.md](../board-runner.md#wdt0-re-arm-expiry-test)). The gate's
  code, built with the proof policy `0xb1`, runs from SRAM through the FEL
  execute command after the runner's `0x41` session reset, disarms WDT0, arms
  `0xb1` and returns to FEL; the runner waits for that arming to expire. Run
  `1796751412657024876-0fac5078`, 2026-12-08: the reset came 16.973 s after
  the execute request, inside the predicted 16 to 21 s window, through the
  warm path. Port 3-1 measured 18.158 s for the same run, so the RC rate
  differs by about 7% between the two boards. Verdict: passed.
- **Board, `--rearm-expiry srst` on port 3-3.** From a disarmed WDT0 in FEL
  the runner writes `0x16aa0001` to WDT_SRST_REG (`0x02050008`, A733 manual
  8.3.6.3). Run `1796756299476789655-02511812`, 2026-12-08: a new FEL
  instance appeared 0.567 s after the request, through the gate's warm path,
  with gate record `0x0c024000`, the marker `0x16aa16aa` kept, and LAST and
  FAULT 0. The register resets the system without the WDT0 counter. It also
  leaves WDT0 in mode 0, which a WDT0 expiry does not: after the `0xb1`
  expiry of the gate run the gate read mode `0xb1`. RTC GP2 and the marker
  survive it. Verdict: passed.
- **Board words at first contact**, from the same run: `0x000f3504` reads
  `0x000f3390` and `0x03006210` reads `0x00040400`. Bit 18 is set in both, so
  the ROM checks the checksum of a first stage over 128 KiB (step 6). A
  first stage whose body is damaged under a valid header is refused, and the
  ROM enters FEL (F8).

No reset in this stage passes through anything but the gate's warm path,
which has returned in every recorded case. If an arming under test never
fires, the board is still in FEL on the same instance at the deadline, and
the runner disarms WDT0 there.

### Stage 1: card writes, no card boot

Two boot-area writes on the port 3-3 scratch card, each through mode 10 of
the storage-write test image (`cc7e5667…`, built from this design's branch),
with the backup `70fe2e36…` from the stage 0 capture:

1. **The stopping stage 2.** The TOC1 package `9b7c1475…` (96 sectors at
   32800; the 32,104-byte stopping build described above), layout direction.
2. **The first stage again, header last.** The same first stage `15bffc5a…`
   at 16..497, install direction with the manifest `0904c5b2…`. The bytes do
   not change; the run qualifies the write order on the extent the ROM reads,
   while a stop at any point leaves either sector 16 zero, which makes the
   ROM enter FEL, or the installed image.

Prediction for each: status 0, 0 mismatches, read-back hash equal to the
candidate, `recoveries` 0, sector 0 unchanged; four write calls for the first
stage (sector 16 zeros, 17..272, 273..497, then sector 16) and three for the
TOC1. The session reset and the return reset pass through the gate's warm
path. Budget from the 2026-11-14 write of the same TOC1 extent (19.3 s): about
22 s each, against the image's 63 s session. The host pre-flight admits both
against the coordinator's approval records, which name the files under
`~/.cache/sunstoneos/build/card-boot-1208/s1/`.

The runner never boots the card in this stage, because its marker is set at
every contact and the gate's warm path reads neither the TOC1 nor the slots.
The TOC1 write ran on 2026-12-08 (`1796752391438194120-b2ee1fd6`). The
image then stopped in its return path (last stage `RETURN_POWER_DOWN`, core
7) and the `0xb1` arming reset the board through the warm path, so its report
was lost. A read-only capture right after it
(`1796752466317653887-c00e5614`) read the new TOC1 header at 32800 and its
next 14 sectors, and the backup sectors unchanged (`70fe2e36…`), and a
second capture (`1796752734756861376-a0378089`) read all 96 sectors as
`9b7c1475…`. The hang itself exercised the escape: the image stopped after
its write, WDT0 reset the board, and the gate's warm path returned it to FEL
with no replug.

Core 7's power-down crumb is the last of the seven secondary power-downs
that core 0 requests in turn; core 0 then waits for core 7 to power off,
restores the interrupt controller and writes `RETURN_ROM`. Any failed wait
there parked core 0 (`retained()` in
the returning runtime of that time, since deleted) with the reason only in the
DRAM report, which the reset lost. In 844 earlier runs whose last crumb was
`RETURN_ROM` no return stopped at this point, and the return-path sources are
identical to those of images that returned on 2026-12-08. The stop reason
therefore cannot be named from this run. `retained()` now also writes the
RTC crumb `RETURN_RETAINED` (core and reason), so a repeat names it.

The first-stage rewrite with that image (`1796752816653233664-809c5f2f`)
stopped at the same point, and the crumb named core 0 and reason 32:
`os_cpu_return_spi_restore()` (`apps/os/cpu-return-spi.c`) refused. It
refuses when the boot-time save found a routed SPI enabled, pending or
active; when a routed SPI is still enabled; when an active SPI does not
clear before the deadline; when a pending bit is set again after its clear,
as a level interrupt that is still asserted does; or when a restored
register reads back differently.

A read-only capture after the rewrite (`1796752916597149289-d0a2d57d`) read
sectors 16 to 497 as the first stage (`15bffc5a…`) and the backup sectors
unchanged (`70fe2e36…`). The rewrite therefore completed, and the gate is
still installed.

The interrupt that refused is the USB0 controller's (MUSB, SPI 156, INTID
188, level-high), not the SD controller's. The landing `506a03ff3` (2026-12-08,
"Wake the USB0 owner on its controller interrupt") added INTID 188 to the
route table of every image. The table below sorts the CPU-return runs by
whether the image contains that landing:

| Images | Runs that reached the return path | Returned |
| --- | --- | --- |
| Without `506a03ff3`, every kind | 846 | 846 |
| Without it, storage-write with SD interrupt completion (modes 0, 2, 3, 9 and 10) | 26 on 3-3 | 26 |
| With it, storage-write mode 10 (`b2ee1fd6`, `809c5f2f`) | 2 on 3-3 | 0 |

The only other run of an image with that landing
(`1796753009175084696-d01ff2ce`, port 3-1) stopped earlier, in the USB2 host
task, so it does not bear on the return path. In the whole queue only
`b2ee1fd6` ended on the last secondary power-down. The SD close is not the
discriminator, because the 26 SD runs closed the controller the same way
after interrupt-driven transfers.

The mechanism follows from the code. The USB0 owner starts only when the
session grants the USB device, which admission refuses in the returning
lifetime (`docs/designs/remaining-owner-waits.md`). In a returning session
the MUSB therefore stays as the boot ROM's FEL service left it, and the
image may not touch it. A bus event during the session, such as the host
suspending the idle link, raises the level line. The return then disables
the line, clears its pending bit and reads it set again, because the line is
still asserted. The image cannot clear a line whose device it does not own,
so the route itself is the defect. The NPU image's boot check
(`apps/npu-board/boot.patch`) refuses a pending INTID 188 at boot and has
passed on the board, so the line rises during the session, not before the
save.

The route table carries INTID 188 only in an image that routes the USB
device (a resident image), as it does for the services the image links
(`apps/os/image-tables.c`). The case `usb0-held` in
`checks/cpu-return-spi-table.py` (deleted with the ROM return on 2026-12-13)
held the line asserted after the save. The
generated tables return, and the mutation that restores the route in every
image refuses with reason 32's condition. The SD driver is unchanged, and the
CARD_RD_THLD read threshold (manual 11.3.8.30) stays open work for the SD
reads, because the close and this stop do not involve it.

**Correction, 2026-12-13.** The level line was not the cause. The runtime's
report (`run/return-report.bin`) records the boot ROM's enable words, and
all 1,398 return reports in the board queue show `GICD_ISENABLER5` as
`0x10000000`: the ROM hands over with INTID 188 enabled, and no other line.
`os_cpu_return_spi_save()` refuses to save when a routed line is enabled, so
with 188 routed it saved nothing and every restore refused. The storage
write `1797186584737690959-9ae2fab3` (port 3-1) repeated the stop with 188
routed again in every image and only its pending bit kept. The save now keeps
188's enable and pending bits as the ROM's state (`rom_held`), which the
runtime's ICENABLER write before the restore and its write-back of the ROM's
enable words after it already handle. With that image, the header write
`1797187008998876256-59903b08` returned with `RETURN_ROM`. The SPI table
fixture starts every case from the ROM's enable word, and the previous save
fails it.

The rewrite with the fixed image (`510b8b43`, run
`1796753759973490219-66ae8fab`) met every prediction: status 0, four write
calls, 247,296 bytes, no mismatch, no re-zero, read-back `15bffc5a…` and
sector 0 unchanged. Its return ended with `RETURN_ROM` on core 0, and the
session reset passed through the gate's warm path (GP2 `0x0c024041`). Stage 1
has passed.

A host power loss after the first write cold-boots the new stopping stage 2,
which makes the RMR return at once, as rule 3 requires. Slot B's OS image
belongs to stage 3, which needs the OS changes listed above.

### Stage 2: one boot-once card boot to stage 2's stop

**Hypothesis; not run.** One boot-once run on port 3-3 boots the card and
stops in stage 2. The runner and the stopping stage 2 both reset the system
through `WDT_SRST_REG`, so neither reset depends on a WDT0 expiry. The goal
is a card boot that returns. It is the first run that can strand a board, so
the owner is asked before it runs.

**What the card holds.** The first stage `15bffc5a…` at 16..497 (gate and
boot0, read back in stage 1) and slot A's header (`a6e2ca91`) at 8192 with
the hello-compute image `0dffa6a2` of the 2026-11-14 boot-once run. At 32800
the card holds the TOC1 `94a0c9ff…` (96 sectors) with the resetting stopping
build described here (`A733_STAGE2_STOP_ARMED`, 32,392 bytes, monitor
`7b0b9624…`).

**The stopping build returns three ways.** After a boot-once boot it loads
slot A, restarting WDT0 after each read, marks step `0x0e`, publishes
`ENTERED` and then:

1. Clears any nonzero ROM redirect word (`0x070501c0`, `0x070501c4`,
   `0x070501d4`) and marks step `0x0e02`, because the gate's warm path
   refuses a nonzero one and parks (F2).
2. Disarms WDT0 and writes the reset request to `WDT_SRST_REG`. Stage 0
   measured this reset 0.567 s after the request from FEL; it keeps GP2 and
   the marker and leaves WDT0 in mode 0.
3. If the board still runs 100 ms later, it writes the gate's `0xb1` arming
   again from mode 0, in the gate's order (output 2, configuration 1, mode
   `0xb1`, restart), and marks step `0x0e01`. That arming from mode 0 is the
   one the board has shown to expire after boot0 (the 2026-11-13 power-up
   boot).
4. If no reset comes 26 s after that restart, it marks step `0x0f` and
   returns to FEL through the RMR return (ESR detail `0x1b1`).

`finish()` resets the system the same way before it parks (FAULT bits 15:8 =
11 when the card controller does not stop, 12 when a CPU stays retained), so
a park no longer waits for WDT0. Any cold boot without the boot-once flag,
such as a power-up, returns to FEL at once through `finish()` (detail
`0xb1`). `checks/stage2-entry.py --variant armed-stop` runs the built stop
in a CPU model for each of these paths.

**Sequence.** After first contact the runner writes the boot-once value to
GP2 and reads it back with the marker. With `--boot-once-measure stage2` it
then requires WDT0 disarmed and writes the reset request to `WDT_SRST_REG`,
accepting a USB failure of that request. The ROM loads the first stage and
the gate takes its cold path with WDT0 in mode 0, as after a power-up: it
writes its cold record, arms `0xb1` and enters boot0. boot0 trains DRAM and
loads the TOC1. Stage 2 opens the card, loads slot A and resets the system
from its stop. The gate takes its warm path into FEL.

Both card boots that did not return (2026-11-13 and 2026-11-14) started from
a WDT0 expiry reset; the one that returned started from a power-up. Starting
from `WDT_SRST_REG` avoids the condition that both non-returns share. Whether
this reset leaves boot0 in the same state as a power-up is unmeasured; the
run measures it.

**Prediction.** The board returns through the gate's warm path with GP2
`0x0c024000` (WDT0 mode 0 at gate entry), the marker `0x16aa16aa`, the
stage-2 tag `0x53320001`, LAST `0x0c030e00` and FAULT 0.

**Worked time budget**, in seconds from the runner's reset request:

| Term | Expected | Bound | Source |
| --- | --- | --- | --- |
| Runner's reset request | 0.6 | 3 | Measured 0.567 s; the request's USB timeout bounds it |
| ROM card read and gate | 0.1 | 0.1 | 482-sector first stage |
| boot0: DRAM training, PMIC, TOC1 load | 5.1 | 18.2 | The `0xb1` arming resets a longer boot0; 18.2 s is the slowest measured `0xb1` interval (port 3-1) |
| Stage 2: card open, slot headers, slot A load | 1 | 30 | The loader's bound for the slot load; each read restarts WDT0 |
| Stop to reset | 0.6 | 26.1 | The reset request; else the re-armed `0xb1` (17.0 s on 3-3); the RMR return at 26 s bounds both |
| Warm path and enumeration | 2 | 2 | Every warm-path return |
| **Total** | **9.4** | **79.4** | |

The runner's deadline sums its named terms: reset request 3, gate watchdog
16, slot load 30, the stop's wait 26 and the enumeration margin 10, which
gives 85 s.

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

F5 is the case in which the gate's `0xb1` arming does not expire after boot0.
Its cause is unknown; the two runs that did not return are consistent with it.

Two branches still strand the board:

- **A hang in boot0 or stage 2 before the stop while F5 holds.** Code that
  hangs cannot reset the board, and no second watchdog is measured on this
  SoC. This is the risk the owner accepts by allowing the run.
- **A hang return into the gate's warm path while a redirect word is
  nonzero (F2).** Every recorded contact read the words zero, and rule 5
  removes the known writers.

A park while F5 holds no longer strands the board, because `finish()` resets
the system before it parks. A strand takes 3-3 out of service until someone
replugs it.

**Prerequisites.**

- The TOC1 write of `94a0c9ff…` to 32800, done on 2026-12-08
  (`1796757210072268260-fdd2559a`): mode 10 of the storage-write test image
  `510b8b43…`, layout direction, backup `70fe2e36…`, under the coordinator's
  record. Status 0, 49,664 bytes in three pieces, no mismatch or recovery,
  read-back `94a0c9ff…`, and a clean return through `RETURN_ROM` in 19.6 s.
  A read-only capture afterwards (`1796757255298764932-b8b952fe`) read sector
  0 unchanged and all 96 sectors as `94a0c9ff…`.
- The owner's consent, because the hang branch above needs a replug.

**Runner support.** `tools/board.py --boot-once-measure stage2` starts the
epoch with the reset request, expects the words of the prediction and uses
the 85 s deadline. `tools/boot_chain.py measurable()` admits a run that stops
in a stage when every earlier stage has a recovery and the stage's arming has
expired in a FEL session; the power-up record grants the boot0 and stage-2
rows. The run uses `--boot-once-slot` with the manifest of run
`1794675338482809309-27c7ed0f` and its runtime ELF `0dffa6a2`, `--lifetime
resident` and `--approved-by coordinator`.

**Result, 2026-12-08 (`1796766276219039595-2eb811dd`).** Before the run, slot
B received the current resident-stop hello image as generation 2 (payload
`321ecfa6…` at 90112, header `e8d30ce1…` at 16384, both read back by capture),
so stage 2 no longer reads slot A's 2026-11-14 image. The board returned in
8.94 s with GP2 `0x0c024000`, the tag and the marker, but LAST `0x0c030a01` and
FAULT `0x0c040b04`: stage 2 loaded slot B and passed its reset-policy and
entry-state checks, then `card_stop()` refused, so `finish()` parked (card
controller not stopped) and the park reset the system through
`WDT_SRST_REG`. That reset came 8.94 s after the reset request, before the
gate's 16 s `0xb1` interval could end, so this run says nothing about whether
that arming expires (F5). The stop at step `0x0e` was not reached.

**Cause of the refusal.** `card_stop()` and `a733_stage2_card_gate()` required
the whole IDMAC control register `DMAC` to read 0. The A733 manual (11.3.8.25,
SMHC0-2) defines only bit 31 (`DES_LOAD_CTRL`, write-only), bit 7
(`IDMAC_ENB`), bit 1 (`FIX_BUST_CTRL`) and bit 0 (`IDMAC_RST`); bits 30:8 are
reserved, so nothing promises they read 0. Every other reader tests the
defined bits: the SD core's completion waits for the reset bit (0) to clear,
SD admission refuses the enable bit (7), and the OS close tests both. No
earlier board run had required the whole register to read 0 after a DMA read.
The second run measured `0x200`: reserved bit 9 set, as in the DesignWare
host, whose `FTRGL` and IDMAC layouts this controller shares and whose bits
10:8 read back the burst size that every read writes to `FTRGL` (8 beats).
Nothing in the refusal depends on the slot, its generation, the ONCE flag or
the RTC words. Both stop checks now require only bits 0 and 7 clear.
`checks/standalone-boot-loader.py` models reserved bits 10:8 reading `0x200`.
Without the fix its boot-once case ends with the board's words, LAST
`0x0c030a01` and FAULT `0x0c040b04`; with it, the case reaches the image
entry. To measure the reserved bits, the stop build reports DMAC as
`card_stop()` last read it in ESR (`0xffffffff` when it was never read):
before step `0x0e` on a stop, and as the finish detail when `card_stop()`
refuses at step `0x0a`. ELR keeps the SD driver's error.

**Second result, 2026-12-08 (`1796767622451232592-ba45f3ca`).** The TOC1
`9230a09d` (the fixed stop build, monitor `51dc63b0`) was written in run
`1796767492600718999-bfe24fbe` and confirmed by capture
`1796767523946424360-5e18a63e`. The card boot then met the prediction: it
returned in 8.948 s with GP2 `0x0c024000`, the tag and the marker, LAST
`0x0c030e00` and FAULT 0. Stage 2 loaded slot B, stopped the card and reset the
system through `WDT_SRST_REG` at step `0x0e`. ESR held DMAC as `0x200`.

**What tells us to stop.**

- Before the run: any contact word that differs from stage 0 (the redirect
  words nonzero, `LOSC_CTRL` bit 0 set, the marker clear), or a pre-flight
  that does not admit. Then do not run.
- After the run, only GP2 `0x0c024000`, LAST `0x0c030e00` and FAULT 0 meet
  the prediction. LAST `0x0c030e01` or `0x0c030f00` means the stop's reset
  request failed after a card boot; stop and diagnose it before stage 3.
- Any other words: stop, record and diagnose from them; no second card boot.
- No return by the 85 s deadline: the runner quarantines the instance and
  pauses the port. Stop all card work on 3-3 and ask for a replug.

### Measuring F5 before stage 3

**Measured on 2026-12-08; see the result below.** One boot-once run on port 3-3 boots the card into
the expiry stop build (`a733-stage2-expiry-stop`, built with
`A733_STAGE2_STOP_EXPIRY`). The build loads the selected slot, stops the
card, marks step `0x0e00` and then writes no WDT0 register, so the gate's
`0xb1` arming expires 16.97 s after stage 2's last restart and the gate's
warm path enters FEL. The run measures failure mode F5 without the strand
risk of stage 3: the build keeps two fallbacks.

1. If no reset has come 26 s after the last restart, it marks step `0x0e03`
   and resets the system through `WDT_SRST_REG` with WDT0 disarmed, the
   reset that returned both stage 2 runs.
2. If that reset does not happen either, the stopping build's path follows:
   the gate's arming again (step `0x0e01`), a second 26 s wait and the RMR
   return (step `0x0f00`).

The 26 s wait is the nominal 16 s interval plus 10 s. WDT0 counts the RTC's
32 kHz clock, which boot0 leaves on the internal RC oscillator divided from
RC16M (A733 manual 9.1.4.6); the manual gives no tolerance for it. The board
measured 16.97 s on port 3-3 and 18.14 to 18.17 s on port 3-1, rates 6 and
12 percent below 32.768 kHz. The wait covers a rate down to 62 percent of
nominal. It counts the 24 MHz crystal counter. A longer wait only delays
the return, while a shorter one could end a slow but working expiry and
leave F5 unmeasured.

**Which reset returned the board** shows in two words read at the first
contact. The expiry leaves LAST `0x0c030e00` and the warm record GP2
`0x0c0240b1` (mode `0xb1` at the gate's entry). The fallback reset leaves
LAST `0x0c030e03` and GP2 `0x0c024000` (WDT0 disarmed before the request).
The return time separates them as well.

**Writes before the run.** One TOC1 write at 32800..32895: TOC1 `3519e6b4`
with the expiry stop build (monitor `ba4257ff`, 32,512 bytes), replacing
`9230a09d` (confirmed by capture `1796767523946424360-5e18a63e`). The slots
stay as they are: stage 2 loads slot B (generation 2), and the run uses
slot B's manifest and runtime ELF as the stage 2 runs did.

**Runner.** `--boot-once-measure stage2-expiry` starts with the software
reset, passes on GP2 `0x0c0240b1`, the stage-2 tag, LAST `0x0c030e00` and
FAULT 0, and reports any other words.

**Time budget**, in seconds from the reset request:

| Term | Expected | Deadline term |
| --- | --- | --- |
| Reset request and reset | 0.6 | 3 |
| ROM, gate cold path, boot0 | 5.2 | 16 |
| Stage 2 to step `0x0e00` | 1.5 | 30 |
| From the last restart to the expiry | 16.97 | 26 (the build's wait) |
| The fallback's second wait, if the software reset fails | none | 26 |
| Warm path and FEL enumeration | 1 | 10 |
| Total | about 25 | 111 |

**Result, 2026-12-08 (`1796771435750716143-dc72d2c9`).** The TOC1
`3519e6b4` was written in run `1796771369469631838-704d78f7` and confirmed
by capture `1796771403803216938-6ee10091`. The card boot met the
prediction: GP2 `0x0c0240b1`, the marker, the tag, LAST `0x0c030e00`, FAULT
0 and ESR `0x200`, returning 25.323 s after the reset request (predicted
25.3 s). The gate's arming expired; the fallback reset did not run. The
interval from stage 2's last restart to the return was about 16.9 s, the
port 3-3 interval. F5 is measured: the gate's `0xb1` arming, made from mode
0 before boot0, expires after boot0 in an epoch started by a software reset.

**Stop rules.** LAST `0x0c030e00` with GP2 `0x0c0240b1` records F5 as
measured; stage 3 may then be proposed. LAST `0x0c030e03` with GP2
`0x0c024000` records that the expiry did not come in 26 s: stop, and do not
run stage 3, because its return depends on that expiry. Any other words, or
no return by 111 s, are handled as in stage 2.

### Stage 3: one boot-once card boot into the OS

**Hypothesis; not run.** One boot-once run on port 3-3 boots the card into
the resident completion diagnostic (hello-compute, built to stop on
finish). The OS starts, runs the application, stops renewing WDT0 and
parks, and the gate's `0xb1` arming resets the board into the gate's warm
path and FEL. The run shows card entry of the resident OS and that the
gate's arming, kept by stage 2 and the OS, ends a card boot that runs past
stage 2.

**Writes before the run**, drafted from captures and admitted by the
pre-flight with the storage-write image `26da5ff8`:

1. TOC1 at 32800..32895: the OS-entering stage 2 (monitor `f6132175`,
   32,464 bytes) as TOC1 `6e0fbb97`, replacing `9230a09d` (confirmed by
   capture `1796767523946424360-5e18a63e`).
2. Slot A payload at 40960..49170 (8211 sectors, `591e8970`): the OS
   runtime `b6e08434` at `0x41000000` and its cold session `038dcfaf` at
   `0x41f00000`, generation 3.
3. Slot A header at 8192 (`dd8e5178`), last.

`tools/boot-slots.py` writes the slot that is not selected, and slot B
(generation 2) is selected, so the image goes to slot A with generation 3
and slot B stays as it is. The slot drafts take their previous contents
from the read-only capture of sectors 0, 8192 and 40960..49170 (17 parts,
`1796768474867497402-bed00e45` to `1796768664648664802-a5dca063`): header
`a6e2ca91`, payload span `145d51b4`. The TOC1 draft names `9230a09d` as the
previous contents; once the F5 measurement below has written its own TOC1,
this draft must be made again from that write's confirmation capture.

**Prediction.** GP2 `0x0c0240b1` (warm record, mode `0xb1`), the marker
keyed, the session tag, LAST `0x01115000` (EL3 stop, stop-on-finish), FAULT
0 and no board-failure record. Return about 30 s after the reset request.

**Time budget**, in seconds from the reset request:

| Term | Expected | Deadline term |
| --- | --- | --- |
| Reset request and reset | 0.6 | 3 (request bound) |
| ROM, gate cold path, boot0 with DRAM training | 5.2 | 16 (the gate's arming) |
| Stage 2: card open, slot load, card stop, entry | 1.5 | 30 (slot-load bound) |
| OS startup, service reports, application, supervising pass | 5.0 | 60 (the session's declared lifetime) |
| From the last restart to the `0xb1` expiry | 16.97 (port 3-3); 18.17 is the slowest measured | 16 |
| Warm path and FEL enumeration | 1 | 10 (margin, which also covers the RC clock's excess over 16 s) |
| Total | about 30 | 135 |

The stage 2 terms come from the stage 2 runs (8.94 s to step `0x0e` and its
reset); the OS terms come from the FEL-launched stop-on-finish runs of
2026-11-12, whose budget was startup 1 s, service reports 2 s, application
2 s and one supervising pass of 20 ms.

**What changes in the strand risk compared with stage 2.**

- Stage 2 returned through its own software reset at step `0x0e`, and its
  fallback was the RMR return 26 s later; no part of a passing run waited
  on WDT0. Stage 3 returns only through the expiry of the gate's arming, in
  an epoch started by a software reset and after boot0 (failure mode F5).
  The F5 measurement above recorded that expiry once on port 3-3. If it does not come, the parked OS
  holds the board off USB until a replug, and the OS has no RMR fallback.
- A hang anywhere in the OS depends on the same expiry (F4 and F5); in
  stage 2 a hang after the slot load was covered by the software reset in
  `finish()`.
- An OS that keeps renewing (F6) needs a completed application with healthy
  services to stop; a failed or silent service also stops renewal. The
  image has the stop-on-finish configuration that the FEL runs qualified.
- Unchanged: the gate decision, F2 (stage 2 and the OS write no redirect
  word), F3, and rule 3, which sends a power-up boot of this card to FEL
  through the RMR return before any OS entry.

**What tells us to stop.**

- Before the run: no F5 record of the gate's expiry (above), a contact word
  that differs from stage 0, a capture of slot A or the TOC1 that differs
  from its draft's previous contents, or a pre-flight that does not admit.
  Then do not run.
- After the run, only the predicted words meet the prediction. GP2
  `0x0c024000` with a stage-2 LAST means stage 2 refused before entry;
  LAST in the stage-2 range with the tag means the OS was not entered.
  Stop and diagnose from the words; no second card boot.
- No return by the 135 s deadline: the runner quarantines the instance and
  pauses the port. Stop all card work on 3-3 and ask for a replug.

**Result, 2026-12-08 (`1796772109231632304-78184094`).** The writes
(`c850c0f3`, `629c68a2`, `b3806199`) were confirmed by a 17-part capture.
Stage 2 entered the resident OS from slot A, the OS ran, and the gate's
`0xb1` expiry returned the board 25.331 s after the reset request (GP2
`0x0c0240b1`). The OS did not complete: LAST `0x01115fff` is its EL3 stop
with status 5 and detail `0xfff` (admission closed before the renewal),
8.39 s into the epoch. FAULT `0xfa1c0000` (level `0xc`) is the thermal
owner's loss of liveness recorded after an application failure; the
application's own record was in DRAM and is lost.

**Cause: the input was not in the slot; reproduced on the host.** The
session's run description names a 25-byte input at `0x44000000` with its
SHA-256 (`369b1ccb`). The FEL runs upload it; slot A held only the runtime
and the session, so in the card boot the bytes at `0x44000000` were what DRAM
held. `apps/os/application.c` hashes each input before the application starts
and fails with `0x753` when the digest differs.

The QEMU board of `checks/qemu-os-boot.py` ran the same OS and application
sources (resident lifetime, stop on finish) with that input record twice. The
RTC words follow from the printed failures: LAST from the EL3 stop, and FAULT
by running the `.Lfail_record` block of the stage 3 image's
`apps/os/continue.S` in Unicorn on the failure sequence.

| Run | Application | Failures | LAST | FAULT |
|---|---|---|---|---|
| input placed | finished, Adler-32 `55091c7d` | none | none | none |
| input absent | failed | `0x753` on core 1, then the supervisor's `board_fail` on core 0 | `0x01115fff` | `0xfa1c0000` |

Both words equal the board's. The device record differs: the board recorded
the thermal owner's loss of liveness (ESR `0x2156`), QEMU the supervisor's
(ESR `0x80001054`). Both follow from the closed admission, and only the first
to reach the vector is kept, so which one wins depends on the phase of their
20 ms and 25 ms periods. The script and logs are in
`~/.cache/sunstoneos/build/card-boot-4-1208/qemu-input-stage3/`.

**The application's word survives the reset.** In images from 2026-12-08 to
2026-12-16, at level `0xc`, FAULT
keeps the application's core in bits 22:20 and its site's low half
(group 4 << 12 | detail) in bits 15:0, in place of SPSR.M and the low byte
(`tools/a733-crumbs.py`). For the stage 3 failure it would have read
`0xfa1c4753`, and `tools/a733-crumbs.py` decodes it as "application failure
0x753 on core 1, then a device failure". Later images keep
the application's record unchanged, because what fails after it is its
consequence. `checks/crumb-fail-record.py` runs the block on both cases.

**The rerun.** The plan adds the input as an asset
(`--asset input-0.bin@0x44000000`) and uses an image with the new FAULT word
(`77ce7a9c`, runtime `dd29f0a5`). The planner writes the standby slot, which
is B now that slot A generation 3 is selected; slot A stays as the fallback.
Slot B generation 4 holds the runtime at 90112, the session at 98320 and the
input at 98328, so the payload write covers 90112..98328 and the header
16384. The s3conf capture covers 16384 and 90112..98322, and a read-only
capture (`1796773202408659231-8789a4b4`) read the other six sectors, which
are not zero; with them the payload's previous contents are `b49d7b19`.
TOC1 does not change.

**Rerun result, 2026-12-08 (`1796773759089937026-957dc553`).** The slot B
writes (`12b65937`, `d55679fd`) were confirmed by a 17-part capture. Stage 2
entered the OS from slot B and the gate's expiry returned the board 25.337 s
after the reset request. The application did not fail first this time:
FAULT `0xfa0b0400` is a first board failure on core 0 at EL1. The thermal
owner faulted when it started the sensors (`apps/os/thermal.c` line 351,
driver fault site `0x100d3`: stage START, `drivers/thermal/a733_thermal.c`
line 211, where `startup()` or `unlock()` refused), admission closed, and
the EL3 stop recorded LAST `0x01115fff`. The record did not name the step
of `startup()` that refused.

**Cause: the session carried the FEL ROM's APB1, and boot0 leaves another.**
The thermal driver's first startup check requires APB1 (`CCU+0x518`, mask
`0x0300001f`) to equal the configuration's value, which the OS took from the
session. `tools/board_state.py` records that value from a FEL contact:
`0x03000005` (PERI0/6, 100 MHz), the ROM's state, which no repository code
writes. boot0 `829ea8e3` clears the mux and divider at `0x492fe`, leaving
SYS24M/1, and nothing later in boot0 or stage 2 writes APB1. The other
preconditions agree. boot0 enables GPADC24M (`0x49508`, called from
`0x4b116`) as the FEL state has it, `0x80000000`. It does not touch the THS
gate and reset, which startup sets itself. It does not touch the THS
registers. The SID words are fuses. The driver reads no PMIC or rail. The QEMU
board starts from boot0's APB1. With the session carrying `0x03000005`, the
earlier owner fails with the board's site `0x215f`, and the fault now names
line 104 of `drivers/thermal/a733_thermal.c`, the APB1 check
(`~/.cache/sunstoneos/build/card-boot-4-1208/qemu-apb1-negative/`).

**Fix.** The thermal owner reads APB1, GPADC24M and the oscillator word
before it takes its clock lease (`a733_thermal_clock_fields`, as the I2C
owner reads its parent clock). Startup compares them again under the lease,
so the owner adopts any valid state the boot path left. It configures a
closed GPADC24M itself. Every startup and clock check of the
driver is on its own line and records that line in the fault site, which
`tools/a733-crumbs.py` decodes. `checks/qemu-os-boot.py` adds
`resident-boot0-apb1`, and `thermal-clock-closed` replaces the case that
expected a closed sensor clock to fail.

A FEL run of hello-compute with the change (`1796774464669189673-3e1d992e`,
port 3-1) started thermal on the FEL handoff's PERI0/6 path. It returned the
Adler-32 of its input and came back normally in 21.76 s. The next card boot
uses slot A generation 5 (runtime `0112671c` of the stop-on-finish image
`b57df615`, cold session `ec8194fe`, input `369b1ccb`), drafted from the
17-part capture `s12cap`. The payload's previous contents are `3dac29ca`.

**Result with the fix, 2026-12-08 (`1796778626624819975-bec3976e`).** The
slot A generation 5 writes (`03338b10`, `3caadbe9`) were confirmed by a
17-part capture. Stage 2 entered the OS from slot A, thermal started from
boot0's APB1, hello-compute finished, and the supervisor stopped renewal
with LAST `0x01115000` (completion) and FAULT 0. The gate's `0xb1` expiry
returned the board 25.316 s after the reset request (GP2 `0x0c0240b1`). This
qualifies stage 3. The application's result record is in DRAM, which the
reset loses, so the completion stop is the result the board keeps.

### Stage 4: autonomous power-on

Stage 4 shows that a power-up with no host action boots the card, runs the
slot's image to completion and returns to FEL, and that the next contact
reads the image's result. Software cannot start this path. The gate takes its
cold path without a boot-once value only when the marker reads zero, and the
marker clears only when VDD_RTC loses power: the keyed write of zero left it
at `0x16aa16aa` (`1794507398722683063-15ee0c89`). So the run itself needs a
power cycle.

**What the owner does.** Once, after the coordinator says the card is ready:
unplug the board's USB power (port 3-3, or port 3-1, whose card is set up the same way), wait 10 seconds, plug it back in, and
touch nothing for one minute. The board needs no card handling, no sudo and
no other step. The 10 seconds is a guess that VDD_RTC drains in that time,
not a measurement. The next contact shows whether it did: if the marker reads
`0x16aa` and GP2 holds no warm record, the gate took the warm path and the
card did not boot. The owner then repeats the unplug and waits longer.

**Code changes, implemented on 2026-12-08 (`work/card-boot-6-1208`) and
host-checked.**

1. *The autonomous-boot flag.* Bit 0 of the slot header's `flags`
   ([boot-slots.md](../boot-slots.md)). Until 2026-12-13 the planner set it
   only with `--autonomous` for an image holding the stop-on-finish profile,
   so that a flagged image stopped after one run (F6). Since the runner can
   reclaim a serving OS over USB0 (rule 3), `tools/boot-slots.py` sets it on
   every slot; `checks/standalone-boot-slots.py` covers it.
2. *Stage 2 honours the flag.* Under rule 3, `a733-stage2` enters the OS when
   the gate record carries ONCE or the selected slot's header sets the flag,
   and in both cases only when the entry consumed the gate's cold state.
   Otherwise it makes the RMR return (detail `0xb1`), as before. A header
   with any other flag bit set fails the header check, so the other slot is
   tried. `checks/stage2-entry.py` runs the linked entry: a flagged slot
   enters on a cold power-up record (`0x0c028000`) with one WDT0 restart, and
   returns with detail `0xb1` when the gate's state was not consumed or the
   entry came from FEL. `checks/standalone-boot-loader.py` runs the linked
   loader on card images: a flagged slot B is selected, and slot B with bit 1
   set falls back to slot A, as the host planner predicts.
3. *A TOC1 write.* Stage 2 is in the TOC1, so the change needs a capture, a
   drafted TOC1 write and the coordinator's approval, as for `6e0fbb97`.
   The stopping builds (`A733_STAGE2_STOP_ARMED`) admit the flag in the
   header check but never enter the OS.

**The sequence.**

1. Write the new TOC1, then a flagged slot holding the stop-on-finish image
   that keeps the result word, and confirm both with a capture.
2. Run one boot-once card boot of that slot (stage 3's run). It shows the new
   stage 2 and the flagged header on the board before the power cycle. It
   should match stage 3 (GP2 `0x0c0240b1`, LAST `0x01115000`, FAULT 0) and
   also give FAR equal to the Adler-32 of the input, ESR 16 and ELR
   `0x52534c54`.
3. The owner's power cycle.
4. Any read-only run on port 3-3, such as a one-part capture, is the next
   contact. Before it writes anything, the runner's first contact reads the
   RTC words `0x100` to `0x11c`, GP2, the marker and WDT0. This record
   qualifies autonomous boot if it holds:
   - a warm record in GP2 with the cold-boot flag clear and mode `0xb1`
     (`0x0c0240b1`), meaning the gate's arming expired after the stop;
   - LAST `0x01115000` with the slot session's RTC tag and FAULT 0;
   - FAR equal to the input's Adler-32, ESR 16 and ELR `0x52534c54`.
   A stage-2 LAST (stage `0x0c03`) means stage 2 refused or did not enter.
   LAST `0x0c030a01` would be the `card_stop()` refusal fixed on 2026-12-08.
   That refusal is the likely cause of the 2026-12-08 power-up's stop at step
   `0x0a`, but the record cannot confirm it.

**Steps 1 and 2, done on 2026-12-09 on both boards.** On port 3-3 the TOC1
`c08f3891…` (stage 2 `461e1640…` built at `164d29eda`, packed by
`tools/toc_package.py`, which reproduces `6e0fbb97` from its monitor) and the
flagged slot A generation 7 (header `0d560264…`, payload `c4528727…`)
were written and confirmed by one capture (`1796805009531043393-c2005d79`).
The boot-once card boot of that slot (`1796805064071067327-6df8e85f`) passed:
GP2 `0x0c0240b1`, LAST `0x01115000`, FAULT 0, FAR `0x7d1c0955`, ESR 16, ELR
`0x52534c54`, 25.325 s after the reset request. Port 3-1 holds the same
TOC1 and a flagged slot B generation 2 and passed the same run
([Port 3-1's card](#port-3-1s-card)). Both cards now boot their flagged slot
on any power-up, and either board can take step 3.

**Step 3 and 4, passed on 2026-12-09 on port 3-3.** The owner replugged
port 3-3. The next contact was the first contact of an unrelated run
(`1796806319758883979-5cd2eb7e`), which read, before writing anything, GP2
`0x0c0240b1` (warm record, cold flag clear, mode `0xb1`), the marker
`0x16aa16aa`, LAST `0x01115000` with a new session tag, FAULT 0, FAR
`0x7d1c0955`, ESR 16 and ELR `0x52534c54`: the words of the boot-once run of
step 2. No run had requested a boot-once since step 2, and the contact before
the power cycle held other words, so the power-up booted the card. Only slot
A generation 7 carries the flag, and stage 2 enters without ONCE only a
flagged slot, so the boot took the autonomous path. The record is
`card-boot-stage4-power-up-3-3` in `docs/evidence/card-fel-recovery.jsonl`.
The return time after power-up was not measured.

**What we can measure without the owner.**

- Every code change above, on the host. This includes the stage 2 flag cases
  on the linked code and the planner's refusal of a flag for an image without
  the stop-on-finish profile.
- The TOC1 and slot writes and their captures.
- The boot-once card boot of the flagged slot (step 2). It runs every stage
  that the power-up runs, except the gate's cold-path decision and boot0's
  start from power-on reset.
- The result word on the board. The 2026-12-08 FEL run
  `1796779122408269440-0c09e2bb` read FAR `0x7d1c0955`, the first word of the
  result record, with ESR 16 and ELR `0x52534c54`. The boot-once card boot
  `1796796651445943844-e92c094d` of slot B generation 6 (header `185b8b12`,
  payload `ec360a4e`) read the same three words after the reset that loses
  DRAM, with LAST `0x01115000`, FAULT 0 and GP2 `0x0c0240b1`, 25.335 s after
  the reset request.

Two things are measured only by the power cycle: whether the gate's cold path
runs without a boot-once value, and whether stage 2's slot load succeeds after
a power-on boot0. Two earlier power-ups give a partial record. Both entered
the gate's cold path and returned (`1794643114289036712-ab8b9952`,
`1796717516668170210-162af04e`), but neither reached the OS.

**What could go wrong.** An image that never finishes restarts WDT0 until
the runner reclaims it over USB0 (failure mode F6, rule 3). To remove the flag from a slot
written before 2026-12-13, write a header without it, or select the other
slot.

## Open work

1. The stage 2 that takes the build ID from the slot header has not run on a
   board. It needs a boot-once run, with a known-good slot kept on the card,
   before any slot depends on it.
2. Stage 2's ONCE-or-flag check (rule 3) goes at its next rewrite; slots
   written before 2026-12-13 without the flag still return a power-up to FEL.
3. Measure redirect-word retention across a WDT0 reset on port 3-1 before
   relaxing rule 5, and narrow the gate's refusal to the word that ROM `0x20`
   reads (`0x070501d4`); that change needs a first-stage write.
