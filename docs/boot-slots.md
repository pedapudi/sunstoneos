# Two boot slots keep a verified previous image on the card

A SunstoneOS microSD card holds two boot slots, A and B. Each slot contains an
OS image and a one-sector header that records the image's card extents, load
addresses, SHA-256 hashes and build ID. Stage 2, the loader in the boot0
monitor payload, normally boots the newest confirmed slot whose hashes match.
A [one-shot trial](#try-a-candidate-on-a-working-image) can boot a pending
slot while keeping its predecessor as the default. An update writes the
standby slot and commits its header last, so an interrupted update leaves the
previous slot selectable.

A slot holds only the image. The image reads its configuration, its firmware
and its inputs as files from the card's FAT32 partition
([card files](#the-cards-files)).

The host planner, loader and card tools have [software checks](#checks).
Both ports booted the image-only format under runner control. The
[replacement card on 3-1](status/storage.md) served a USB console from
slot B. Port 3-3 booted a sparse six-extent slot with a version 3 OS contract. The recorded power cycle used an earlier format.
See the [card boot evidence](designs/card-boot.md) for the remaining
qualification of autonomous power-up, fallback and recovery.

## Card layout

Sector numbers are 512-byte card sectors.

Stage 2 reads SD Status once with ACMD13. It chooses the larger of
`AU_SIZE` and `UHS_AU_SIZE` because the loader and OS can use different bus
speeds. The installer and [write fence](../include/a733_card_layout.h) use
the same rule. An unknown unit or a unit above 8 MiB prevents boot-slot
selection and updates. FAT32 uses the active bus mode's unit for writes.

| Region | Up to 4 MiB per unit | 8 MiB per unit |
| --- | --- | --- |
| Stock boot0 | 16–495 | 16–495 |
| boot0 with the FEL gate | 16–497 | 16–497 |
| Slot A header | 8192 | 49152 |
| Slot B header | 16384 | 16384 |
| TOC1 monitor package | 32800–40959 | 32800–40959 |
| Slot A payload | Assigned by allocation record from 40960 | 65536–98303 |
| Slot B payload | Assigned by allocation record from 40960 | 98304–131071 |

With 8 MiB units, sector 8192 shares a unit with boot0. Relocating A's
header to 24 MiB separates it from boot0, B and the monitor. Each slot
can hold 16 MiB. The unit starting at 64 MiB contains the start of the
FAT32 partition at 68 MiB, so the slots end before it. This layout leaves
no room for the optional training records below that partition. The
[microSD packager](microsd-boot-package.md) lists the boot0 and TOC1 extents
separately. Writing the entire container would overwrite slot headers.

The schema 2 allocation record binds the slot regions, reported unit,
capacity, MBR and the hash of the backup or hashes of the captured ranges. The planner rejects shared units between
slots, records and partitions. It rejects GPT because boot0 at sector 16
overlaps the GPT entry array. Historical schema 1 allocations remain
readable offline. Physical updates require measured geometry. The slot
header on the card remains version 1.
[SD Physical Layer Simplified Specification 9.10 §§4.10.2.4, 4.10.2.9, 4.13.1.1](https://www.sdcard.org/wp-content/themes/sdcard-org/dl.php?f=Part1PhysicalLayerSimplifiedSpecificationVer9.10Fin_20231201.pdf)

`--training-record FIRST:BLOCKS` reserves the header sector and up to 48
payload sectors. The paired form uses `--training-record-a FIRST:BLOCKS`
and `--training-record-b FIRST:BLOCKS` together. Each copy needs 128 sectors
to include the boot0 helper at offset 64. With 4 MiB units, the default layout
inside the 48 MiB
span `[40960, 139264)` assigns 20 MiB to Slot A (`40960:40960`, AUs 5–9),
4 MiB to copy A (`81920:8192`, AU 10), 20 MiB to Slot B (`90112:40960`,
AUs 11–15) and 4 MiB to copy B (`131072:8192`, AU 16), keeping both live
slot start sectors (`40960` and `90112`), MBR and the FAT32 partition at
sector 139,264 unchanged (`CARD_ALLOCATION_DEFAULT` in
`tools/card_ddr_layout.py`). `boot-slots.py` and `training-record.py` inspect
live slot headers in the supplied card image and refuse any allocation whose
slot regions fail to contain existing live slot extents or whose training-record
extents overlap a live slot extent in sectors or in the reported allocation
unit. For physical use, review the reservation and follow the
[card-specific backup rules](#install-update-and-rollback).
[DRAM restore design](designs/dram-training-restore.md#card-training-records-have-reserved-extents)

## Slot header

The header is little-endian and one sector long. Its last 32 bytes are the
SHA-256 of bytes 0..479.

| Offset | Field |
| --- | --- |
| 0 | Magic `0x41533733534c4f54` (`AS73SLOT` read as big-endian bytes) |
| 8, 12 | Version 1; slot index, 0 for A and 1 for B |
| 16, 24 | Generation, nonzero; its bitwise complement |
| 32, 36 | Extent count, 1..6. Flags are 0 for boot-once, 1 for [autonomous boot](designs/card-boot.md#the-escape-one-arming-per-card-boot) or 3 for a pending autonomous image. |
| 40 | Entry address, 4-byte aligned, inside the image |
| 48..63 | Reserved, zero |
| 64 + 64*i | Extent i: first sector, byte length, load address, kind, reserved word, SHA-256 |
| 448..479 | The image's build ID, not all zero |
| 480..511 | SHA-256 of bytes 0..479 |

The build ID is the image's 32-byte `a733_smp_build_id`. The image's EL3
admission requires the contract to name it, and stage 2 cannot find it inside
the image, so the header carries it. `boot-slots.py plan --elf` reads the
symbol's address from the image's ELF and takes the 32 bytes that the image's
extents hold there; the symbol must lie wholly inside one extent. A header whose build ID is zero is invalid: the image would
refuse the contract, and after entry only the watchdog returns the board. A
slot written before the header carried a build ID therefore reads as invalid
to this loader, and a header with a build ID reads as invalid to the earlier
loader, which required these bytes to be zero.

Extent 0 has kind 1 and holds the start of the image, the run of its load
segments that contains the entry, from `0x41000000`. Further runs of the
image's segments below the application image area are extents of kind 2, which
the loader copies to their load addresses and verifies (`boot-slots.py plan
--asset` writes them). The
[application image area](designs/application-memory-layout.md#application-image-area)
is one or more extents of kind 3, each a run of the image's load segments
inside `0x80000000..0x100000000`. Unused extents are zero. Every used extent
must lie in the [payload area](#card-layout) for its slot and end within the card. The load range of
a kind 1 or kind 2 extent must lie in `0x41000000..0x47000000`, below the monitor
reservation that holds the loader. The load range of a kind 3 extent must lie
in `0x80000000..0x100000000`, the area of `tools/memory_layout.py`. Within one
header, extents may not overlap on the card or in memory.

### Sparse slots

The loader reads every byte of every extent from the card and hashes it. With
the C SHA-256 and caches off this cost 0.717 s for each million bytes (measured
on the board, 3-1 and 3-3, four payload sizes); with the SHA-256 instructions it
is about 0.05 s per million bytes to read and 0.01 to 0.015 s to hash (estimated
from instruction and access counts). The slot carries file bytes only. An OS
image links its text, read-only data and data a megabyte or more apart, and its
application area is three segments 2 MiB apart; as one zero-padded flat image
each was 6,301,688 and 4,195,568 bytes, of which 3,154,308 and 218,072 were
file bytes.
`slot_extents` in `apps/os/card.py` builds the extents from the ELF's program
headers instead: one extent per run of adjacent segments, the image's runs
below the application area first and the area's runs after them. When the runs
outnumber the header's six extents, the two closest runs of one group are
joined, with the gap between them stored as zeros, until they fit.

Stage 2 writes no byte outside the extents, so nothing in the image may read a
gap or a bss as zero. The image's start-up clears its `.bss`, the area's bss and
the monitor's reservations (`platform/a733-smp-cached/start.S`). The only
section inside a gap is `.os_boot`, the boot record, which EL3 admission
(`os_boot_prepare`) writes whole, with its ready word last, before anything
reads it; DRAM retains the last boot's record in any case.
`checks/card-boot.py` (`sparse_extents`) checks both: each extent is segment bytes
and zeros only, and no allocated NOBITS section lies in a gap unless the boot
record's writer is named. The FEL bench launches write the same segments only.

Identity. No hash of a flat runtime stands for the slot any more. The slot is
its extents, each named by kind, load address, length and SHA-256 in the plan
and in the header. The runner's boot-once admission (`boot_once_slot` in
`tools/board_images.py`) requires the manifest's extents to equal, in order, the
ones `slot_extents` builds from the submitted ELF, and its record carries
`extents_sha256` (`extents_sha256` in `apps/os/card.py`: SHA-256 over each
extent's kind, load, length and own SHA-256) and `payload_bytes`, which replace
`runtime_sha256` and `runtime_bytes`.

Stage 2 admits as many kind 3 extents as the header has room for after
extent 0 (`extent_valid` checks each against `AREA_BASE..AREA_LIMIT` and against
every other extent, in memory and on the card), so `AREA_EXTENTS` in
`tools/boot-slots.py` is 5. A stage 2 built before that change admits one, and
refuses a slot with two.

## The loader selects the newest verified slot

The loader first requires separate remote-writer and CPU/cache ownership
admission ([below](#checks-before-card-access-and-before-entry)).
The [cold-entry gate](cold-entry.md) establishes local EL3 state with
translation and caches off; it does not establish exclusive memory ownership.

After those prerequisites, the existing [SD core](../drivers/storage/sunxi_mmc.c)
identifies the card at a 400 kHz module clock. Its high-speed profile reads
SCR, selects four-bit operation with ACMD6, checks and selects high speed
with CMD6, then uses a 100 MHz module clock and a 50 MHz card clock at 3.3 V.
The loader supplies no voltage-switch callback and compiles out UHS-I.
The adapter permits read commands and refuses the write direction and FIFO
writes. It shares module encoding and exact DMA descriptor checks with the
runtime platform through [a733_mmc_read.h](../include/a733_mmc_read.h).

Identification has a two-second deadline, each read has 500 ms, and the
entire load has 30 seconds. The loader also refuses a backward counter or
4,096 consecutive samples with no raw counter progress. Admission settling,
clock changes and final controller stop use the same lifetime bound.

1. Read both header sectors and check each header against the rules above.
2. Exclude pending headers from normal selection. Order confirmed headers
   by generation, newest first. Equal generations try A first.
3. Read each extent in requests of at most 256 sectors (128 KiB), then hash
   the destination bytes with the SHA-256 instructions, or with C code on a
   core without them ([load time](#load-time)). Aligned full sectors go directly to the destination.
   Headers, unaligned destinations and the last partial sector use a private
   bounce buffer. Padding never overwrites bytes beyond an extent.
4. A digest mismatch after clean read completion tries the other valid slot.
   A header or payload read error ends selection. If a fault leaves DMA
   ownership or a buffer borrowed, the loader preserves the descriptors and
   destination and parks. A clean shutdown can return to FEL without trying
   the other slot.
5. Before the [entry path](#the-entry-path-writes-the-os-contract) or
   ROM return, require the core to be READY without a borrowed buffer or DMA
   ownership. Verify controller and IDMAC idle, stop the card clock through
   the existing UPDATE command, then gate only the SDC0 module. A failed stop
   parks without reset, fallback or image entry.

The report holds status, detail, selected slot and generation, card capacity,
start and end counter values and the last SD core result. Per slot it records
the header state, generation, load state and failing extent. A header without
a build ID, like any header that breaks a field rule, has the state "fields".

| Status | Meaning | Detail |
| --- | --- | --- |
| 1 | A slot was copied and verified; the image was not entered | Entry address |
| 2 | Card admission or identification failed | SD core error |
| 3 | Neither header is valid | SD core error |
| 4 | Every valid slot failed to load | SD core error |
| 5 | The system counter does not advance; the card was not accessed | Zero |
| 6 | The contract was written and the image entered | Entry address |
| 7 | RTC readback failed | 5 clearing GP2, 6 restoring boot-loop times, 7 arming trial rollback |
| 8 | The boot is not one that enters the image, or WDT0, the ROM redirect words or GP2 was not in the card first stage's cold state | `0xb1` for a boot that does not enter; zero for a changed state; `0x1b1` when a stop build saw no reset |
| 9 | Remote-writer ownership refused before SD access | Unproven-master mask |
| 10 | CPU/cache ownership refused before SD access | Zero |
| 11 | SD ownership remains retained; the loader parks | Original loader status; SD diagnostic fields remain available |
| 12 | CPU static-OFF ownership remains retained; the loader parks | Original loader status; no ROM return |

Report words at offsets 320 through 360 hold the selected CMD6 timing,
configured card rate, completed read count, completed bytes, clean-stop flag
and DMA ownership-barrier count. Configured frequency is not a measurement.

The loader never writes the card. An unconfirmed image loses selection on
reset. Failure after confirmation needs the rollback procedure below.
Exceptions retain the cold-entry report and park.

## Cold SD admission starts from boot0's controller state

boot0 reads the monitor package from the card through SDC0 immediately before
the cold entry. No SDC0 teardown was found on boot0's handoff path: its call
at `0x5e35c` reaches a stub at `0x49bbc` that returns 0. The controller, its
clock and its pins are therefore expected to remain in boot0's transfer
state. Admission does not depend on that observation, because it reads the
bus and clock registers and refuses a closed bus or a gated clock.
`a733_stage2_card_admission` in
[admission.c](../boot/a733/stage2/admission.c) runs once, before the SD core's
first controller access, and compares that state with the pinned boot0 and the
A733 manual. It refuses unless every check below holds.

| Checked state | Expected value | Source |
| --- | --- | --- |
| SMHC0 bus register `0x02002d0c` | Gate passing (bit 0) and reset deasserted (bit 16) | boot0 resource setup at `0x5d60c`; manual 4.1.6.129 |
| SMHC0 clock register `0x02002d00` | Running (bit 31), a documented source, reserved bits zero | boot0 clock setup; manual 4.1.6.128 |
| PF0..PF5 | Function 2 (SDC0) with pull-up | boot0 header storage pin list |
| PF6 | IO-disabled reset value, or an input; no pull or pull-up | Manual 18.14.6.68; boot0 does not configure PF6 |
| PF bank voltage | 3.3 V in `GPIO_POW_MOD_SEL`, `GPIO_POW_VAL` and `GPIO_POW_VAL_SET_CTL` | Manual 18.14.6.1 to 18.14.6.3; same rule as the native SD platform |
| SDC0 controller | No command start bit, no busy state, internal DMA disabled | Manual 11.3.8 |
| Clock parents | Normalized 24 MHz reference, stable unmodulated PERI0_400M branch and effective gates | Existing runtime SD provider and [clock reference](../include/a733_clock_reference.h) |
| SDC0 interrupt | Disabled, inactive and no pending interrupt; distributor not updating | Existing runtime SD provider |

The SD core assumes a 400 kHz module clock during identification, and
boot0 leaves the module at its faster transfer rate. PF6 is IO-disabled, so it
cannot report card detection. Admission therefore makes two kinds of write,
both to registers that serve only SDC0:

1. PF6 receives its pull-up, then becomes an input.
2. The module clock is gated, set to the 24 MHz oscillator divided by N = 2
   and M = 30, then enabled again. The native SD platform changes this clock
   in the same order. Each write is read back, and a mismatch refuses.

Admission then waits 1 ms for the pull-up to settle and requires PF6 to read
low, the active-low card-detect level ([SD presence](sd-card.md)). The card sees
a pause and a slower clock while its bus is idle; the SD core's first command
is CMD0.

Before every SD core poll, `a733_stage2_card_present` repeats the bus, clock,
PF0..PF6 configuration, bank voltage, clock parent and interrupt checks against
the selected values, then samples PF6. Any change, or a card that leaves, freezes the SD core with
an admission fault.

Two conditions have no register to check, and neither is verified.

- **Card supply.** Reading the PMIC needs bus transactions, so the supply has
  no read-only observation. The only evidence is that its rails served
  boot0's read of this card. boot0 identifies an AXP8191 by its chip ID and
  programs DCDC2, DCDC4, DCDC6, DCDC7 and ELDO1; it does not read the header's
  `power_mode` byte to choose a PMIC
  ([boot0 PMIC writes](vendor-firmware/boot-rom-and-boot0.md#pmic-rails-over-twi)).
  The card rail state after boot0 needs a board observation.
- **Exclusive use of SDC0 and its memory.** The package holds no other image
  and its U-Boot and OP-TEE pointers are zero. This does not prove that other
  Arm cores are off or that dirty shared-cache lines are absent. Separate
  CPU/cache and remote-writer admission must establish those conditions.

A board run is also needed to confirm the boot0 module clock value, which the
models represent with an assumed transfer rate.

The high-speed clock change follows the existing runtime sequence: the core
stops the card clock and waits for UPDATE completion before the adapter gates
the SDC0 module, changes its source/divider and enables it. Each write is read
back. Shared parent clocks, bus gates, reset and supply rails remain owned.

The linked loader reserves 33 descriptors (528 bytes) and a 128 KiB bounce
buffer, both aligned to 64 bytes inside its existing 4 MiB monitor reservation.
The fixed 32 KiB code boundary and report addresses remain unchanged. With
cold admission linked, the SD change adds 3,480 text bytes and 127,600 BSS
bytes. Each request validates at most 33 descriptors, reading their four
fields; it adds no per-block translation or cache-maintenance loop. The shared
helper extraction adds 32 bytes to the compiled runtime provider and one
function call per submitted DMA command, with the same descriptor reads.

A 15 MiB contiguous payload needs 120 maximum-size reads instead of 3,840
4 KiB reads. At the configured 50 MHz four-bit rate, its data-only bus time
has a 0.63-second lower bound. The 30-second limit bounds failure; it does not
predict throughput.

### Load time

The loader uses the core's SHA-256 instructions when available and falls back
to the C implementation otherwise. While a slot loads, `a733_stage2_hashing`
([cpu.c](../boot/a733/stage2/cpu.c)) clears CPTR_EL3.TFP and enables the
instruction cache. It then disables and invalidates the instruction cache
and restores CPTR_EL3 before the entry-state check. Data accesses remain
uncached with translation off.

On port 3-3, a runner-requested card boot handed off to the OS 0.680 s
after reset using the instruction path and a 3.38 MB slot in six extents.
The comparison run used software hashing and a flat 10.5 MB extent, with
handoff at 7.948 s. The comparison measures their combined effect on
reset-to-handoff time. The [boot timeline](designs/card-boot.md#the-boot-timeline-records-each-handover)
defines the counter origin and the separate hash-duration field.
[Boot-once records](evidence/radio.jsonl)
(`1797806160212319069-16f1add0` and `1797804021558677094-7ecd18e2`).

## Checks before card access and before entry

Before card access or slot copies, [admission.c](../boot/a733/stage2/admission.c)
checks remote-writer exclusion and CPU/cache ownership. An early remote refusal
returns to forced FEL before SD acquisition. Once CPU ownership has changed,
failure retains that ownership and parks.

- **Remote writers.** The native read-only checker reports a mask of agents
  whose exclusion is unproven. The A733 device inventory excludes OR100; its
  historical bit 1 remains reserved. The generic provider requires both CE resets
  asserted. This cold monitor also accepts the reviewed no-submission predecessor
  contract after SID, eGON, media and BOOT mismatch checks, preserving every
  other writer bit. This depends on a trusted fixed package and on the caller
  having left those agents idle. See the
  [ordinary SD entry contract](remote-writers.md#ordinary-nonsecure-sd-boot-has-a-caller-owned-entry-contract).
- **CPU/cache ownership.** The loader identifies each secondary PPU, admits
  the fixed OFF policy and clear start requests, then waits for acknowledged
  static OFF. It retains that policy through loading and cleans the documented
  CPU/DSU hierarchy before DMA. The OS publishes each target's entry
  before restoring dynamic policy. A policy-write failure retains ownership
  and parks; an OFF sample alone never admits memory. See the
  [cold CPU contract](designs/cold-cpu-static-off.md). This protects subsequent
  stage-2 loads. It does not protect the monitor bytes that boot0 already loaded; the pinned
  predecessor and prior remote-write contract remain separate prerequisites.

Before entry, the loader checks the local EL3, core 0 and A55 state, masked
interrupts, a disabled data cache and translation, and the counter frequency.
The reset policy requires WDT0, the ROM redirect words and GP2 to be in one of
the two entry states that [stage 2](../boot/a733/stage2/README.md) accepts.

## The entry path writes the OS contract

After a slot loads and the card clock stops, the loader does the following.

1. If the result record at `0x42000000` holds the OS result magic, copy its
   128 bytes into report bytes 192..319 and clear its magic. Each boot of a
   slot repeats its generation, so a result left in RAM by the previous boot
   would otherwise read as this boot's.
2. Return to FEL through ROM `0x20` with status 8 and detail `0xb1` unless the
   card first stage's cold path ran, and either its record marks a boot-once
   boot or the slot header carries the autonomous-boot flag.
3. Close the console UART0 that boot0 opened.
4. Refuse with status 8 and detail 0 unless WDT0 still holds the card first
   stage's arming (mode `0xb1`, configuration 1, output 2), the ROM redirect
   words are zero and GP2 is clear. Then write the WDT0 restart key and read
   the counter as `armed_at`. Stage 2 writes no WDT0 mode, configuration or
   output register ([card-boot.md](designs/card-boot.md), rule 2).
5. Clear the contract magic at `0x42004000` and write the fields below. Write
   the magic last.
6. Publish the report with status 6, `armed_at` in report bytes 112..119 and
   the contract address in bytes 120..127. Mask interrupts, invalidate the
   instruction cache and branch to the slot entry at EL3 with translation and
   caches off.

The contract is `struct a733_smp_contract`
([boot.h](../platform/a733-smp-cached/boot.h)), 224 bytes:

| Field | Value |
| --- | --- |
| `magic`, `version`, `bytes` | The OS contract magic `0x415337334f534331`, 3, 224 |
| `epoch`, `armed_at`, `lease` | The counter value of the watchdog restart |
| `generation`, `inverse_generation` | The slot header's generation and its complement |
| `build_id` | The slot header's build ID |
| `startup_deadline` | `armed_at` plus one second |
| `diagnostic_deadline` | `UINT64_MAX`: no deadline |
| `expires_at` | `armed_at` plus 16 seconds, the nominal interval of mode `0xb1` |
| `watchdog_mode`, `watchdog_configuration`, `watchdog_output` | `0xb1`, 1, 2 |
| `fel_flag`, `redirect_flag`, `redirect_entry`, `alternate_flag` | Zero except `fel_flag` on a trial, which matches the boot-once value in GP2 |
| `boot_source` | 1: a card boot. The bench runner writes 2 |
| `volume_base`, `volume_bytes` | Zero: the card's FAT32 partition is the volume |
| Last 24 bytes | Zero on a normal card boot. A trial carries the attempt, slot index and inverted attempt as 64-bit words. |

The image's EL3 admission reads WDT0, the redirect words and the build ID back
against this contract before it runs.

Only a bench launch uses the last 24 bytes as write approval. On card
boots, the OS checks the loader report against the contract before copying
the card identity and trial data into the read-only boot record.

## The card's files

The image mounts the card's FAT32 partition and reads these files from it:

| Path | Contents | Written by |
| --- | --- | --- |
| `/sunstone/wifi/NAME` | A Wi-Fi credential record | `tools/sunstone.py card init` or `usb setup`, or the board's own `wifi` command |
| `/sunstone/ssh/authorized_keys`, `/sunstone/name` | SSH public keys; the board's name | `tools/sunstone.py card init` or `usb setup` |
| `/sunstone/firmware/radio-profile.bin` | The radio profile | `apps/os/card.py files --radio-profile` |
| `/sunstone/firmware/NAME` | A radio firmware image, under the name the image's firmware catalogue gives it | `apps/os/card.py files --firmware-for ELF` |
| `/input/NAME` | An input of the application | `apps/os/card.py files --file input/NAME=FILE` |
| `/output/NAME` | An output the application writes | The application |

`card.py files TARGET` writes into a mounted partition directory, or into a
card image file through mtools. `--firmware-for ELF` selects the firmware set
whose Wi-Fi image hash the OS image's catalogue carries, and refuses a
firmware file whose size or hash differs from that set
(`tools/radio_scan_prepare.py`). Each file is written under a temporary name
and renamed, so a reader sees the previous file or the complete new one. The
command prints each file's size and SHA-256 and never its contents.

For `apps/all-services` the inputs are `input/config`, `input/models`,
`input/vectors`, `input/hfp-peer` and `input/lan-peer`
([all-services](../apps/all-services/README.md)).

On the bench nobody can remove a card. A bench run of `apps/card-install`
writes the card's files, and the Wi-Fi network of a run with `--wifi`
([On the bench](#on-the-bench)). The shell's own `wifi` command writes a
credential file on a board that booted from its card.

## The OS writes only the FAT32 partition and an opened slot

The OS builds its card write fence when it opens the card, from the card's own
partition table and identity
([a733_storage_fence.h](../include/a733_storage_fence.h),
`fence_build` in [sd_owner.c](../apps/os/sd_owner.c)). The fence's one standing
range is the FAT32 partition: the MBR's one entry of type `0x0b` or `0x0c`, and
only when it starts at or after sector 139264, past boot0, the TOC1 package,
both slot headers and the slot payloads. A card whose partition starts lower,
or that has no such partition, is mounted read-only. Every write command is
checked against the fence, which is bound to the card's CID, so a card swapped
under the OS is not written.

The bench installer calls `ss_card_boot_begin(target, first, sectors)` to
open one header and its payload window. The storage worker checks the
window against the card's measured geometry. `ss_card_boot_write` writes
whole sectors and `ss_card_boot_end` closes the window. No window opens
the partition table or first stage. [Fence checks](../checks/storage-fence.py)
cover the boundaries of both layouts.

## Install, update and rollback

The tool only reads and writes ordinary regular files; no command opens a
block device. The physical write is a separate operation that writes only the
extents of a checked plan, through the board runner's storage runs
([card-boot.md](designs/card-boot.md)).

### Try a candidate on a working image

Trial rollback is experimental. Both installed loaders predate trial
support. A second hang early in a boot following watchdog expiry can
[require a power cycle](designs/card-boot-chain.md#early-recovery-remains-open).

`tools/boot-slots.py stage` tests a single-use update on an exclusive
regular file. Use a disposable full image with a measured allocation.
Keep the original backup untouched. Supply the same image arguments as
`plan`, plus `--allocation allocation.json --card-image WORKING` and,
for example, `--compatible-with A:1`. That last argument asserts that
slot A generation 1 serves successfully and both versions can use the
installed files unchanged. The tool verifies the selected slot, writes
the standby payload and publishes a pending header last.
`boot-slots.py verify` reports the staged slot as `pending` with its
generation and leaves it out of normal selection.

For a bench installation, `tools/boot-slots.py plan --compatible-with B:2`
prepares a pending image in A while B generation 2 remains the default.
Supply the usual image arguments and either a full working copy with its
allocation or [fresh scratch captures](#owner-released-scratch-cards).
Include all of B's extents in those captures. The planner verifies the
serving image and records the SHA-256 of its entire header sector, which
binds each extent to its digest. Omit `--container` and keep the installed
files unchanged. Use the [bench installer](#on-the-bench) for this plan.
`apply` refuses pending plans.

If A generation 3 failed its trial and B generation 2 still serves,
use `plan --compatible-with B:2 --replace-pending A:3` with fresh inputs.
The plan records the digest of A's previous header. A generation 4
remains pending and B stays the default. A missing or different pending
generation stops planning.

The [gate](../checks/card-fel-recovery.py) and [loader](../checks/standalone-boot-loader.py)
support trials in the host instruction models. Neither board has the
trial-capable first stage or loader installed. The staging command only
updates a regular file. Physical installation and watchdog rollback remain
unverified.

On a serving card boot, the main task requests the other slot with
`ss_card_boot_trial(slot, generation, attempt)`. Use a newer generation
and a fresh nonzero attempt identifier. Refusal returns zero. An accepted
request suspends the caller for shutdown. Only a clean stop publishes the
[RTC request](../include/a733_card_trial.h), with GP2 written last.
The gate consumes it before boot0. Stage 2 checks the card ID, slot,
generation and attempt against the request checksum.

Stage 2 verifies the older autonomous slot before loading the candidate.
Both payloads must occupy separate allocation units below sector 139264.
A candidate digest mismatch reloads the verified fallback because both
images can use the same RAM. An I/O error stops selection. Just before
entering the candidate, stage 2 sets GP2 for one ordinary card boot.
A reset before confirmation then selects the previous default. Power loss
can erase the request without changing that default.

The main task calls `ss_card_boot_confirm()` after useful work. Confirmation
requires supervisor approval and matching card and header identities.
It clears the pending flag and updates the digest in one header sector.
The call returns 1 after successful publication, 0 on an ordinary boot
and a negative value on failure. A write or readback error leaves the
next selection uncertain. Inspect both slots before another update.
Attributing a retained worker stop to a particular attempt remains
limited to the [offline model](../checks/standalone-boot-slots.py).

### Owner-released scratch cards

Use this path only for a card the owner released for erasure. Bind approval
to the card ID (CID), capacity and port. Keep the original restore point.
The following captures let the installer reject stale plans and restore
the boot area. They cannot recover discarded files.

1. Use the [read-only probe](../apps/sd-backup-probe/README.md) to capture
   the current MBR, sectors 16–511, both slot headers, alternate boot
   locations and the sectors the plan reads or replaces. Check the CID,
   capacity and allocation sizes on every report. Keep a separate file
   with exactly `0:1 16:496` for the first-stage writer.
2. For the 3-1 replacement, use `boot-slots.py plan --scratch-sectors
   124735488 --allocation-unit-sectors 16384 --capture headers.bin
   --capture payload.bin --card-image NEW_MODEL` with the image, entry,
   ELF, container and output arguments below. Omit `--allocation`.
   The planner requires the single full-length scratch partition and
   rejects missing or conflicting sector records. Its sparse model holds
   the captured ranges for `card.py install`. Never use it as a backup.
3. Install the files, first slot and monitor through the bench installer.
   Plan the other slot from the updated captures. Replace old sectors
   only with bytes verified by readback. On later updates, keep the
   active slot intact until the new one verifies.
4. For initial provisioning, install the [FEL-gated first stage](designs/card-fel-recovery.md)
   last through the [bounded writer](../apps/sd-boot-write-probe/README.md).
   The container's stock boot0 lacks the recovery gate. Check a supervised
   [boot from the card](board-runner.md#boot-the-card-once) before testing power-on.

### Cards with data to preserve

Keep a verified full-card host backup read-only. Plan and apply changes
to a working copy of that backup.

**Install.**

1. Create the slot regions in unallocated space beyond sector 40960, for
   example by shrinking a partition on the working copy only after the
   backup exists.
2. Run `boot-slots.py allocate --backup BACKUP --slot-a FIRST:BLOCKS --slot-b
   FIRST:BLOCKS --allocation-unit-sectors AU --output allocation.json`.
   Use the larger of the target card's reported default and UHS allocation
   units for `AU`, in 512-byte sectors.
   The record binds the card size, backup hash and partition sector hash.
3. Package the loader with `prepare-microsd-boot.py`, then plan:
   `boot-slots.py plan --allocation allocation.json --card-image WORKING
   --image runtime0.bin@0x41000000 --asset runtime1.bin@LOAD ... --entry
   0x41000000 --elf os.elf --container PREFIX.manifest.json --output install`.
   The `runtimeN.bin` files are the extents that `slot_extents` in
   `apps/os/card.py` builds from the ELF's program headers, one per run of
   segments ([sparse slots](#sparse-slots)). An image with an application image
   area adds `--area areaN.bin@LOAD` for each of its extents.
   `tools/card-boot.py` runs these steps from the ELF in one command. The plan orders the slot
   payload, then its header, then boot0 and the TOC1 package, so the new
   monitor is written only after a valid slot exists.
4. Apply the plan to the working copy and run
   `boot-slots.py verify --card-image WORKING --allocation-unit-sectors AU`.
   Only the verified plan's extents may be written to the card: the
   board writes them through apps/card-install (below).

### On the bench

`apps/os/card.py install --output FILE [--plan DIR --card-image IMAGE]
[--firmware-for ELF] [--radio-profile FILE] [--file CARD_PATH=FILE]...` packs
a slot plan and the card's files into one input, which a bench run of
`apps/card-install` installs on the card in the board (`--input install=FILE
--storage-write --approved-by coordinator`). The plan's boot0 write is left
out: the OS never writes the first stage, whose gate returns a failed boot to
FEL. The command refuses the board's private settings (`sunstone/wifi`,
`sunstone/bt`, `sunstone/ssh`) and a card image other than the plan's, because
the input is kept with the run's evidence. Submit the run with `--wifi NAME`
to install that network. The runner supplies its credential from memory.
The application leaves `/sunstone/wifi/network` untouched if its length
and contents match. It wipes the buffers and reports the result without
a digest.

The installer accepts `SSINST03` records. Rebuild the installer and repack
the input together. A boot record carries the largest allocation unit
in sectors at byte 168. A slot record also carries the SHA-256 of the
other slot's entire header sector at byte 172. An installation can write
one slot followed by one monitor. Before mounting FAT32, the installer
checks every boot record against the card. For 8 MiB units it
also checks the `SSAU0001` marker at monitor offset `0x108` in the incoming
package or, for a slot-only update, on the card. The marker identifies the
loader's layout support. Resume an interrupted monitor install with its
full plan even if the marker survives.

First installation (kind 5) writes A generation 1 when neither header
is usable. The plan records the original B header as `provision_sha256`,
even on a scratch card with unrelated data there. If a valid header
exists but neither payload verifies, recover the card before updating.

An ordinary slot update (kind 1) records the selected header's digest as
`fallback_sha256`. On every attempt, including resume, the installer checks
the live header and hashes each fallback extent without its padding.
It refuses a write that shares an allocation unit with the fallback.
A trial (kind 4) also requires an autonomous fallback and cannot carry
files, a network or a monitor. The layout marker does not imply support
for trials. The normal `--boot-once-slot` path rejects a pending plan.

An ordinary install can carry 16 records. Each file, the slot and the monitor count
as one apiece. A Wi-Fi network supplied separately has its own result.
The installer hashes up to 2 MiB per buffer. The SD owner splits those
requests into commands. Readback comparisons use 128 KiB chunks to stop
promptly on a mismatch.

The application checks every target against the plan before it writes: a
header must hold the plan's previous header, zeros or the new header, and a
payload its previous or new bytes; otherwise it stops with status 5 and
writes nothing. It then replaces each file atomically (`FWR_O_REPLACE`) and
reads it back, and writes each boot target through the fence's window for
that target: the header as zeros, the payload, the header last, each read
back, a header that reads back wrong written as zeros again. The slot comes
before the monitor package, so a new stage 2 is in place only after a slot it
accepts. A second run finds everything in place and writes nothing; a run
after a reset completes the install. `checks/card-install.py` runs the
application on a model card behind the real fence and resets it at every
write.

**Update.** Plan against a current image of the card. The tool selects the
standby slot, the one the loader would not choose, and sets its generation one
above every valid header. Applying the plan writes the payload, synchronizes,
then writes the header. If writing stops before the header, the previous slot
remains selected. Before writing, `apply` and `card.py install` verify
the same fallback as the bench installer. Regenerate slot plans that lack
the peer header digest. `apply` accepts only the previous or planned
contents of each target extent and skips extents that already match.

An interrupted plan must be resumed by running `apply` again with the same
plan directory. Once its header is written, the new slot is selected, so a
fresh plan would choose the slot that holds the previous image as its standby
and overwrite it. `plan` refuses when the selected slot already holds the
requested image, build ID and entry address. This covers an install that
stopped after its header but before boot0 and the TOC1 package. The same
check refuses a plan that copies the active image into the standby slot, so
the two slots never hold the same image. `plan` also refuses in two other
cases:

- a valid header of the other slot has an extent inside the standby region,
  as a header written by another tool may have;
- a valid header holds the largest 64-bit generation, so no newer generation
  exists.

Entry and load addresses that do not fit in 64 bits are refused when the
arguments are read.

**Rollback.** `boot-slots.py rollback --card-image WORKING
--allocation allocation.json --output DIR` plans one zero-sector write
over the active header. The plan binds the fallback header by digest.
Before writing, `apply` locks the image, checks the same header and verifies
all fallback payloads. Regenerate plans that lack `fallback_sha256`.
After rollback the older generation is selected again, and its payload bytes
are unchanged. When neither slot verifies, return to FEL. Reinstall on
released scratch media or restore the backup for a card with data to preserve.

## Checks

- [standalone-boot-loader.py](../checks/standalone-boot-loader.py) runs the
  linked AArch64 loader after the pinned boot0 parser and cleanup model.
  Sparse card images come from the host slot producer. Remote-writer and
  CPU/cache ownership are model grants. The cases cover slot selection and
  fallback, a header without a build ID, the extent rules, several area
  extents, maximum-size direct transfers, partial sectors, unaligned
  destinations, DMA errors, clock-parent and interrupt refusal, card removal
  and counter failures. The model holds SCTLR_EL3, CPTR_EL3 and
  ID_AA64ISAR0_EL1. Every call of the SHA-256 instruction loop must find FP/SIMD
  enabled, the instruction cache on and an 8-byte aligned block. Every return
  to FEL, park and entry must find both registers as boot0 left them, with the
  instruction cache invalidated since it was last on. A core without the instructions
  hashes in C to the same decisions; an instruction cache that stays on is
  refused before entry.
- [stage2-entry.py](../checks/stage2-entry.py) runs the linked entry path for
  the three builds: every contract field, the single watchdog write, the
  console close, the entry decision and the stop builds' resets. The entry path
  writes neither SCTLR_EL3 nor CPTR_EL3.
- [storage-digest.py](../checks/storage-digest.py) compares the C code and the
  SHA-256 instruction loop with `hashlib` on the same bytes, from empty input
  to a 10.5 MB buffer read in 128 KiB pieces.
- [standalone-boot-slots.py](../checks/standalone-boot-slots.py) covers
  allocation refusals, the install order with container extents, an
  interrupted and resumed update, refusal of a changed image before any write,
  rollback, the build ID from an argument or an ELF, and the header rules.
- [card-boot.py](../checks/card-boot.py) builds the card bundle from a real OS
  image and stage 2, applies two generations to a model card and writes the
  card's files into a directory.

These checks model system registers, clock and interrupt state, DMA and cache
visibility. They do not qualify a cold boot or physical DMA. The commands are
in the [stage-2 README](../boot/a733/stage2/README.md#host-checks).
