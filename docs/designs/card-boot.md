# Autonomous card boot that always returns the board to FEL

**Status: design.** No code, card write or board run belongs to this design
yet. It builds on the first-stage gate that the port 3-3 card has held since
2026-11-12 ([card-fel-recovery.md](card-fel-recovery.md)), the WDT0 chain
analysis in [card-boot-chain.md](card-boot-chain.md), the slot layout in
[boot-slots.md](../boot-slots.md) and the resident OS bundle in
[autonomous-card-os.md](autonomous-card-os.md).

The goal is a board that powers on and runs a SunstoneOS image from its
microSD card with no host. The test runner (`tools/board.py`) needs the
opposite: every board it serves must reach FEL, the boot ROM's USB loader,
whenever it resets the board. Nobody can remove a card or replug a board, so
a card boot that never gives control back would lock the runner out of that
board. This design shows that a bootable card does receive control at every
reset, and specifies how the card boot always hands control back.

Terms used throughout:

- **First stage.** The image that the ROM loads from the card into SRAM at
  `0x47000`: the pinned boot0 (SHA-256 `829ea8e3…`) with its initial branch,
  length and checksum changed, followed by the gate.
- **Gate.** 756 bytes of AArch32 code at `0x83000`, at the end of the first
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
   words. An image that ends normally branches to ROM `0x20` instead,
   which skips the FEL input sample and the boot media
   ([watchdog.md](../watchdog.md#choose-the-boot-input-guard-from-the-reset-path)).
   A watchdog reset of a hung image, the runner's session reset and a
   power-up all start at the reset vector `0x44`.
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
   `0x2a7c`). The stock boot0 (`0x3c000` bytes) and the first stage
   (`0x3c400` bytes) are both longer, and the bit is unread, so a first stage
   with a valid header and a damaged body may run.
7. **The ROM honours no RTC FEL request.** The vendor request `0x5aa5a55a`
   in GP2 is tested by boot0 (`829ea8e3@0x4a990`) and by the gate. The ROM
   never reads GP2, so the request works only when card code honours it.

**Conclusion.** With a valid header at sector 16, 256 or 2064, card code runs
before FEL at every reset the runner uses. The board reaches FEL only when
that code branches to ROM `0x20`, or when a watchdog arming it leaves live
resets the board into code that does. Two card boots on port 3-3 did neither
(2026-11-13, `1794619098327285673-8466a823`, and 2026-11-14,
`1794675338482809309-27c7ed0f`); each needed a user replug.

## The installed gate returns every warm reset to FEL

The gate reads GP2 and the marker and decides before boot0 runs:

| State at gate entry | Decision |
| --- | --- |
| GP2 holds the vendor request `0x5aa5a55a` | Clear it, disarm WDT0, branch to ROM `0x20` (FEL) |
| GP2 holds the boot-once value | Cold path once: record, disarm WDT0, arm `0xb1`, enter boot0 |
| Marker low half zero (VDD_RTC was lost) | Cold path: set the marker, disarm WDT0, arm `0xb1`, enter boot0 |
| Marker set, no request or boot-once value | Warm path: store a warm record in GP2, disarm WDT0, branch to ROM `0x20` |

The marker is set by the gate's cold path or by the runner at its first
contact, so without a boot-once value the card boots at most once per power
epoch. The runner also clears a leftover boot-once value at first contact.

The board queue's session records for port 3-3 from 2026-11-12 to 2026-12-08
hold 58 watchdog returns and 58 first contacts that passed through the warm
path, and none failed to return. Twenty of those returns followed images that
had written the card (`storage_boot_area` or `storage_scratch`), so the ROM's
card read works after SunstoneOS's SD driver has used the card.

Every card boot that went past the gate is listed below:

| Card boot | Epoch started by | Last WDT0 mode write before the stop | Returned |
| --- | --- | --- | --- |
| Boot-once, 2026-11-13 | WDT0 expiry | Stage 2's `0x41` over the gate's counting `0xb1`, after boot0 | No |
| Power-up, 2026-11-13 (`1794643114289036712-ab8b9952`) | Power-up | The gate's `0xb1` from mode 0, before boot0 | Yes |
| Boot-once, 2026-11-14 | WDT0 expiry | Stage 2's `0x41` after its own disarm, after boot0 | No |
| Power-up, 2026-12-08 (`1796717516668170210-162af04e`) | Power-up | The gate's `0xb1` from mode 0, before boot0 | Yes |

In the 2026-12-08 power-up, stage 2 recorded a failed slot load (status 4,
step `0x0a`) and parked; the gate's arming reset the board into the warm path.
In both failures stage 2 wrote the arming that was live when the reset was due.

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
   measured at the RC rate on port 3-1). boot0 never accesses WDT0 (no
   literal of `0x0205xxxx`;
   [boot0 analysis](../vendor-firmware/boot-rom-and-boot0.md#boot0-takes-the-same-path-after-a-watchdog-reset-as-after-a-power-up)).
   Stage 2 and the OS write only the restart key; neither writes the mode,
   configuration or output register, and neither disarms. Every stage ends
   either by branching to ROM `0x20` or by ceasing restarts, after which the
   arming expires within 18.2 s and the reset enters the gate's warm path.
3. **A card on a bench board holds only images that end by themselves.** A
   host power loss cold-boots the card without warning, as on 2026-12-08. An
   image that restarts WDT0 indefinitely would then hold the board until it
   fails, so a bench slot holds an image whose session bounds its lifetime,
   such as the resident completion diagnostic
   ([resident-fel.md](resident-fel.md)). An unbounded image needs a host
   request to stop it (open work).
4. **Card writes put the ROM's header last.** See
   [Writing and removing the first stage](#writing-and-removing-the-first-stage).
5. **The runner guards the gate's preconditions.** It already sets the marker
   and clears a boot-once value at every first contact, and refuses a
   boot-once run while `tools/boot_chain.py` names an unproven stage. It must
   also refuse, on a port whose card holds the gate, any image whose launcher
   writes the ROM redirect words: `platform/a733-smp/launch.c` and the
   storage, device and observer launchers write `0x070501c0` and GP2 before
   arming WDT0.

Under rule 2 a card boot has the same WDT0 history as a FEL returning session
on port 3-3: one arming from mode 0, boot0's board setup and DRAM training,
restarts by the image, then expiry. Each element has a board record:

| Element | Record |
| --- | --- |
| An arming from mode 0 expires after boot0's board setup and DRAM training, in an epoch started by a WDT0 expiry | 46 returns on port 3-3 with gate record `0x0c0240b1`, each from a session in which the runner's reset was followed by the FEL DRAM wrapper running boot0's routines, the host's `0xb1`, the image's restarts and expiry |
| The gate's arming, made before a full boot0 run, expires after stage 2 has restarted it | Both power-up card boots in the table above |
| The gate's arming expires in an epoch started by a WDT0 expiry | Port 3-1 only (`1794675168534838087-526c0fd2`, 18.158 s); stage 0 below measures port 3-3 |
| boot0 leaves the WDT0 clock on the RC oscillator | The 2026-12-08 port 3-3 contact read `LOSC_CTRL` `0x401c`, bit 0 clear, after boot0 had run; boot0's only clock-source store switches only when bit 0 reads set |

The only combination without a record is the gate's arming, written before a
full boot0 run, expiring in an epoch that a WDT0 expiry started: the boot-once
path. Stage 2 of the qualification measures it.

Rule 2 removes the one factor shared by both failures, a mode write by stage 2
after boot0. It costs hang recovery time: a hung card image resets after at
most 18.2 s instead of 4.5 s. A shorter interval would need an arming after
boot0, which is the unmeasured case that failed twice.

### Code changes the rule requires

- **Stage 2** (`boot/a733/stage2/loader.c`) drops `arm()` and keeps its
  restarts. The resident contract it publishes names mode `0xb1`,
  configuration 1 and output 2, with `expires_at` 16 s after its last
  restart. Its finish paths keep their ROM `0x20` return or park.
- **The resident OS** admits that contract when entered from the card, and
  its stop writes no WDT0 mode; it ends renewal.
- **`tools/boot_chain.py`** models a card chain with exactly one arming, the
  gate's. `unproven()` then names only the boot-once row until stage 2 of the
  qualification passes. `checks/stage2-session.py` and the stage-2
  instruction models fail on any write to `0x02050010`, `0x02050014` or
  `0x02050018` after the gate.
- **The raw-extent writer** (mode 10 of `apps/storage-write-test`) writes the
  header sector last and the runner refuses redirect-writing images on a
  gated port (rule 5).

### Failure modes

| | Condition | Result | Basis |
| --- | --- | --- | --- |
| F1 | No valid header at sectors 16, 256 or 2064 | ROM enters FEL | ROM steps 4 and 5 |
| F2 | A ROM redirect word is nonzero at a warm gate entry | The gate records `0x82` and parks with WDT0 as found; the board stays off USB until a power loss | Gate source, `refuse`; every recorded contact read zero; rule 5 removes the known writers |
| F3 | The gate's arming does not read back | The gate enters FEL instead of boot0 | Gate code `0x86` |
| F4 | A hang in boot0, stage 2 or the OS | The arming expires within 18.2 s; the warm path enters FEL | Rule 2; elements in the table above |
| F5 | The gate's arming does not expire after boot0 in an epoch started by a WDT0 expiry | The board parks until the next power loss; the power-up cold boot then returns through the measured power-up path | Unmeasured; stage 2 of the qualification is the first run exposed to it |
| F6 | A healthy image restarts WDT0 indefinitely | The runner cannot reach the board while the image runs | Rule 3 |
| F7 | A first-stage write is interrupted | The header is absent (FEL) or the complete new image is present | Header-last order |
| F8 | Power is lost during a card boot | The next power-up repeats the cold path; the boot path writes nothing to the card | Stage 2 and the OS card path issue no card write |

A hang without a host ends in FEL, where the board waits for a power cycle.
A robot that should reboot itself after a hang needs a host-presence word
separate from the marker, so that a warm reset can boot the card when no host
has made contact in that epoch. That is a later decision.

## What is written where

Sectors are 512-byte card sectors. The port 3-3 card (CID
`2750485344333247120000029d014c47`) holds this layout; the 2026-11-14
capture and writes D1 and D2 recorded its current contents.

| Sectors | Contents | Constraint |
| --- | --- | --- |
| 0 | MBR, one FAT32 partition at sector 139,264 | Unchanged by the boot path |
| 16..497 | First stage, 246,784 bytes, SHA-256 `15bffc5a…` (gate `9a0c4b9d…`) | The ROM's first candidate |
| 256 | Inside the first stage | boot0 body bytes; the pinned boot0 holds the magic only in its own header; the ROM's second candidate |
| 2064 | Unused boot area | Must hold no `eGON.BT0` header; the ROM's third candidate; not yet captured |
| 8192 | Slot A header | [boot-slots.md](../boot-slots.md) |
| 16384 | Slot B header | Zero today |
| 24496..24499 | boot0 parameter region | Must stay invalid; boot0 trains from it when valid |
| 24576 | boot0's second TOC1 location | Must hold no TOC1 |
| 32800.. | TOC1 package with the stage-2 monitor, at most 8,160 sectors | The armed-stop diagnostic build today |
| 40960.. | Slot payloads | Allocation record |
| 139264.. | FAT32 scratch partition, 60,928,000 sectors | `scratch-cards.json` |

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

### Writing and removing the first stage

The ROM may not verify the body (step 6), so every write order keeps either
no valid header or a complete image:

1. Write sector 16 as zeros and read it back. The card is now unbootable at
   sector 16.
2. Write sectors 17..497 and read them back.
3. Write sector 16 and read it back.

Removing card boot takes one write: sector 16 as zeros. The ROM then finds no
header at sector 16, none at sector 256 (boot0 body bytes) and, once a capture
confirms it, none at sector 2064, and enters FEL. This one-sector write replaces the
482-sector restore that is prepared under
`~/.cache/sunstoneos/build/card-boot-1111/restore-1113/`. Slots and the TOC1
keep their existing order: payload first, header last.

## Coexistence with the scratch partition and backups

- **Separate write classes.** Scratch writes (`SSBW0004`) admit CMD25 only
  inside the partition at 139,264 for this CID, so they cannot reach the boot
  area. Boot-area writes use `storage_boot_area` with mode 10, whose ranges
  end below the partition start.
- **Backup before every boot-area write.** Goal section 4 requires a host
  backup of the card and the backup-first update path with slot fallback. The
  card holds nothing of value in its partition, so the backup covers the boot
  area, sectors 0..139,263. A read-only capture immediately before each write
  supplies the backup hash that the OS re-reads and compares before its first
  write.
- **Slot fallback.** A new image goes into the slot that is not current, with
  a higher generation, so the other slot remains the fallback.
- **Port 3-1 stays without card boot.** Its card has no first stage and its
  board is the control for every FEL-only measurement. One board therefore
  always enters FEL without depending on card code.

## Qualification stages

Each stage is one board run per stated cause, stops at the first miss, and
reuses the records above.

### Stage 0: no card boot and no card write

- **Host.** Implement the code changes listed above; the checks show one
  arming per card chain and no WDT0 configuration write after the gate.
- **Board, read-only capture on port 3-3** of sectors 0, 16..511,
  2048..2079, 8192, 16384, 24496..24499, 24576, 32800..32895 and 40960. It
  confirms the layout table and that sector 2064 holds no header.
- **Board, FEL-only `--rearm-expiry gate` on port 3-3**
  ([board-runner.md](../board-runner.md#wdt0-re-arm-expiry-test)). The
  runner's `0x41` expiry resets the board through the warm path. The gate's
  code, built with the proof policy `0xb1`, then runs from SRAM through the
  FEL execute command, disarms WDT0, arms `0xb1` and returns to FEL, and the
  runner waits for that arming to expire. This measures the gate's arming in an epoch
  started by a WDT0 expiry on port 3-3.

This stage cannot strand a board. Each reset in it passes only through the
gate's warm path, which has returned in every recorded case. If the arming
under test never fires, the board is still in FEL on the same instance at the
deadline, and the runner disarms WDT0 there.

Budget for the expiry run, from the measured figures: first contact 1 s;
session reset and warm return 4.5 + 2 s; upload and arming 1 s; expiry 18.2 s
and enumeration 2 s; report 1 s; 29.7 s in all. The runner's wait ends 10 s
after the nominal 16 s interval, 26 s after the arming.

### Stage 1: card writes, no card boot

Install a restart-only stage 2 built to stop before OS entry in the TOC1 at
sector 32800, then a self-ending OS image (the completion diagnostic) in slot B
with a generation above slot A's. Each write follows the backup and ordering rules above; the
first stage stays as it is. This stage proves the card holds the intended
bytes: read-back hashes and an unchanged sector 0.

The runner never boots the card in this stage, because its marker is set at
every contact and the gate's warm path reads neither the TOC1 nor the slots.
A host power loss during this stage would cold-boot the new stage 2 under the
gate's arming, the path that returned in both power-up records.

### Stage 2: one boot-once card boot to stage 2's stop

The stage 2 installed in stage 1 is the `A733_STAGE2_STOP_ARMED` build,
revised to park before OS entry with no WDT0 write in every cold boot. One
`--boot-once-slot` run boots it.
This measures failure mode F5 and is the first run that can strand a board.
It runs only after stage 0 passes on port 3-3. A miss leaves the board parked
until the next power loss; the power-up cold boot then returns through the
measured power-up path. That power loss also clears the stage-2 progress
words, so a miss yields only the time of loss.

Prediction: GP2 `0x0c024041` (the warm record with the runner's mode), the
marker `0x16aa16aa`, TAG `0x53320001`, LAST at the stop step and FAULT 0.

Budget from the runner's arming: `0x41` expiry 4.5 s; card read and gate
under 0.1 s; boot0 with DRAM training 5.1 s; stage 2 open, load and checks
about 1 s, restarting WDT0 after each read. Stage 2 then parks; the arming
expires 18.2 s after the last restart, and the warm path and enumeration take
2 s. The board returns about 31 s after the
arming. The deadline is 4.5 + 0.5 + 30 (stage 2's load bound) + 18.2 + 10 =
63.2 s, rounded to 64 s.

### Stage 3: one boot-once card boot into the OS

One TOC1 write, under the same rules, replaces the stopping build with the
normal restart-only stage 2. One boot-once run then enters the slot B image, which restarts WDT0
from its supervisor, completes its work and stops renewing. This proves card
entry of the resident OS and its supervised stop. The deadline adds the
image's session bound S to stage 2's: 64 + S seconds.

### Stage 4: autonomous power-on

The runner cannot remove power, so the power-on boot is recorded when it
happens: at the next host power loss the board cold-boots the card, runs the
stage 3 image and returns through the gate. The runner's first contact then
reads the gate's cold record, the stage-2 progress words and the OS result
from the RTC words. This record qualifies autonomous boot.

## Open work

1. A host request that stops an unbounded image: the OS grants USB0 and, on a
   host command, writes the vendor request to GP2 and ends renewal, so the
   reset takes the gate's request path.
2. A host-presence word, separate from the marker, if a robot without a host
   must reboot its card image after a hang.
3. Measure redirect-word retention across a WDT0 reset on port 3-1 before
   relaxing rule 5, and narrow the gate's refusal to the word that ROM `0x20`
   reads (`0x070501d4`); that change needs a first-stage write.
