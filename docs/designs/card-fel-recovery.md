# A retained first-stage request selects FEL before card loading

**Status: SRAM proof passed, first-stage gate installed on microSD, and
warm-return plus boot-once and earlier-format power-on boots qualified on
hardware.** The gate has executing host checks (`checks/card-fel-recovery.py`).
On port 3-3, the SRAM proof executed the gate through the boot ROM's FEL
execute command, consumed the Real-Time Clock (RTC) request, left Watchdog
Timer 0 (WDT0) re-armed, and reached a new FEL instance in 0.537 s. The revised
gate was then installed on port 3-3's scratch card on 2026-11-12 (steps A–E
below) and verified across warm watchdog returns, runner-requested boot-once
runs on ports 3-1 and 3-3, and an autonomous power-on boot on port 3-3 with the
earlier slot format ([evidence](../evidence/card-fel-recovery.jsonl) and
[card-boot.md](card-boot.md)). Autonomous power-on qualification with the
current sparse-slot loader remains open.

## The first stage consumes the vendor request

RTC general-purpose register 2 (`GP2`) lives at `0x07090108`. The vendor FEL
request value is `0x5aa5a55a`, defined in U-Boot revision
`b791be842935b27268ae3d00e943a9075495f30a` (`arch/arm/mach-sunxi/rtc.c`), where
`sunxi_board_run_fel()` writes it with barriers and readback before resetting.
The `sun60iw2` headers place the RTC block at `0x07090000` with general-purpose
registers starting at offset `0x100`.

The pinned `boot0` binary (SHA-256
`829ea8e3b65d71a02f2d0e094bc073de3a10869f948f62db49dbf023d07fabe3`) checks that
request at `0x4a990` (called from main at `0x5e1ae`), clears index 2 at
`0x4aa08`, completes cache cleanup, and branches to ARM ROM entry `0x20` at
`0x48ec6`. Its initial helper loop reads and prints eight RTC words without
clearing them.

SunstoneOS's early first-stage gate runs before `boot0` performs any board
setup, DRAM initialization, or storage read. It is stackless,
position-independent AArch32 code
([source](../../boot/a733/card-fel-gate.S)). When `GP2` does not hold the
vendor request, the gate checks the boot-once value, the serving OS's running
value (bounded by the boot-loop window), the one-shot DRAM retrain request, and
finally the cold-boot marker to choose between `boot0` and FEL. Both the
request path and the warm path require the Memory Management Unit (MMU) and
data cache to be off and all three ROM redirect words (`0x070501c0`,
`0x070501c4`, `0x070501d4`) to be zero. If any of those checks fail, the gate
records a refusal code and parks in a `WFI` loop because branching to ROM
`0x20` is unsafe. Otherwise the gate disables and invalidates the instruction
cache, applies its appended WDT0 policy word with readback, stores its gate
record with barriers and readback, invalidates the branch predictor, and
branches to ARM ROM `0x20`. A watchdog refusal records the failed step and still enters FEL.
Step 6 checks the mode after the write, so a refusal there leaves the
watchdog state unconfirmed. An unconfirmed record write also enters
FEL with a failure code. The gate changes no voltage, clock, or secondary-CPU
power policy.

The WDT0 policy is a 32-bit word immediately following the gate code, loaded
PC-relatively so every build executes identical code bytes. Policy `0` disarms
WDT0 and is appended to the card first stage so FEL stays open without a
watchdog reset. A nonzero policy word is a WDT0 mode that the gate writes (first
disarming, then writing the keyed mode and restarting with key `0xa57` through
`WDT_CTRL`, A733 manual §8.3.6.4). The SRAM proof appends `0xb1` (enabled,
16 s, the largest interval in §8.3.6.6). Before applying a nonzero policy, the
gate requires a recognized WDT0 mode (`0`, `1`, `0x41`, or `0xb1`),
system-reset configuration (`1`), and reset output (`2`). Disarming skips those
checks because WDT0 configuration and output after every reset type are not
required for safe disarm.

On every path the gate writes progress and its final record to `GP2`
(`0x07090108`) with stage `0x0c02` in bits 31–16 and status flags or codes in
bits 15–0 ([constants](../../include/a733_card_fel_gate.h)), followed by
`DSB SY`. Leaving `LAST` (`0x07090104`) untouched preserves the breadcrumb or
stop record of the image that triggered the reset (including `reboot usb`,
deadline, and `CRITICAL`-thermal stops). The first progress store overwrites
the incoming request. The gate also leaves `FAULT`, `ESR`, `ELR`, and `FAR`
unchanged. Older builds before that change (such as port 3-3's `15bffc5a…`
first stage) wrote requested-path progress to `LAST` ending at `0x0c020005` and
cleared `GP2`.

