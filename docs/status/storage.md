# Storage and autonomous card boot

The OS implements native microSD identification, DMA transfers, one FAT32 volume
and card boot. Both ports passed bit-exact SDR104 reads at 150 and 200 MHz with
1.8 V signalling. The scratch card on port 3-3 passed FAT32 write and read-back
at both clocks. Port 3-1 passed bounded CMD25 writes at 50 MHz and 3.3 V,
with exact read-back. Returning PIO and DMA reads restored controller state, clocks, pins and saved
RAM. Neither board has populated eMMC or UFS. The failed UFS probe stays
disabled. [SD card reference](../sd-card.md) · [Storage inventory](../storage.md)

The replacement 64 GB microSD on 3-1 is scratch storage. It has
124,735,488 sectors. The first 68 MiB are reserved for boot. A single
FAT32 partition fills the rest, starting at sector 139,264. Its data area
starts at sector 212,992 on an 8 MiB allocation unit boundary. The new
volume has 59.38 GiB free. The owner released the card for erasure. The
[boot recovery captures](../boot-slots.md#owner-released-scratch-cards)
cover 10,952 sectors (5.35 MiB) and exclude FAT32. The plans, captures
and installation receipts are under
`~/.cache/sunstoneos/evidence/3-1-boot-20261224`.

On 3-1, a RAM-booted image created and closed a 64 KiB file on FAT32.
After reset it reopened the file and verified all bytes at 200 MHz SDR104
with 1.8 V signalling. Both runs returned to FEL. [Write and read records](../evidence/storage.jsonl)
`1798159414707561924-145b4723` and `1798159456175543012-80bb8844` cover
the physical card.

The replacement uses the [8 MiB boot layout](../boot-slots.md#card-layout).
Slot A holds `hello-compute` generation 1 and B holds `ssh-shell`
generation 2. The installer verified both slots and the monitor. The
[native writer](../../apps/sd-boot-write-probe/README.md) installed the
FEL-gated first stage at 50 MHz SDR25 on the still-powered card.
[Boot record](../evidence/storage.jsonl) `1798174724063959306-a9ada7db`
shows USB ready 6.088 s after a requested card boot. Slot B answered the
console commands and returned to FEL. Physical fallback remains open.

On a card boot the storage worker mounts FAT32 over SMHC0 and serializes file
requests from applications and system services. A bench boot mounts the volume
from DRAM, and an application can open the card separately as a block device.
The [FAT32 read cursor](../../checks/fat32-read-cursor.py) rejects links to
the same cluster or outside the volume while seeking and copying. It does
not detect longer cycles. A failed read can leave a partial copy in memory.

One FreeRTOS SD owner operates the controller in either case. Its write fence
admits the card's FAT32 partition at or after sector 139,264 and temporarily
admits the header and payload of one explicit boot update target. Use the approved
target and preserve a host backup for any data that must survive a write. [SD ownership](../sd-card.md#2-layers-and-ownership) · [Storage rules](../goal.md)

Bench launches pass the approved card ID and capacity to the OS. Record
the independently identified capacity in 512-byte sectors in the scratch
card entry. A partition length or the number of backed-up sectors cannot
establish that capacity. If recovery cannot confirm the same card and
restart interrupts, the owner retires the session before retrying I/O.
For a multi-block read through the last sector, removal during the final
status command also stops retries. The controller model covers this case.
Autonomous boot keeps the card's own mount policy. [Bench contract](../board-runner.md)

The SD owner publishes one open result to every waiter. During identification
it polls with the completion interrupt masked. It then arms the interrupt for
data transfers. The default SDR104 clock is 200 MHz. A narrow tuning window
triggers a 150 MHz sweep before lower modes are considered. On port 3-3 the
board log measured 157 ms from open start to identification and 5 ms from
identification to a mounted volume, with the single-pass sweep and confirmation
of the selected delay range. [Card timing](../sd-card.md#3-identification) · [Board timing record `1797811663189660166-e312c061`](../evidence/radio.jsonl)

The main task's supervision allowance for open is about 1,530 s with 200 MHz
enabled and 1,035 s with it disabled. These are sums of worst-case
identification, recovery and close allowances. Request supervision distinguishes
read, write, ACMD13, memory registration and close. The write allowance advances
when the owner observes progress or enters bounded recovery. The owner keeps
the caller's posted request until completion. A stop caps device operations at
its own deadline. [Owner waits and bounds](../designs/sd-owner-events.md)

When the file request queue drains with no file open for writing, the
worker marks a dirty volume clean. This shortens the next mount at the cost of extra metadata writes
when operations arrive in separate bursts. `diag/sd0` reports confirmed
`written_sectors` since boot. It counts logical card writes, so it cannot
measure internal flash wear. The scratch formatter now aligns the data area
to the card allocation unit when creating a volume. Existing volumes keep
their geometry. See [write costs and card geometry](../sd-card.md).

On stop, the storage worker retires file requests and unmounts before the device
owner closes. The device owner can reach DONE after native close if it has done only reads,
left the write session untouched or completed a consistent transaction. The device owner tracks unsafe
write phases independently of application memory. Phases `0x921` through
`0x92c` publish FAULT and retain resources. The return path leaves the
interrupted filesystem for mount recovery. A board failure-return run verified
512 MiB on port 3-3 with no watchdog reset or secondary owner fault, including
overlap with loader close. [Owner audit](../designs/failure-return-audit.md) · [Failure-return evidence](../evidence/failure-return.jsonl)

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
| Autonomous power-on into a flagged stop-on-finish slot | Board on 3-3 | At first FEL contact after the power cycle, GP2 was `0x0c0240b1`, LAST `0x01115000`, FAULT zero and FAR `0x7d1c0955`. Port 3-1 passed boot-once and awaits a power cycle. | [Card boot design](../designs/card-boot.md#stage-4-autonomous-power-on), [`card-boot-stage4-power-up-3-3`](../evidence/card-fel-recovery.jsonl) |

The [FAT model](../../checks/fat32-rw.c) checks pending writes through
long names and short aliases, including creation inside an otherwise
empty directory. The [volume service](../../apps/os/volume.c) also
refuses to remove a directory with an open listing. These cases have
host coverage on a RAM volume.

## Open work

1. Check autonomous power-on and fallback to A on the replacement card
   on 3-1. Qualify BOOT-input renewal for images that continue running,
   reset retirement and interrupted installation recovery. [Card boot design](../designs/card-boot.md)
2. Exercise the SD models against the linked OS image across modes and
   operations. Exercise the owner's request
   publication, completion and open-result handoffs under ThreadSanitizer.
   [Owner model](../../checks/event-sd.py)
3. Qualify failure return at unsafe filesystem write phases. Extend
   interruption tests across more points, directories and cards. Host
   fault-injection covers dirty-volume recovery and failed FAT writes.
   [FAT32 fault check](../../checks/fat32-faults.py)
4. Qualify sustained throughput on more extents and cards, removal and
   replacement, and voltage timing. Compare the DAT0 timer's flush latency
   and owner CPU time with the controller's busy-clear interrupt.
   [SD card limits](../sd-card.md#11-measured-performance-and-limits)
5. DDR50, GPT and multiple volumes remain open. The storage worker already
   serializes file clients. Direct users of the low-level FAT32 service
   must serialize access to their volume. Qualify contending writers through
   the shared file API. [Storage worker](../../apps/os/storage.c)

## Evidence

Board results are in [the storage evidence](../evidence/storage.jsonl). Add records with `tools/evidence.py add`. Design records are in [sd-uhs](../evidence/sd-uhs.jsonl), [sd-uhs-recovery](../evidence/sd-uhs-recovery.jsonl), [sd-dma](../evidence/sd-dma.jsonl), [storage-write](../evidence/storage-write.jsonl), [mmc-multiblock-write](../evidence/mmc-multiblock-write.jsonl), [region-test-file-write](../evidence/region-test-file-write.jsonl) and [spi-native-dma](../evidence/spi-native-dma.jsonl).
