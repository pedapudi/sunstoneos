# Two boot slots keep a verified previous image on the card

A SunstoneOS microSD card holds two boot slots, A and B. Each slot contains an
OS image and a one-sector header that records the image's card extents, load
addresses, SHA-256 hashes and build ID. Stage 2, the loader in the boot0
monitor payload, reads both headers, copies the newest slot whose hashes match
into memory, writes the OS contract and enters the image. An update writes the
standby slot and commits its header last, so an interrupted update leaves the
previous slot selectable.

A slot holds only the image. The image reads its configuration, its firmware
and its inputs as files from the card's FAT32 partition
([card files](#the-cards-files)).

Status: the host tool [boot-slots.py](../tools/boot-slots.py), the loader in
[boot/a733/stage2](../boot/a733/stage2) and the card tools in
[apps/os/card.py](../apps/os/card.py) are implemented and pass host checks.
Earlier builds of the loader have booted cards on ports 3-1 and 3-3
([card-boot.md](designs/card-boot.md)). The loader described here, which takes
the build ID from the header and writes version 3 of the contract, has not run
on a board.

## Card layout

Sector numbers are 512-byte card sectors.

| Sectors | Contents | Owner |
| --- | --- | --- |
| 16..495 | Pinned boot0 | Container manifest `card_writes` |
| 8192 | Slot A header | Fixed by this layout |
| 16384 | Slot B header | Fixed by this layout |
| 32800.. | Monitor TOC1 package, at most 8,160 sectors | Container manifest `card_writes` |
| 40960.. | Slot payload regions and existing partitions | Allocation record |

The first 20 MiB (sectors 0..40959) form the boot area that the
[microSD packager](microsd-boot-package.md) describes. The header sectors lie at
4 MiB and 8 MiB. These fixed addresses work with cards whose reported
allocation unit is at most 4 MiB. A larger unit includes both boot0 and
the slot A header. A card install writes only the boot0 and TOC1 extents
listed in the container manifest because the gaps in the container file
cover both headers.

Slot payload regions start at or beyond sector 40960. An allocation record,
described with the [install procedure](#install-update-and-rollback), assigns
each region explicitly in 512-byte sectors. Regions must stay clear of the
boot area, one another and primary MBR partitions. The tool refuses GPT
because boot0 at sector 16 overlaps the GPT entry array.

Schema 2 records require `allocation_unit_sectors` from the target card's
SD Status. Each slot, record and partition occupies separate card allocation
units from the other mutable regions. Each extent reserves its exact sectors
for writes, and every planner checks whole-unit separation. Physical update
planning verifies the geometry, CID and capacity against
a read-only SD backup probe report from the target card. Historical
schema 1 allocations retain their 4 MiB validation and remain readable. The
slot header on the card remains version 1.
[SD Physical Layer Simplified Specification 9.10 §§4.10.2.4, 4.10.2.9, 4.13.1.1](https://www.sdcard.org/wp-content/themes/sdcard-org/dl.php?f=Part1PhysicalLayerSimplifiedSpecificationVer9.10Fin_20231201.pdf)

`--training-record FIRST:BLOCKS` reserves the header sector and up to 48
payload sectors. The paired form uses `--training-record-a FIRST:BLOCKS`
and `--training-record-b FIRST:BLOCKS` together. Each copy needs 128 sectors
to include the boot0 helper at offset 64. The default layout inside the 48 MiB
span `[40960, 139264)` assigns 20 MiB to Slot A (`40960:40960`, AUs 5–9),
4 MiB to copy A (`81920:8192`, AU 10), 20 MiB to Slot B (`90112:40960`,
AUs 11–15) and 4 MiB to copy B (`131072:8192`, AU 16), keeping both live
slot start sectors (`40960` and `90112`), MBR and the FAT32 partition at
sector 139,264 unchanged (`CARD_ALLOCATION_DEFAULT` in
`tools/card_ddr_layout.py`). `boot-slots.py` and `training-record.py` inspect
live slot headers in the supplied card image and refuse any allocation whose
slot regions fail to contain existing live slot extents or whose training-record
extents overlap a live slot extent in sectors or in the reported allocation
unit. Physical use also requires that card's preserved full backup and
reviewed reservation.
[DRAM restore design](designs/dram-training-restore.md#card-training-records-have-reserved-extents)

## Slot header

The header is little-endian and one sector long. Its last 32 bytes are the
SHA-256 of bytes 0..479.

| Offset | Field |
| --- | --- |
| 0 | Magic `0x41533733534c4f54` (`AS73SLOT` read as big-endian bytes) |
| 8, 12 | Version 1; slot index, 0 for A and 1 for B |
| 16, 24 | Generation, nonzero; its bitwise complement |
| 32, 36 | Extent count, 1..6; flags: bit 0 the autonomous-boot flag ([card boot, rule 3](designs/card-boot.md#the-escape-one-arming-per-card-boot)), other bits zero |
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
must start at or beyond sector 40960 and end within the card. The load range of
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
headers instead. Runs of segments with a gap under `GAP_MERGE_BYTES` (1 KiB)
share an extent, with the gap as zeros. The break-even is the gap that costs as
much to read and hash as one more extent costs (a header entry, a hash
finalisation and a card read command, a few hundred microseconds; estimated, not
measured). Real gaps are under 64 bytes or hundreds of KiB, so the threshold
decides nothing in practice. The six extents of a header are the real limit:
when the runs exceed it, the smallest gaps are merged until they fit. The area
takes its extents first (at most `AREA_EXTENTS` of `tools/boot-slots.py`), the
runtime the rest.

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
2. Order valid headers by generation, newest first. Equal generations try A
   first.
3. Read each extent in requests of at most 256 sectors (128 KiB), then hash
   the destination bytes with the SHA-256 instructions, or with C code on a
   core without them ([load time](#load-time)). Aligned full sectors go directly to the destination.
   Headers, unaligned destinations and the last partial sector use a private
   bounce buffer. Padding never overwrites bytes beyond an extent.
4. A digest mismatch after clean read completion tries the other valid slot.
   A transfer fault retains the descriptors and borrowed destination and parks.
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
| 7 | The card first stage's record in GP2 did not clear | 5 |
| 8 | The boot is not one that enters the image, or WDT0, the ROM redirect words or GP2 was not in the card first stage's cold state | `0xb1` for a boot that does not enter; zero for a changed state; `0x1b1` when a stop build saw no reset |
| 9 | Remote-writer ownership refused before SD access | Unproven-master mask |
| 10 | CPU/cache ownership refused before SD access | Zero |
| 11 | SD ownership remains retained; the loader parks | Original loader status; SD diagnostic fields remain available |
| 12 | CPU static-OFF ownership remains retained; the loader parks | Original loader status; no ROM return |

Report words at offsets 320 through 360 hold the selected CMD6 timing,
configured card rate, completed read count, completed bytes, clean-stop flag
and DMA ownership-barrier count. Configured frequency is not a measurement.

The loader never writes the card. Fallback covers invalid headers and digest
mismatches after completed reads. It cannot detect an image that verifies and
then fails while running; that case needs the rollback procedure below.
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

Across about 100 card boots of one board, with a loader that hashed in C, the
time from reset to the OS rose by 0.717 s for each MB of slot payload. The bus
reads about 21.5 MB/s, or 0.05 s per MB, so nearly all of that time was the C
code, about 2,240 instructions per 64-byte block, running with the instruction
and data caches off.

The loader hashes with the SHA-256 instructions when the core has them. While
a slot loads, `a733_stage2_hashing` ([cpu.c](../boot/a733/stage2/cpu.c)) clears
CPTR_EL3.TFP and turns on the instruction cache; afterwards it turns the
instruction cache off, invalidates it and restores CPTR_EL3, before the
entry-state check and the entry. The data cache stays off, because with the
MMU off every data access is a Device access whatever SCTLR_EL3.C holds. The
[stage-2 README](../boot/a733/stage2/README.md#hashing-with-the-sha-256-instructions)
gives the reasons and the register sequence.

The SHA-256 instruction loop ([storage_digest_ce.S](../drivers/storage/storage_digest_ce.S))
runs about 100 instructions and makes eight 64-bit Device reads per 64-byte
block. The FEL upload digest helper ([board-runner.md](board-runner.md)) makes
80 32-bit Device reads from DRAM per block and hashed 6.2 to 6.8 MB/s, about
9.8 µs per block, so one Device read costs about 100 ns. The C code took about
43 µs per block for 290 loads and stores, which bounds a Device access at
150 ns. A block should therefore take 0.6 to 1.0 µs, most of it the eight
reads, and the hash should run at about 65 to 105 MB/s. For a 10.5 MB payload
that is 0.1 to 0.16 s of hashing after 0.49 s of reading, a slot load of about
0.6 to 0.65 s instead of about 7.5 s. These figures come from instruction and
access counts; no board has measured them yet.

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
| `fel_flag`, `redirect_flag`, `redirect_entry`, `alternate_flag` | Zero |
| `boot_source` | 1: a card boot. The bench runner writes 2 |
| `volume_base`, `volume_bytes` | Zero: the card's FAT32 partition is the volume |
| `reserved_os` | Zero |

The image's EL3 admission reads WDT0, the redirect words and the build ID back
against this contract before it runs.

The layout stays 224 bytes for now. Stage 2 on the cards writes it, and a new
layout would mean writing a new stage 2 to both cards on the day the OS changes.
The OS copies `boot_source`, `epoch`, `generation`, `armed_at`,
`watchdog_mode`, `volume_base` and `volume_bytes` into its boot record.
`startup_deadline` and `expires_at` follow from `armed_at` and the watchdog
mode, and the remaining words (`lease`, `diagnostic_deadline`, the FEL and
redirect words, `alternate_flag`, the watchdog configuration and output words,
`reserved_os`) hold fixed values that admission checks and nothing else reads.
The record shrinks to the copied fields at the next stage-2 refresh.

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

`os_sd_slot_update_begin(slot, first, sectors)` opens one slot's header sector
and a payload extent inside sectors 40960..139263 for the duration of an update;
`os_sd_slot_write` writes whole sectors inside that window, and
`os_sd_slot_update_end` closes it. Only OS code on the storage worker can make
these calls; no application call reaches them, and no OS command uses them yet.
`checks/storage-fence.py` covers the fence's edges and the slot window.

## Install, update and rollback

The tool only reads and writes ordinary regular files; no command opens a
block device. The physical write is a separate operation that writes only the
extents of a checked plan, through the board runner's storage runs
([card-boot.md](designs/card-boot.md)).

Every procedure starts from a full-card host backup, verified by hash and kept
read-only. The working copy of that backup is the image the tool plans
against and applies to.

**Install.**

1. Create the slot regions in unallocated space beyond sector 40960, for
   example by shrinking a partition on the working copy only after the
   backup exists.
2. Run `boot-slots.py allocate --backup BACKUP --slot-a FIRST:BLOCKS --slot-b
   FIRST:BLOCKS --allocation-unit-sectors AU --output allocation.json`.
   Use the larger of the target card's reported default and UHS allocation
   units for `AU`. The record
   binds the card size, the backup hash and the partition sector hash.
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
4. Apply the plan to the working copy and run `boot-slots.py verify` on it.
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
to install that network: the runner writes its credential from memory, and the
application copies it to the card as `/sunstone/wifi/network`, reports that it
was written without a digest, and wipes its buffers.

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
remains selected. `apply` compares every target extent with the plan's
recorded previous contents before writing anything. A card that changed since
planning is refused, and a partly applied plan resumes by skipping extents
that already match.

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

**Rollback.** `boot-slots.py rollback` plans one write: a zero sector over the
active header. It refuses unless the other slot's header and payload verify.
After rollback the older generation is selected again, and its payload bytes
are unchanged. When neither slot verifies, the only recovery is restoring the
backup through FEL recovery and a host card writer.

Installing a new boot0 and TOC1 replaces the card's previous boot chain. The
full backup is the only way to restore it.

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