| Value | Meaning |
| --- | --- |
| `1` | Request matched and gate entered |
| `2` | Watchdog mode, configuration, and output checked |
| `3` | WDT0 policy applied and read back (`0` for card, `0xb1` for proof) |
| `4` | Request cleared and read back as zero (historical pre-record path) |
| `5` | Before branching to ROM `0x20` (historical pre-record path) |
| `0x81` | Refused because MMU or data cache was enabled |
| `0x82` | Refused because a ROM redirect word was nonzero |
| `0x83` | Re-arm refused due to unrecognized watchdog mode, configuration, or output (FEL still entered) |
| `0x84` | Record readback differed after the store (FEL still entered) |
| `0x86` | WDT0 mode readback differed from the policy (FEL still entered) |

The captured ROM's forced-FEL entry at `0x20` skips BOOT-pin sampling while
still checking the second software redirect at `0x070501d4`, so all redirect
words must stay zero. The ROM never reads `GP2`, leaving the FEL-versus-card
decision entirely to the gate.

## A warm reset cannot enter the gate

The A733 manual places `CPU_SUBSYS_CTRL` at `0x08000000` (§5.1.5). Its CPU0
control registers separate execution state from reset address.

| Register | Address | Documented role |
| --- | --- | --- |
| `CLU0_CPU0_CTRL_REG` | `0x08001000` | Bit 0 selects `AA64NAA32` at processor reset (§5.1.6.6) |
| `CLU0_RVBARADDR0_L` | `0x08001004` | Low reset-address bits for AArch64 execution (§5.1.6.7) |
| `CLU0_RVBARADDR0_H` | `0x08001008` | High reset-address bits for AArch64 execution (§5.1.6.8) |

The Cortex-A55 Technical Reference Manual (§B2.93) defines `RVBAR_EL3` as
read-only, derived from `RVBARADDR` for AArch64 entry, whereas the AArch32
reset vector depends on `SCTLR.V` and `VINITHI` (§B1.81). Vendor BL31, TF-A,
and SunstoneOS's `cpu_start.c` all select AArch64 before using `RVBAR`. An
AArch32 warm reset therefore cannot jump to a gate in DRAM, so the RAM proof
runs the gate directly in SRAM without a warm reset.

## The RAM proof executes the gate from SRAM

