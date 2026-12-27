# Storage and autonomous card boot

Both boards passed bit-exact microSD reads at 150 and 200 MHz with 1.8 V
SDR104 signalling. The 3-3 scratch card also passed FAT32 writes and
read-back at both clocks. On 3-1, distinguish the replacement card below
from earlier measurements on the same port.

[SD card reference](../sd-card.md) · [Storage inventory](../storage.md)

## Current hardware configuration and card boot

The replacement 64 GB microSD card on port 3-1 is designated scratch storage
with 124,735,488 sectors (512 bytes each). The first 68 MiB are reserved for
boot images. A single FAT32 partition fills the remainder starting at sector
139,264, with its data area starting at sector 212,992 on an 8 MiB Allocation
Unit (AU) boundary, providing 59.38 GiB free. The owner released this card for
erasure. The [boot recovery captures](../boot-slots.md#owner-released-scratch-cards)
exclude FAT32. The original installation and the A3 update are under
`~/.cache/sunstoneos/evidence/` in `3-1-boot-20261224` and
`3-1-cold-20261227` respectively.

On port 3-1, a RAM-booted image created and closed a 64 KiB file on FAT32, and
after reset reopened and verified every byte at 200 MHz SDR104 with 1.8 V
signalling. Both runs returned to FEL (records `1798159414707561924-145b4723`
and `1798159456175543012-80bb8844` in
[storage evidence](../evidence/storage.jsonl)).

The replacement card uses the [8 MiB boot layout](../boot-slots.md#card-layout).
Both slots hold `ssh-shell`. Slot A generation 3 is the default. The
installer verified slot B generation 2 before replacing A1. The gated
first stage and monitor stayed unchanged. During [requested boots](../evidence/storage.jsonl)
USB became ready after 6.084 s on A3 (`1798404574311001120-8f3c5ac2`)
and 6.088 s on B2 (`1798174724063959306-a9ada7db`).

After the owner cycled USB power, A3 started without a host boot request.
The [first contact](../evidence/storage.jsonl) (`1798409097382379997-8d0ba81f`)
found a running `ssh-shell` application and a mounted FAT32 volume.
The [24 MHz counter](../designs/card-boot.md#the-boot-timeline-records-each-handover)
placed OS readiness at 5.814 s and application entry at 5.906 s from
counter start. The runner saw FEL 0.810 s after requesting `reboot usb`
and verified the live ROM and a clean stop. The console used USB throughout.
This run did not test an SSH login.

The loader can try B2 if it cannot load A3. A failure after A3 starts
does not select B2 on the next boot. The installed loaders predate
[one-shot trials](../boot-slots.md#try-a-candidate-on-a-working-image).
The host model checks that a pending update preserves the previous
selection and that replacing a pending trial requires its slot and generation.

On B2, `/sunstone/boot.txt` with `disable=display` suppressed
the display task. The console reported `boot=disabled` for display and the
camera task still ran. Setting the locale to `en`, repeating it and clearing
it wrote 12, 0 and 8 sectors respectively. These are host writes to the
card. Internal flash wear is unknown. The temporary policy took nine sectors
to create and eight to remove. A read-only remount confirmed the policy,
locale and staging files were absent. See [storage records](../evidence/storage.jsonl)
`1798330733568214975-ac718f70`, `1798330792298623818-92e38023` and
`1798330818257312131-66113746`.

## Runtime architecture and ownership

On a card boot, the storage worker mounts the card's FAT32 data partition over
SMHC0 and serializes file requests from applications and system services. On a
bench boot, the storage worker mounts a FAT32 image in DRAM while allowing an
application to open the physical card separately as a block device. The
[FAT32 read cursor](../../checks/fat32-read-cursor.py) rejects self-loops and
out-of-volume cluster links while seeking and copying, though it does not
detect multi-cluster cycles, and a failed read can leave a partial copy in the
caller's buffer.

The SD owner serializes SMHC0 access. The OS can write one FAT32 partition
starting at sector 139,264 or later. An explicit bench update may also open
the header and payload range of slot A, slot B or the monitor package.
Keep a verified host backup before writing unless the owner has explicitly
released that card for erasure. See [storage rules](../goal.md#preserve-recovery-and-storage) and
[write admission](../sd-card.md#9-write-admission).

Write-approved bench launches pass the approved Card Identification (CID) and capacity to the
OS. Scratch-card records must store the independently identified capacity in
512-byte sectors because neither a partition length nor a backup sector count
establishes full card capacity. During media recovery, if re-identification
cannot confirm the same card and restart interrupts, the owner retires the
session before retrying I/O. For a multi-block read ending on the card's last
sector, card removal during the final status command stops retries.
After masking interrupts, the driver checks the raw status just before
reset. In the host model, a removal at this point kept the read buffer
reserved and prevented a new command. Autonomous card boot uses the card's
own mount policy ([bench contract](../board-runner.md)).

The SD owner publishes the first open result to every waiting task. During
identification it polls with completion interrupts masked, then arms the
interrupt for data transfers. SDR104 defaults to 200 MHz, falling back to a
150 MHz sweep if the 200 MHz tuning window is too narrow before trying lower
modes. On port 3-3, the board log measured 157 ms from open start to
identification and 5 ms from identification to a mounted volume using the
single-pass sweep and delay-range confirmation
([card timing](../sd-card.md#3-identification),
[record `1797811663189660166-e312c061`](../evidence/radio.jsonl)).

The main task's supervision allowance for open is about 1,530 s with 200 MHz
enabled and 1,035 s with 200 MHz disabled, summing the worst-case
identification, recovery, and close bounds. Request supervision distinguishes
read, write, ACMD13, memory registration, and close operations. The write
allowance advances whenever the owner observes transfer progress or enters
bounded recovery. The owner holds each caller's posted request until
completion, and a system stop caps device operations at the stop deadline
([owner waits and bounds](../designs/sd-owner-events.md)).

When the file request queue drains with no file open for writing, the storage
worker marks a dirty FAT32 volume clean. This shortens the next mount while
adding extra metadata writes when write bursts arrive separately. `diag/sd0`
reports confirmed `written_sectors` since boot as a count of logical card
writes, which does not measure internal flash wear. The scratch formatter
aligns the data area to the card's AU boundary when creating a new volume,
while existing volumes keep their geometry ([SD card reference](../sd-card.md)).

During shutdown, the storage worker retires file requests and unmounts before
the SD owner closes. The SD owner reaches `DONE` after native close when it has
performed only reads, left the write session untouched, or finished a
consistent transaction. It tracks unsafe write phases independently of
application memory. Reaching shutdown or failure in phases `0x921` through
`0x92c` publishes `FAULT`, retains controller resources, and leaves the
interrupted filesystem for mount-time recovery. A board failure-return run on
port 3-3 verified 512 MiB with zero watchdog resets and zero secondary owner
faults, including overlap with loader close
([owner audit](../designs/failure-return-audit.md),
[failure-return evidence](../evidence/failure-return.jsonl)).

| Capability | Evidence status | Result | Record |
| --- | --- | --- | --- |
| PIO read at 50 MHz, four-bit, 3.3 V | Board | 21.4 to 21.9 MB/s per request | `1793602100319385552-a0551753` |
| Descriptor DMA read of 64 KiB | Board | Sixteen descriptors completed in 3,332 µs. CRCs matched PIO. | [DMA evidence](../evidence/sd-dma.jsonl), `sd-dma-chain-read` |
| [Configurable FAT32 reads](../sd-card.md#5-read-protocol) | Host controller and owner models | An 8,193-sector extent took five requests at the 2,040-sector default and two with a 4 MiB limit. | [Controller](../../checks/sunxi-mmc-write-dma.c), [owner](../../checks/os-quiesce-storage-wait.c) |
| Late read interrupts | Host controller model | The owner collects latched errors after masking the interrupt and before re-identification. A stale CRC error cannot poison the next read. | [Controller](../../drivers/storage/sunxi_mmc.c) |
| Stop during read recovery | Host owner model | After a failed 4 MiB read, a stop before recovery, during re-identification or at the final card lookup retires the media. The caller receives an I/O error with zero bytes and its buffer stays untouched. No second read or interrupt rearm occurs. A late interrupt mask or a busy controller cannot extend the earliest observed stop deadline. Unproven closure keeps DMA memory reserved. Physical controller shutdown remains open. | [Cases 22–30](../../checks/os-quiesce-storage-wait.c) |
| [Physical reads through the SD owner](../sd-card.md#5-read-protocol) | Board on 3-1 | Two passes per limit over the same 8 MiB at 200 MHz reached 89.27 MB/s with 2,040 sectors and 91.50 MB/s with 8,192. Every byte matched. | [`1797953275068285711-d82e101f`](../evidence/storage.jsonl) |
| SD Status (ACMD13) and FAT32 mount | Board | 4 MiB allocation unit reported in 519 µs | `1793612289390889939-c86b87e7`, `1793602559946667231-3a060254` |
| Read after 1.8 V re-entry | Board on 3-3 | SDR25 at 21.4 MB/s per request. The SDR50 recovery probe tuned at 100 MHz and read at 39.2 MB/s per request. | `1793649661736969334-9742cb48`, `1793667245855934208-55d19b3c` |
| SDR104 read at 200 MHz, 1.8 V | Board on both ports | 512 MiB file at 40.43 MB/s on 3-3 and 4,211,200-byte raw load at 86.17 MB/s on 3-1. Both digests matched. | `1796969303767411811-16098c46`, `1796969303782380014-8ee9ba71` |
| FAT32 write at 150 MHz SDR104, 1.8 V | Board on 3-3 | Flushed 512 MiB at 13.2 MB/s with zero restarts. Read-back at 46.5 MB/s had zero mismatches. | `1793692393910115727-f58db0e9`, `1793692075400545011-09988217` |
| FAT32 write at 200 MHz SDR104, 1.8 V | Board on 3-3 | About 84 MB in four paced files with zero mismatches or restarts | `1796969450950308092-63ac2282` |
| Owner startup and bounded read-only requests | Board on 3-3 | A cold card switched to 1.8 V and ran at 150 MHz. Open, ACMD13, region registration and close finished within their allowances. | `1796717516668170210-162af04e` |
| SD request supervision | Host | Request allowances cover the main task's wait. Write progress updates the allowance while the owner holds the request. | [Owner check](../../checks/event-sd.py) |
| File operations across remount | Board on 3-3 | Create, append, sync, close, reopen, rename, replace and unlink passed. Verified 224 MiB with zero mismatches. | `1796805694700392104-10a0eb03` |
| SD write-behind | Board on 3-3 | With the closing sync, 64 KiB and 1 MiB requests sustained about 12.45 MB/s. At 8 MB/s offered load, calls took at most 1.73 ms with a 16 MiB buffer. | `1796807181694947465-2b33dc47` |
| Watchdog reset during file writes | Board on 3-3, two cuts | The volume recovered all synced bytes. The unsynced tail was absent. Recovery freed four orphan clusters after one cut. | `1796807437582117648-bbe6394c`, `1796807608969171821-563dcda0` |
| Card slot plans, install, update and rollback | Host | The slot holds the image. Its inputs are files on FAT32. | [Boot slots](../boot-slots.md#install-update-and-rollback) |
| Bench microSD boot-area writer | Board on 3-3 | Backed-up writes of helpers, the DRAM restore record and the first stage read back without mismatches. Sector zero stayed intact and FAT32 mounted. | [DRAM restore runbook](../board-runbooks/card-dram-restore.md), `1797798466874671417-8249fcea`, `1797798526215196210-c4feff35`, `1797800411330158132-96ddf06c` |
| Autonomous power-on into an earlier stop-on-finish slot format | Board on 3-3 | At first FEL contact after the power cycle, GP2 was `0x0c0240b1`, LAST `0x01115000`, FAULT zero and FAR `0x7d1c0955`. | [Card boot design](../designs/card-boot.md#stage-4-autonomous-power-on), [`card-boot-stage4-power-up-3-3`](../evidence/card-fel-recovery.jsonl) |

The [FAT model](../../checks/fat32-rw.c) checks pending writes through long
filenames and 8.3 short aliases, including file creation inside an empty
directory. The [volume service](../../apps/os/volume.c) also returns `-EBUSY`
when a caller tries to remove a directory that still has an open directory
listing, and enforces resolved-cluster access boundaries on `/sunstone/wifi`,
`/sunstone/bt`, `/sunstone/ssh`, and `/ssh` so short aliases cannot bypass
restrictions. These checks run on a host RAM volume.

## Open work

1. Verify fallback to slot B on the replacement card on port 3-1.
   Qualify `BOOT`-input renewal for images that continue running,
   reset retirement, and recovery from an interrupted installation
   ([card boot design](../designs/card-boot.md)).
2. Exercise the SD models against the linked OS image across modes and
   operations, and test the owner's request publication, completion, and
   open-result handoffs under ThreadSanitizer
   ([owner model](../../checks/event-sd.py)).
3. Qualify failure return at unsafe filesystem write phases and extend
   interruption tests across additional write points, directories, and cards.
   Host fault injection covers dirty-volume recovery and failed FAT writes
   ([FAT32 fault check](../../checks/fat32-faults.py)).
4. Qualify sustained throughput across additional extents and cards, card
   removal and replacement, and voltage-switch timing. Compare the `DAT0`
   busy-timer flush latency and owner CPU time against the controller's
   busy-clear interrupt
   ([SD card limits](../sd-card.md#11-measured-performance-and-limits)).
5. Double Data Rate 50 MHz (DDR50), GUID Partition Table (GPT), and multiple
   mounted volumes remain open. The storage worker serializes shared file-API
   clients, whereas direct users of the low-level FAT32 layer (`ss_fs`) must
   serialize access to their volume themselves. Qualify contending writers
   through the shared file API ([storage worker](../../apps/os/storage.c)).

## Evidence

Board results live in [the storage evidence](../evidence/storage.jsonl) (add
records with `tools/evidence.py add`). Design and subsystem records live in
[sd-uhs](../evidence/sd-uhs.jsonl),
[sd-uhs-recovery](../evidence/sd-uhs-recovery.jsonl),
[sd-dma](../evidence/sd-dma.jsonl),
[storage-write](../evidence/storage-write.jsonl),
[mmc-multiblock-write](../evidence/mmc-multiblock-write.jsonl),
[region-test-file-write](../evidence/region-test-file-write.jsonl), and
[spi-native-dma](../evidence/spi-native-dma.jsonl).