On a card boot, the ROM loads the first stage into Static RAM (SRAM) and runs
it in AArch32 with the MMU off. The ROM's FEL `exe` command does the same for
an uploaded binary. Earlier SRAM probing at `0x52000` ran in AArch32 supervisor
mode with `SCTLR = 0x00c51838` (MMU and data cache off, instruction cache on;
see [SRAM probe result](../boot.md#sram-probe-result)). The proof therefore
uploads and runs the gate at `0x52000`.

The proof Executable and Linkable Format (ELF) image
([sources](../../apps/card-fel-recovery/)) contains two read-only segments. The
first places the gate code at `0x52000` followed by policy word `0xb1`. The
second places a 96-byte profile at `0x52400` carrying version `5`, the gate
address and code length (bounded by `GATE_LIMIT = 1020` bytes so code plus
4-byte policy fit in two 512-byte sectors), RTC stage `0x0c02`, expected
request-entry record flags (`WARM | REQUESTED = 0x4800`, replacing version 4's
`LAST` value `5`), WDT0 policy `0xb1`, and the code's SHA-256. Runner admission
([tools/card_recovery.py](../../tools/card_recovery.py)) requires an AArch32
executable with entry `0x52000`, segments inside `0x52000..0x52d80`, code
matching the profile hash, and policy `0xb1`. The packaged card first stage
uses the exact same code followed by policy `0`. The proof holds no storage,
DRAM, clock, or power-rail authority, and the runner skips DRAM initialization.

The runner executes five steps for the SRAM proof.

1. Reset the board to a fresh FEL instance and upload both loads using `write`.
2. Clear the breadcrumb words and arm WDT0 in mode `0x41` (4 s interval).
3. Write the run tag to `0x07090100` and the vendor request to `0x07090108`,
   reading both back.
4. Execute `0x52000`, bounding that USB transaction to 2 s.
5. Wait for a new FEL instance, read `GP2`, then read WDT0, disarm WDT0, and
   read the breadcrumb words in one command.

Although FEL `write` leaves the instruction cache on, the reviewed `sunxi-fel`
binary (built with `patches/sunxi-a733-sram.patch`, SHA-256
`4a54cdc179baafbdecac47eb85714c3745d6d9952e05b482c7016afd4b22bf3e`) clears
`SCTLR.I` and invalidates the instruction cache before every register access,
including step 3 right before `exe`. The gate also disables and invalidates the
instruction cache itself. The runner refuses any other FEL binary and executes
a frozen copy.

When the gate branches to `0x20`, the board re-enters the ROM from inside the
`exe` handler. On hardware, the ROM sent USB status before running the code,
completing the transaction in 0.013 s. If a disconnect drops that status, the
runner ends the transaction after 2 s. In the captured ROM, both `0x20` and the
reset vector `0x44` converge on the same FEL routine (`0x2514` with `r0 = 0x7f`),
re-initializing clocks, USB, and the FEL loop (`0x1061c`). Earlier DRAM
recovery runs (`1794485680312692366-e77f3e34`) reached the new instance 1.79 s
after launch with WDT0 still reading `0x41`. The runner therefore accepts
either normal completion or a disconnect/2 s timeout specifically for this armed
`exe` command, sends nothing more to the old instance, and waits for a new USB
instance.

Policy `0xb1` keeps the board recoverable if the ROM fails to re-enumerate,
because WDT0 expires 16 s after gate entry and resets the board back to FEL
while preserving RTC words. The runner distinguishes the two outcomes by the
first WDT0 mode read and elapsed time.

| Outcome | WDT0 mode read first | Instance after execute | Runner result |
| --- | --- | --- | --- |
| ROM re-enumerated | `0xb1`, still counting | under 16 s | `returned`, then WDT0 disarmed over FEL |
| No re-enumeration | `1`, the reset remnant | 16 s or more | `watchdog-reset`, proof failed |

Passing requires the first row plus `GP2 = 0x0c024841` (`WARM`, `REQUESTED`,
and entry mode `0x41`), cleared `LAST`, matching run tag, zero `FAULT`, and
WDT0 mode `0` after disarm. Any other receipt fails the proof, and a normal
return with an invalid receipt quarantines the instance. Because ROM FEL entry
clears SRAM `0x44000..0xf4000`, the runner reads no SRAM after return.

Host checks in `checks/card-fel-recovery.py` run the actual gate bytes at both
`0x52000` and card address `0x83000` with both policies, instruction cache on
and off, and the packaged card sector, covering every refusal, readback
failure, cold path, boot-loop bound, and cache helper. `checks/board-runner.py`
models the `exe` disconnect, 2 s bound, command ordering, both outcomes, and
invalid receipts.

The qualified run used a 60 s budget (`finish_by` 55 s, 3 s native progress
window). The worst-case time budget below derives its baselines from the
measured DRAM recovery run above.

| Stage | Re-enumerated (s) | Not re-enumerated (s) | Basis |
| --- | --- | --- | --- |
| Preparation and reset to fresh FEL | 15 | 15 | Measured 6.0 |
| Upload | 1 | 1 | Measured 0.01 per load |
| WDT0 and request arming | 0.5 | 0.5 | Measured 0.05 |
| Gate execution | under 0.001 | under 0.001 | About 120 instructions |
| Execute transaction end | 2 | inside the WDT0 interval | Runner limit |
| WDT0 interval from gate entry | none | 16 | Policy `0xb1` |
| ROM to a usable new instance | 5 | 5 | Measured 1.79 after re-entry, 1.9 after a WDT0 reset |
| Capture and WDT0 disarm | 1 | 1 | Measured 0.03 |
| Total | 24.5 | 38.5 | |

In the re-enumerated path, execute end, USB enumeration, and capture take at
most 8 s of the 16 s WDT0 interval, leaving an 8 s margin to disarm WDT0. The
initial 4 s `0x41` interval covers arming and execution (about 0.05 s). These
are test-budget limits rather than measured cold-boot latency.

## Integration after the proof

Autonomous card boot runs only after a confirmed cold power-on or an explicit
allowed request (`A733_CARD_FEL_BOOT_ONCE`, `A733_CARD_FEL_RETRAIN`, or a
serving OS's `A733_CARD_FEL_RUNNING` within the boot-loop window). Every other
warm reset, including an unserved watchdog expiry, enters FEL so a hung image
cannot trap the board in an endless card-boot loop.

The A733 exposes no retained hardware reset-cause register in its PRCM (§4.2.4)
or RTC (§9.1.6) inventories. RTC `0x07090160[13]` reports only the current
reset level (§9.1.7.16), `0x070901f4[3]` enables the power-on reset output
(§9.1.7.21), WDT `0x02050004[0]` is an interval-interrupt flag, and RTC
`0x07090304` holds ROM progress (see
[the reset audit](../watchdog-reset-evidence.md)). Vendor U-Boot
(`board_sun60iw2.c`) issues watchdog software resets without reading a cause
latch, and although its AXP8191 driver decodes PMIC register `0x50[2:0]`, the
gate cannot reach the PMIC before `boot0` initializes `S_TWI0`.

Like the vendor Linux RTC driver (`bsp/drivers/rtc/rtc-sunxi.c`, revision
`2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`, lines 1018–1041), SunstoneOS
detects cold power-on with a software marker in the `VDD_RTC` power domain. RTC
registers below offset `0x300` retain their contents across system and watchdog
resets as long as `VDD_RTC` stays above 0.7 V (manual §9.1.4.4 and §9.1.6).

SunstoneOS uses `IC_CHARA_REG` at `0x070901f0` (§9.1.7.20), which resets to
`0x00000000` on `VDD_RTC` loss. Writing key `0x16aa` in bits 31–16 latches
`0x16aa` into bits 15–0 (reading back `0x16aa16aa`). Neither the captured ROM
(which accesses only RTC offsets `0x120`, `0x15c`, `0x160`, `0x16c`, `0x304`,
`0x310`, and `0x328`) nor the pinned `boot0` references `0x070901f0`.

The cold-boot predicate is `0x070901f0[15:0] == 0`.

| Reset kind | `0x070901f0` at gate entry | Gate decision |
| --- | --- | --- |
| Power-on after `VDD_RTC` fell below 0.7 V | `0x00000000` | Cold path: set marker, arm WDT0 `0xb1`, enter `boot0` |
| WDT0 reset after the marker was set | `0x16aa16aa` | Warm path: FEL |
| ROM `0x20` re-entry or FEL launch | Unchanged (gate does not run) | None |
| Power interruption too short to discharge `VDD_RTC` | `0x16aa16aa` | Warm path: FEL |
| Any other value | Unknown | Warm path: FEL |

The marker must be set in every power epoch before the first reset that can
reach the card. Both the gate's cold path and the host runner at its first FEL
contact write `0x16aa16aa` to `0x070901f0`. Any false warm classification fails
safely into FEL, whereas a false cold classification would require clearing
the marker without a `VDD_RTC` power loss. Step A below confirmed on hardware
that `0x070901f0` reads `0` at first contact after power loss, reads
`0x16aa16aa` after the keyed write, retains `0x16aa16aa` across a WDT0 reset,
and cannot be cleared by software.

The early gate is packaged onto the pinned `boot0` by modifying only its
initial ARM branch, header length, checksum, and two appended sectors
(`tools/card-fel-image.py`), leaving `boot0`'s stock storage loader unchanged.
The initial 2026-11-12 gate revision was 688 bytes, and the current gate (with
the boot-loop bound, retrain support, and SRAM timeline recording) stays within
the same 1,020-byte `GATE_LIMIT` budget plus 4-byte policy word so the packaged
first stage remains 246,784 bytes (`0x3c400`, sectors 16..497, inside the ROM's
`0xa7800` limit). Source identities and offsets are recorded in
[the recovery inventory](../vendor-firmware/data/card-fel-recovery.json).

## One card boot under test control

Software cannot clear `IC_CHARA_REG`. On 2026-11-12, writing `0x16aa0000` to
`0x070901f0` at first contact left the register reading `0x16aa16aa` (entry
`1794507398722683063-15ee0c89`), matching §9.1.7.20. Because a test run cannot
make a warm reset look cold, the runner requests one card boot by writing
`A733_CARD_FEL_BOOT_ONCE` (`0xb0070c02`) to `GP2`.

1. The runner writes `0xb0070c02` to `GP2` and resets the board.
2. The gate recognizes `0xb0070c02` and takes its cold path with the marker
   set. It overwrites `GP2` with its cold record (`0x0c02` in bits 31–16,
   `COLD | ONCE = 0x9000`, and the entry WDT0 mode in bits 7–0) and verifies
   readback. Only after readback matches does it disarm WDT0, arm WDT0 for 16 s
   (`0xb1`), and branch to `boot0`. If readback fails, the gate takes the warm
   path into FEL.
3. Stage 2 verifies that cold record with WDT0 at `0xb1`, restarts WDT0, clears
   `GP2` with readback, restarts WDT0 after every card read, and keeps the
   gate's `0xb1` arming when entering the OS.
4. Before the supervisor marks the OS healthy, a reset with a cleared
   `GP2` and a warm marker returns to FEL. Once the supervisor writes
   `RUNNING`, a watchdog reset can start the card again. The
   [boot-loop bound](card-boot.md#the-boot-loop-bound) limits retries.

At first contact, the runner clears any leftover boot-once or running value in
`GP2` so an interrupted request cannot unexpectedly boot the card on the next
reset. `checks/card-fel-recovery.py` verifies boot-once transitions from WDT0
modes `0x41`, `0xb1`, and `1`, return to FEL on the next reset, refusal when
`GP2` fails readback, and rejection of neighboring values.

## Installing the first stage on the port 3-3 card

**Status: installed on 2026-11-12.** Steps A through D passed under user
write approval through the coordinator, and step E returned through the gate
with a WDT0 mode byte that revealed hardware behavior documented below
([evidence](../evidence/card-fel-recovery.jsonl)). At install time, port 3-3's
scratch card (CID `2750485344333247120000029d014c47`) held one FAT32 partition
starting at sector 2048 for 61,065,216 sectors, leaving sectors 1..2047 outside
any partition (later re-laid out to start FAT32 at sector 139,264 for slots;
see [card-boot.md](card-boot.md)).

### Code for the install

- **Gate revision with the cold-boot predicate.** A vendor request still
  selects FEL. Without a request, `0x070901f0[15:0] == 0` selects the cold path
  and any other value selects the warm path to FEL. The warm path disarms WDT0
  and branches to ROM `0x20`, skipping the pre-arm configuration and output
  checks so a watchdog reset never parks the gate. The cold path writes
  `0x16aa16aa` to `0x070901f0` with readback, disarms and arms WDT0 for 16 s
  ([card-boot-chain.md](card-boot-chain.md)), and branches to `boot0`'s reset
  stub at `0x47b00`. A failed marker readback takes the warm path to FEL.
- **Gate record.** Every path leaves `LAST` and `FAULT` untouched so a hung or
  stopped image's records survive the reset. The gate writes its 32-bit record
  into `GP2` (`0x07090108`, defined in
  [a733_card_fel_gate.h](../../include/a733_card_fel_gate.h)), which never
  equals `0x5aa5a55a`.

  | Bits | Meaning |
  | --- | --- |
  | 31–16 | Stage tag `0x0c02` |
  | 15 | `COLD`: a cold path ran in this power epoch |
  | 14 | `WARM`: the latest entry selected FEL |
  | 13 | `UNMARKED`: the cold path's marker write failed readback |
  | 12 | `ONCE`: the cold path ran because `GP2` held `0xb0070c02` |
  | 11 | `REQUESTED`: the latest entry found `0x5aa5a55a` (set only with bit 14) |
  | 10–8 | Refused watchdog step (`3` or `6`, or `0`) |
  | 7–0 | WDT0 mode byte read at gate entry |

  Stage 2 consumes a cold record (`COLD` set, `WARM`, `UNMARKED`, and refused
  step clear) with WDT0 at mode `0xb1`, configuration `1`, and output `2`. It
  restarts WDT0, clears `GP2` with readback, restarts WDT0 after every SD read,
  saves the record in report word `reserved1[22]` (offset 368 at `0x47008200`;
  [monitor notes](../../boot/a733/stage2/README.md)), and keeps the `0xb1`
  arming when entering the OS (writing only the restart key, per rule 2 of
  [card-boot.md](card-boot.md#the-escape-one-arming-per-card-boot)).
- **Runner marker and reads.** At every new FEL instance before its first
  reset, `tools/board.py` reads `0x07090108`, `0x070901f0`, `0x07090160`, WDT0
  configuration and output (`power_epoch`), all eight RTC general-purpose words
  `0x07090100..0x0709011c`, and WDT0 interrupt status `0x02050004` (`contact`)
  before issuing any write. It then clears any gate record and writes
  `0x16aa16aa` to `0x070901f0` if its low half is not `0x16aa`, refusing the
  run if readback fails. When WDT0 reads `0` beside a warm gate record, the
  runner classifies the return from the record's entry-mode byte because the
  gate disarmed WDT0.
- **Warm-entry SRAM proof.** The build produces `a733-card-fel-warm.elf` with
  the same gate code and profile entry `2`. The runner sets no request,
  requires the marker before `exe`, and accepts WDT0 `0xb1`, unchanged `LAST`,
  and `GP2 = 0x0c024041`.
- **Boot-area storage admission.** Descriptor key `storage_boot_area`
  (`tools/storage_bounds.py:admit_boot_area`) admits one write range below the
  partition start, checking backup ranges `0:1` and `16:496` against a scratch
  card whose standing record sets `boot_area` (with candidate and backup
  SHA-256 digests).
- **Raw-extent write.** Mode 10 of `apps/storage-write-test` takes the bounds
  blob and a mode input holding a 512-byte header plus candidate sectors.
  `ss_storage_enable` re-reads and verifies the backup SHA-256 before writing
  in chunks of at most 256 sectors, verifies the readback SHA-256, checks
  sector 0, and re-mounts and unmounts the FAT32 partition read-only as
  `include/sunstone_storage.h` requires.
- **Writer audit.** `checks/rtc-marker-writers.py` fails if any tracked source
  outside the gate and runner references `0x070901f0`.

The 2026-11-12 revised gate occupied 688 bytes, filling two appended sectors
with its 4-byte policy word for a 246,784-byte first stage (sectors 16..497,
SHA-256 `f704f71f00748d58c631e78ca513d9c4fb8750d1e9f565dadeb14253518f3f98`).

### Board steps

| Step | Kind | Card access | Prediction |
| --- | --- | --- | --- |
| A | Predicate reads on one returning image ending in a WDT0 reset | None | `0x070901f0` reads `0` at first contact, `0x16aa16aa` after the runner's write and after watchdog return; `0x07090160[13]` reads `1` each time |
| B | SRAM proof of the revised gate's warm path through FEL `exe` (`a733-card-fel-warm.elf`) | None | New FEL instance within 1 s, `GP2 = 0x0c024041`, WDT0 re-armed to `0xb1`, `LAST` unchanged |
| C | Read-only capture with `apps/sd-backup-probe`, ranges `0:1 16:496 2048:1 24576:1 32800:1` (500 sectors) | Read | Sector 0 matches the restore point, sector 2048 is the FAT32 boot sector, sectors 24576 and 32800 lack TOC1 magic `0x89119800` at byte 16 |
| D | Raw-extent write with `--storage-write` | Write 16..497 | Readback SHA-256 equals the candidate's and sector 0 is unchanged |
| E | One returning image ending in a WDT0 reset | None | Warm-path gate record confirming return through the installed first stage |

### Results of steps A to C

- **Step A** ran on the request-path SRAM proof of the revised gate.
  `IC_CHARA_REG` read `0` at first contact and `0x16aa16aa` after the runner's
  keyed write, after the WDT0 reset, and after the gate's ROM re-entry. WDT0
  configuration and output read `1` and `2` after the WDT0 reset, giving the
  first board measurement of those two registers.
- **Step B** matched its prediction with `GP2 = 0x0c024041`, WDT0 `0xb1` on
  first read, `LAST = 0`, and a new FEL instance 0.518 s after `exe`.
- **Host emulation** of the complete first-stage file from `0x47000` reached
  the gate and produced the predicted request, watchdog-return, and cold
  records.
- **Step C** captured 500 sectors. Sector 0 matched the restore point, sector
  2048 differed only in the volume label from the 2026-11-03 reformats, sectors
  16..511 were all zero, and neither sector 24576 nor sector 32800 held a TOC1
  header.

Step C wrote
`~/.cache/sunstoneos/build/card-boot-1111/card-backup/3-3-boot-area.bin` (500
records of little-endian 64-bit sector number plus 512 bytes) with a manifest.
The approval backup file held the 497 records for sectors `0` and `16..511`.
Installation stops if sector 0 mismatches the restore point or if sector 24576
or 32800 holds a valid TOC1 header.

Step D wrote one extent.

| First sector | Sectors | Bytes | Contents | Restored from |
| --- | --- | --- | --- | --- |
| 16 | 482 | 246,784 | Pinned `boot0` with patched branch, length, and checksum, plus the two gate sectors | Step C records 16..497 |

The OS verified the backup digest before its first write, taking about 1 s to
open the card, under 50 ms for two `CMD25` chunks, and under 10 ms for
readback.

### Predicted boot records

When the ROM finds a valid `boot0` header at sector 16, it copies `0x3c400`
bytes to `0x47000`, and the patched branch enters the gate at `0x83000`.

- **Watchdog return (marker set by runner).** The gate takes the warm path in
  microseconds and branches to FEL, leaving bit 14 and the entry WDT0 mode in
  `GP2`, WDT0 mode `0`, `0x070901f0 = 0x16aa16aa`, and the image's `LAST` and
  `FAULT` words intact. Reading 246 KiB over 4-bit 25 MHz SD adds about 20 ms
  to the 1.79 s ROM re-entry time, and step E budgeted 6 s.
- **Cold power-on (`VDD_RTC` discharged).** The gate reads zero in the marker,
  sets `0x16aa16aa`, arms WDT0 for 16 s, and enters `boot0`. Without a TOC1
  package at sector 32800 or 24576, `boot0` prints `Loading boot-pkg fail`,
  waits 10 ms, and branches to ROM `0x20` (`829ea8e3@0x5e1b8..0x5e1d2`) to
  enter FEL. If the runner does not disarm WDT0 within 16 s, expiry takes the
  warm path back to FEL.
- **Power-on with `VDD_RTC` still above 0.7 V.** Takes the warm path into FEL.

### Results of the write and the first returns

- **Step D** wrote sectors 16..497 in two chunks (16.8 ms) and read them back
  in 6.6 ms with matching SHA-256 and unchanged sector 0. The rail-restore
  helper's return loaded the installed first stage, storing warm record
  `0x0c0240b1`, disarming WDT0, and entering FEL.
- **Step E** returned through the installed gate after a WDT0 reset with warm
  record `0x0c024041` (instead of the predicted `0x0c024001`), showing that at
  gate entry WDT0 still holds the mode armed before the reset (`0x41`), while
  the mode `1` seen later in FEL is written by the ROM. Because bit 0 is set in
  both `0x41` and `1`, the runner's `mode & 1` watchdog-reset check remained
  valid. Reset time dropped to 4.8 s compared with 6.0 s before the install.

### Restoring the card over FEL

Because every predicted path ends in FEL, restoring the boot area needs no card
removal. From FEL, a read-only capture of `0:1 16:496` verifies the installed
bytes, and a raw-extent write in the `restore` direction using step C's records
for `16..497` restores the original zero sectors so the ROM falls straight into
FEL.

The one failure outside this procedure is a defect that halts both the warm and
cold paths before FEL, which requires removing the card. Running step B in SRAM
and emulating the packaged sector at `0x83000` before step D reduces that risk.

### The port 3-3 card stays installed (decision of 2026-11-14)

After the first boot-once run (`1794619098327285673-8466a823`) did not return
and the user replugged the board, the board returned to FEL on its own. A
read-only capture (`1794643114289036712-ab8b9952`) found the card intact.

| Sectors | Contents |
| --- | --- |
| 0 | MBR `16134954`, FAT32 at sector 139,264 |
| 16..497 | First stage `2e33cfa1` |
| 8192 | Slot A header `a6e2ca91` |
| 16384 | Zero (no slot B) |
| 32800 | TOC1 `aa35e632` |
| 40960 | Slot A payload `07b0d8a5` |

The coordinator kept the card installed instead of running the restore writes
because first-contact words showed that cold power-up returns to FEL through
the gate's 16 s WDT0 arming
([card-boot-chain.md](card-boot-chain.md#records-for-the-next-miss)), warm
resets never boot the card while the runner sets the marker, and diagnosing
stage 2 required a valid slot A.

Two prepared but unsubmitted restore writes remain under
`~/.cache/sunstoneos/build/card-boot-1111/restore-1113/`.

| Write | Extent | Candidate | Direction |
| --- | --- | --- | --- |
| R1 | 16..497 | Step C bytes (all zero), SHA-256 `27b88599` | `restore` |
| R2 | 8192 | One zero sector | `layout` |

R1 alone makes the card unbootable. Running either write requires a fresh
read-only capture so the backup hash matches current card state.
