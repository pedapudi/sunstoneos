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

<!-- evidence-table:begin -->
126 records in `docs/evidence/storage.jsonl`; run `tools/evidence.py sync` to regenerate this table.

| Entry or record | Date | Port | Image | Outcome | Verdict | Measurements |
| --- | --- | --- | --- | --- | --- | --- |
| `sd-uhs-adoption-write-phases` |  |  | `` | not-run | passed |  |
| `storage-fat32-read-cursor` |  |  | `` | not-run | passed | links_256kib_with_cursor 511, links_1mib_with_cursor 2047, links_256kib_without_cursor 67667, links_1mib_without_cursor 1.0751e+06 |
| `storage-host-coverage-gap` |  |  | `` | not-run | inconclusive |  |
| `storage-interrupt-disabled-throughput` |  |  | `` | not-run | inconclusive |  |
| `storage-write-qualification` |  |  | `` | returned | passed | read_rate 21.7 MB/s, write_rate_flushed 14.7 MB/s, flush_latency_p50 256 ms, flush_latency_p99 803 ms, recovery_metadata_bytes 1536 B |
| `1793601879959343280-f428558f` | 2026-11-02 | 3-1 | `b74bffc8fd32` | watchdog-reset | failed | run_total 30.086 s, reads_done 0 |
| `1793601985766378587-f5397f2b` | 2026-11-02 | 3-1 | `10fc60a38e63` | watchdog-reset | failed | run_total 30.184 s, reads_done 0 |
| `1793602100319385552-a0551753` | 2026-11-02 | 3-1 | `90c035539d6b` | returned | passed | run_total 12.159 s, sustained_rate 19.7 MB/s, per_read_rate_median 21.92 MB/s, per_read_rate_min 21.21 MB/s, per_read_rate_max 21.95 MB/s, bytes_read 2.09715e+07 B, reads 160, identify_time 0.299 s, card_capacity 6.2535e+10 B |
| `1793602559946667231-3a060254` | 2026-11-02 | 3-1 | `2c3d87a420e7` | returned | passed | run_total 11.55 s, free_clusters 1.90744e+06, clusters 1.90744e+06, cluster_size 32768 B, fat_sectors 14912, root_entries 0, run_time 0.728 s |
| `1793612289390889939-c86b87e7` | 2026-11-02 | 3-1 | `190cbba10653` | returned | passed | run_total 13.107 s, allocation_unit 8192, sd_status_read 519 us, identify_time 0.298816 s, backup_sectors 457, card_sectors 1.22139e+08 |
| `1793623788842205312-60954030` | 2026-11-02 | 3-1 | `dbcd215abfcf` | watchdog-reset | inconclusive | run_total 117.595 s, bytes_written 3.85876e+08 B, guard 40 s |
| `1793624020209550742-922a29db` | 2026-11-02 | 3-1 | `190cbba10653` | result-mismatch | passed | run_total 51.094 s, file_size 3.85876e+08 B, chain_clusters 11776, sectors_changed 189 |
| `1793625959251868124-3ed648e5` | 2026-11-02 | 3-1 | `5f83dbc1f8da` | watchdog-reset | inconclusive | run_total 70.944 s, run_limit 52 s, read_calls 5888 |
| `1793631795893042045-0c63a1cc` | 2026-11-02 | 3-1 | `64b8e3bb6957` | result-mismatch | inconclusive | run_total 60.069 s, verified_bytes 2.4327e+08 B, read_rate 6.1 MB/s, mismatches 0, irq_entries 0, owner_wakes 15094 |
| `1793632286777262813-62b0f3bb` | 2026-11-02 | 3-1 | `eed520d8aa4d` | returned | passed | run_total 64.471 s, verified_bytes 3.85876e+08 B, read_rate 21.7 MB/s, mismatches 0, total_time 19.07 s |
| `1793632378497932347-1618d4a8` | 2026-11-02 | 3-1 | `eed520d8aa4d` | returned | passed | run_total 79.176 s, appended 1.50995e+08 B, session_time 10.69 s, flush_rate 14.7 MB/s, flush_p50 256 ms, flush_p99 803 ms, generate_time 0.34 s |
| `1793632483097936083-744016a7` | 2026-11-02 | 3-1 | `190cbba10653` | result-mismatch | passed | run_total 35.738 s, file_size 5.36871e+08 B, chain_clusters 16384 |
| `1793632486531867079-fd56b38d` | 2026-11-02 | 3-1 | `eed520d8aa4d` | result-mismatch | passed | run_total 86.502 s, verified_bytes 5.36871e+08 B, read_rate 21.7 MB/s, mismatches 0, total_time 26.47 s |
| `1793635810117434075-86ece323` | 2026-11-02 | 3-1 | `e57491e16932` | watchdog-reset | passed | run_total 105.425 s, session_deadline 55 s |
| `1793635995914258228-cb1f4fc3` | 2026-11-02 | 3-1 | `190cbba10653` | result-mismatch | passed | run_total 45.603 s, sectors_captured 109 |
| `1793636210564944400-a065537e` | 2026-11-02 | 3-1 | `e57491e16932` | returned | passed | run_total 62.612 s, recoveries 1, recovered_clusters 0, volume_size 4.1943e+07 B, mismatches 0, wear_bytes 1536 B |
| `1793636300522250962-f6977cff` | 2026-11-02 | 3-1 | `190cbba10653` | result-mismatch | passed | run_total 12.863 s, sectors_captured 109 |
| `1793636342034468404-7527d869` | 2026-11-02 | 3-1 | `e57491e16932` | returned | passed | run_total 45.779 s, verified_bytes 5.36871e+08 B, mismatches 0, read_rate 20.3 MB/s, wear_bytes 0 B |
| `1793639891731890732-2700d966` | 2026-11-02 | 3-1 | `01b107634de6` | result-mismatch | passed | run_total 28.085 s, s18a 1, group1_support_bits 32771, au_sectors 8192, max_current 50 mA, group1_support_predicted 31, group1_support_measured 32771 |
| `1793648082135831049-05f70d50` | 2026-11-02 | 3-3 | `9bd1f1ba6475` | watchdog-reset | failed | run_total 29.298 s, reads_done 32, platform_stage 18 |
| `1793649204965774597-d1ed3e86` | 2026-11-02 | 3-3 | `962eb56c8103` | watchdog-reset | inconclusive | run_total 110.438 s, reads_done 32, s18a 0, group1_support_bits 31, crc_fold 93 |
| `1793649661736969334-9742cb48` | 2026-11-02 | 3-3 | `94e4be87f6dd` | result-mismatch | passed | run_total 13.16 s, reads_done 32, per_read_rate_median 21.4 MB/s, identify_time 0.309 s, s18a 0, group1_support_bits 31 |
| `1793650091979550389-eb009a18` | 2026-11-02 | 3-3 | `003fa9e0e17f` | watchdog-reset | failed | run_total 111.186 s |
| `1793650532228649180-1fb49397` | 2026-11-02 | 3-3 | `aa20988e728c` | result-mismatch | inconclusive | run_total 49.23 s, card_clock 150 MHz, tuning_window 48, chosen_delay 40, per_request_rate_median 47.6 MB/s, sustained_rate 27.4 MB/s, bytes_read 6.71089e+07 B, errors 0, tuning_window_passing_delays 58, first_32_median_request 2.51 ms, first_32_rate 52.2 MB/s, all_requests_median 2.76 ms, all_requests_rate 47.6 MB/s, sustained_time 2.446 s, identify_time_with_sweep 0.893 s, requests_over_5ms 127, probe_gap_per_request 0.67 ms |
| `1793650854687556052-db9aee9e` | 2026-11-02 | 3-3 | `9f261cc92409` | watchdog-reset | failed | run_total 75.048 s |
| `1793651292191500240-5493408d` | 2026-11-02 | 3-3 | `31aba5df4dc3` | watchdog-reset | failed | run_total 29.309 s |
| `1793652351260245353-286b63df` | 2026-11-02 | 3-3 | `851a4859bdd6` | result-mismatch | passed | run_total 43.543 s, run_total 43.543 s, card_clock 150 MHz, tuning_window 47, chosen_delay 40, phase_a_mean 5.27 ms, phase_b_mean 5.42 ms, phase_c_mean 6.73 ms, phase_d_mean 4.82 ms, phase_e_mean 1.93 ms, phase_f_mean 2.44 ms, phase_g_mean 3.21 ms, phase_h_mean 6.66 ms, bytes_read 1.25829e+08 B, sustained_rate_all_phases 20.4 MB/s |
| `1793663873502474507-76c206d4` | 2026-11-02 | 3-3 | `15c9d9cdc98d` | result-mismatch | passed | run_total 13.171 s, run_total 0 s, identify_time 0.299 s, s18a 0, group1_support_bits 32799, per_read_rate_median 21.43 MB/s, reads_done 32 |
| `1793666413836584828-d698c21f` | 2026-11-02 | 3-3 | `4ba6d98e7c85` | watchdog-reset | failed | run_total 145.493 s, run_total 0 s |
| `1793666839062917650-d5d01b71` | 2026-11-02 | 3-3 | `5beae9c6b263` | watchdog-reset | failed | run_total 123.102 s, run_total 0 s |
| `1793667245855934208-55d19b3c` | 2026-11-02 | 3-3 | `ea5720010089` | result-mismatch | passed | run_total 148.541 s, run_total 0 s, sdr104_request 2.445 ms, sdr104_retuned_request 2.445 ms, sdr50_request 3.342 ms, sdr25_request 6.059 ms, sdr104_window 48, sdr50_window 64, reads_done 128 |
| `sd-uhs-adoption-3-1-switch` | 2026-11-02 |  | `` | not-run | inconclusive |  |
| `sd-uhs-adoption-3-3-layout-capture` | 2026-11-02 | 3-3 | `99c966ae6350` | result-mismatch | inconclusive |  |
| `sd-uhs-adoption-scratch-card-plan` | 2026-11-02 |  | `` | not-run | inconclusive |  |
| `sd-uhs-adoption-write-second-attempt` | 2026-11-02 |  | `` | not-run | inconclusive |  |
| `sd-uhs-adoption-write-table` | 2026-11-02 |  | `` | returned | inconclusive |  |
| `1793683567666621650-3e3c6631` | 2026-11-03 | 3-3 | `5c866e6806ef` | watchdog-reset | inconclusive |  |
| `1793683923163699289-3c296ae6` | 2026-11-03 | 3-3 | `99c966ae6350` | result-mismatch | inconclusive |  |
| `1793683932704369296-a2880fff` | 2026-11-03 | 3-3 | `99c966ae6350` | result-mismatch | inconclusive |  |
| `1793685607294001067-6c6ebb1d` | 2026-11-03 | 3-3 | `c4ee679e857c` | watchdog-reset | inconclusive |  |
| `1793686672190595430-c7085caf` | 2026-11-03 | 3-3 | `8f5a453e9d8f` | refused-before-launch | inconclusive |  |
| `1793687494152436674-9dcd2cb2` | 2026-11-03 | 3-3 | `8f5a453e9d8f` | watchdog-reset | inconclusive |  |
| `1793687913540627897-0dcbebfc` | 2026-11-03 | 3-3 | `38edac6cf0f7` | watchdog-reset | inconclusive |  |
| `1793688426368337098-abb94372` | 2026-11-03 | 3-3 | `e4457f8e655b` | watchdog-reset | inconclusive |  |
| `1793688694680089992-4e190fcd` | 2026-11-03 | 3-3 | `3899a8578c19` | watchdog-reset | inconclusive |  |
| `1793689119969310811-abcfb6bc` | 2026-11-03 | 3-3 | `3e308c9c6222` | returned | inconclusive |  |
| `1793689196470444588-1be26413` | 2026-11-03 | 3-3 | `3e308c9c6222` | result-mismatch | inconclusive |  |
| `1793689311355151182-d43861f7` | 2026-11-03 | 3-3 | `3e308c9c6222` | returned | inconclusive |  |
| `1793689497237363008-de0d289f` | 2026-11-03 | 3-3 | `83bfe0ba5a1b` | returned | inconclusive |  |
| `1793690349419475462-69bd6c78` | 2026-11-03 | 3-3 | `7d8a20d78016` | returned | failed | run_total 24.42 s, written_bytes 1.52863e+07 B, restarts 4 |
| `1793690518271950065-2379bd2f` | 2026-11-03 | 3-3 | `2cd3d2ea0ecc` | returned | passed | run_total 21.683 s, written_bytes 1.52863e+07 B, restarts 0, owner_time 1.01 s |
| `1793690551898353510-7e2b465d` | 2026-11-03 | 3-3 | `2cd3d2ea0ecc` | watchdog-reset | failed | run_total 21.854 s, run_total 21.9 s |
| `1793690860427726046-3bcb9231` | 2026-11-03 | 3-3 | `fd9b50bd779f` | returned | passed | run_total 21.466 s, written_bytes 1.52863e+07 B, restarts 0 |
| `1793690890150131786-bfd9daeb` | 2026-11-03 | 3-3 | `fd9b50bd779f` | watchdog-reset | failed | run_total 22.79 s, run_total 21.9 s |
| `1793691370707308356-ea4277f1` | 2026-11-03 | 3-3 | `21fd17502717` | watchdog-reset | failed | run_total 21.144 s, run_total 21.1 s |
| `1793691438173510313-2620933c` | 2026-11-03 | 3-3 | `21fd17502717` | watchdog-reset | failed | run_total 21.625 s, run_total 21.1 s |
| `1793691730130275875-f98a0644` | 2026-11-03 | 3-3 | `e3541922da29` | returned | passed | run_total 21.586 s, written_bytes 1.52863e+07 B, restarts 0 |
| `1793691763257856580-edf2f59c` | 2026-11-03 | 3-3 | `e3541922da29` | watchdog-reset | failed | run_total 22.741 s, run_total 21.9 s |
| `1793692002289431339-7dfb06bb` | 2026-11-03 | 3-3 | `215ff6f2fcf2` | returned | passed | run_total 61.47 s, written_bytes 5.36871e+08 B, flush_rate 13.5 MB/s, flush_latency_p50 336 ms, flush_latency_p99 703 ms, restarts 0 |
| `1793692075400545011-09988217` | 2026-11-03 | 3-3 | `215ff6f2fcf2` | returned | passed | run_total 33.819 s, verified_bytes 5.36871e+08 B, mismatches 0, read_rate 46.5 MB/s |
| `1793692362723456455-361d643b` | 2026-11-03 | 3-3 | `cb9bb22b5303` | returned | passed | run_total 22.211 s, written_bytes 1.52863e+07 B, busy_timeouts 1, restarts 0 |
| `1793692393910115727-f58db0e9` | 2026-11-03 | 3-3 | `cb9bb22b5303` | returned | passed | run_total 62.497 s, written_bytes 5.36871e+08 B, flush_rate 13.2 MB/s, busy_timeouts 15, restarts 0 |
| `1794607200843702122-d2ed7876` | 2026-11-13 | 3-3 | `c3a38890ede9` | returned | passed | run_total 27.205 s, run_total 27.205 s, launch 10.676 s, card_hz 1.5e+08 Hz |
| `1796717516668170210-162af04e` | 2026-12-08 | 3-3 | `43ace0d9c283` | returned | failed | run_total 20.73 s, card_hz 1.5e+08 Hz, session_upper_bound 1.42 s, launch 5.536 s |
| `1796805334770769704-432bac88` | 2026-12-09 | 3-3 | `a9ec7d244fd7` | failure-return | failed | run_total 19.529 s |
| `1796805694700392104-10a0eb03` | 2026-12-09 | 3-3 | `9d33f68dad37` | returned | passed | run_total 51.596 s, write_rate_4k 15.25 MB/s, write_rate_64k 12.295 MB/s, write_rate_1m 12.183 MB/s, p99_4k 0.002 ms, p99_64k 0.005 ms, p999_64k 986.419 ms, p99_1m 987.45 ms, max_1m 1019.7 ms, fsync_1m 1002 ms, card_hz 1.5e+08 Hz, busy_timeouts 8, mismatches 0 |
| `1796806435048251244-0bbb5e79` | 2026-12-09 | 3-3 | `5c7064cd3898` | returned | passed | run_total 54.319 s, raw_run_rate 12.38 MB/s, raw_piece_rate 12.3 MB/s, raw_run_max 719 ms, rate_64k 12.54 MB/s, rate_1m 12.05 MB/s, paced_max_4k 222 ms |
| `1796806573268792876-a69109f3` | 2026-12-09 | 3-3 | `56c5c289bf83` | returned | inconclusive | run_total 53.057 s, raw_run_rate 12.38 MB/s, raw_piece_rate 12.45 MB/s, paced_max_4k 221.7 ms, paced_max_64k 222.1 ms, paced_max_1m 223.5 ms |
| `1796806835002331727-33a15965` | 2026-12-09 | 3-3 | `c772bda2fe2f` | returned | inconclusive | run_total 55.356 s, raw_run_rate 12.44 MB/s, slow_call 221.2 ms |
| `1796807181694947465-2b33dc47` | 2026-12-09 | 3-3 | `014e544fb293` | returned | passed | run_total 59.404 s, raw_run_rate 12.46 MB/s, raw_piece_rate 15.34 MB/s, raw_run_max 705 ms, rate_64k 12.46 MB/s, rate_1m 12.45 MB/s, unpaced_p99_64k 58 us, unpaced_p99_1m 701 ms, unpaced_max_1m 701 ms, paced_p50_4k 0.9 us, paced_p50_64k 8.8 us, paced_p50_1m 156 us, paced_p99_4k 1.6 us, paced_p99_64k 564 us, paced_p99_1m 962 us, paced_max_4k 1.71 ms, paced_max_64k 1.73 ms, paced_max_1m 0.96 ms, mismatches 0 |
| `1796807350705575882-ab6a07e0` | 2026-12-09 | 3-3 | `204a8469189d` | watchdog-reset | passed | run_total 71.613 s |
| `1796807437582117648-bbe6394c` | 2026-12-09 | 3-3 | `204a8469189d` | returned | passed | run_total 23.359 s, cut_marker 3.4603e+07 B, cut_size 3.4603e+07 B, cut_records 33, cut_mismatches 0, cut_recoveries 1, cut_recovered_clusters 0 |
| `1796807528689342208-86b4b9db` | 2026-12-09 | 3-3 | `658b491cb649` | watchdog-reset | passed | run_total 71.491 s |
| `1796807608969171821-563dcda0` | 2026-12-09 | 3-3 | `658b491cb649` | returned | passed | run_total 20.721 s, cut_marker 6.81574e+06 B, cut_size 6.81574e+06 B, cut_records 104, cut_mismatches 0, cut_recoveries 1, cut_recovered_clusters 4 |
| `1796942029989883388-ac113207` | 2026-12-10 | 3-3 | `16a840ab07d1` | returned | passed | run_total 9.733 s, captured_sectors 33, identification 298.912 ms, sd_status 0.54 ms, card_clock 50 MHz |
| `1796942084769081500-cc8ce592` | 2026-12-10 | 3-3 | `82a585398c95` | returned | passed | run_total 20.991 s, writers 9, readers 9, path 278 bytes, verified 528384 bytes, card_clock 150 MHz, identification_and_authorization 648.661 ms, mbr_read 0.821 ms, max_write 0.093 ms, max_fsync 123.809 ms, max_read 12.284 ms, retire 6.286 ms |
| `1796968867759458001-6c36519f` | 2026-12-11 | 3-3 | `f3be427f695f` | returned | failed | run_total 40.261 s, load_rate 33.949 MB/s, tuning_width 49 taps, file_bytes 5.36871e+08 B, clock 150 MHz, restarts 0 |
| `1796968867766926421-343efdce` | 2026-12-11 | 3-1 | `f3be427f695f` | returned | passed | run_total 24.395 s, load_rate 66.755 MB/s, tuning_width 43 taps, file_bytes 4.2112e+06 B, clock 150 MHz, restarts 0 |
| `1796968960829623060-d7b647a9` | 2026-12-11 | 3-3 | `16a840ab07d1` | returned | passed | run_total 8.984 s, capture_sectors 33 sectors |
| `1796969115628439435-1749373b` | 2026-12-11 | 3-3 | `1f8418c0a97a` | returned | passed | run_total 39.888 s, paced_4k_max 1.7375 ms, paced_64k_max 0.7131 ms, paced_1m_max 0.9792 ms, paced_1003_max 1.672 ms, paced_4k_overruns 6, paced_1003_overruns 17, odd_read_rate 14.592 MB/s, flushes 24, mismatches 0, clock 150 MHz |
| `1796969227083697462-870ffabf` | 2026-12-11 | 3-3 | `16a840ab07d1` | returned | passed | run_total 11.528 s, capture_sectors 33 sectors |
| `1796969273047529685-aaf8bd4b` | 2026-12-11 | 3-3 | `bc3aa3a94abf` | returned | failed | run_total 44.428 s, paced_4k_max 1.6743 ms, paced_64k_max 0.0659 ms, paced_1m_max 0.2117 ms, paced_1003_max 1.7099 ms, paced_4k_overruns 3, paced_1003_overruns 13, odd_read_rate 55.931 MB/s, flushes 27, mismatches 0, clock 150 MHz |
| `1796969303767411811-16098c46` | 2026-12-11 | 3-3 | `f040db2ac28e` | returned | passed | run_total 40.068 s, load_rate 40.427 MB/s, tuning_width 34 taps, file_bytes 5.36871e+08 B, clock 200 MHz, restarts 0 |
| `1796969303782380014-8ee9ba71` | 2026-12-11 | 3-1 | `f040db2ac28e` | returned | passed | run_total 26.469 s, load_rate 86.173 MB/s, tuning_width 31 taps, file_bytes 4.2112e+06 B, clock 200 MHz, restarts 0 |
| `1796969420188911776-0c775606` | 2026-12-11 | 3-3 | `16a840ab07d1` | returned | passed | run_total 10.338 s, capture_sectors 33 sectors |
| `1796969450950308092-63ac2282` | 2026-12-11 | 3-3 | `30fa1781d552` | returned | passed | run_total 40.41 s, clock 200 MHz, window_width 31 taps, flush_data 8.3714e+07 B, flushes 27, mismatches 0, restarts 0, odd_read_rate 69.331 MB/s, paced_4k_max 1.6799 ms, paced_64k_max 0.0671 ms |
| `1797185130068442806-8953b9bc` | 2026-12-13 | 3-1 | `4f99d0e428fc` | returned | passed | run_total 24.066 s, total 24.07 s |
| `1797185185483863202-3170fd58` | 2026-12-13 | 3-1 | `4f99d0e428fc` | returned | passed | run_total 23.945 s, total 24 s |
| `1797185256246359072-42140fbf` | 2026-12-13 | 3-1 | `72023a7b305d` | returned | passed | run_total 26.134 s, total 26.13 s |
| `1797185382584911019-6b4987a3` | 2026-12-13 | 3-1 | `98bf051ab1d1` | failure-return | failed | run_total 42.555 s |
| `1797185503275248764-e33d198d` | 2026-12-13 | 3-1 | `98bf051ab1d1` | returned | passed | run_total 42.575 s, total 42.58 s |
| `1797185564227151538-46ef5e77` | 2026-12-13 | 3-1 | `98bf051ab1d1` | returned | passed | run_total 26.056 s, total 26.06 s |
| `1797185616036072184-6ee4023e` | 2026-12-13 | 3-1 | `4f99d0e428fc` | watchdog-reset | passed | run_total 32.071 s, return 28.36 s |
| `1797185663988924307-a897de27` | 2026-12-13 | 3-1 | `4f99d0e428fc` | watchdog-reset | passed | run_total 30.986 s, return 28.4 s |
| `1797185796271287970-ce8b1087` | 2026-12-13 | 3-1 | `b36713649296` | returned | inconclusive | run_total 43.04 s |
| `1797185865806898023-19a42a09` | 2026-12-13 | 3-1 | `b36713649296` | returned | passed | run_total 46.223 s, total 46.22 s |
| `1797185935167439789-01d9975f` | 2026-12-13 | 3-1 | `b36713649296` | returned | passed | run_total 43.566 s, total 43.57 s |
| `1797796279876307471-b0fde82d` | 2026-12-20 | 3-3 | `67f00c50ed0c` | returned | passed | run_total 11.272 s, captured_sectors 851 |
| `1797798466874671417-8249fcea` | 2026-12-20 | 3-3 | `e71f8c12aa12` | returned | passed | run_total 14.606 s, extent_sectors 22, written_bytes 11776 B, mismatches 0, write_time 0.009183 s, readback_time 0.001702 s |
| `1797798482815183264-09c1955e` | 2026-12-20 | 3-3 | `e71f8c12aa12` | returned | passed | run_total 13.617 s, extent_sectors 22, written_bytes 11776 B, mismatches 0, write_time 0.009104 s, readback_time 0.001701 s |
| `1797798497149970919-fce2d8f0` | 2026-12-20 | 3-3 | `e71f8c12aa12` | returned | passed | run_total 13.636 s, extent_sectors 23, written_bytes 12288 B, mismatches 0, write_time 0.006578 s, readback_time 0.001749 s |
| `1797798511891418602-7dfbddec` | 2026-12-20 | 3-3 | `e71f8c12aa12` | returned | passed | run_total 13.579 s, extent_sectors 1, written_bytes 1024 B, mismatches 0, write_time 0.003552 s, readback_time 0.000645 s |
| `1797798526215196210-c4feff35` | 2026-12-20 | 3-3 | `e71f8c12aa12` | returned | passed | run_total 13.665 s, extent_sectors 482, written_bytes 247296 B, mismatches 0, write_time 0.038504 s, readback_time 0.025253 s |
| `1797798549385605862-42dd51be` | 2026-12-20 | 3-3 | `67f00c50ed0c` | returned | passed | run_total 10.428 s, captured_sectors 851 |
| `1797800381658121554-7fe5aaa8` | 2026-12-20 | 3-3 | `e71f8c12aa12` | returned | passed | run_total 14.505 s, extent_sectors 22, written_bytes 11776 B, mismatches 0, write_time 0.006556 s, readback_time 0.001699 s |
| `1797800396997372917-704e5bac` | 2026-12-20 | 3-3 | `e71f8c12aa12` | returned | passed | run_total 13.469 s, extent_sectors 22, written_bytes 11776 B, mismatches 0, write_time 0.006555 s, readback_time 0.001701 s |
| `1797800411330158132-96ddf06c` | 2026-12-20 | 3-3 | `e71f8c12aa12` | returned | passed | run_total 13.565 s, extent_sectors 482, written_bytes 247296 B, mismatches 0, write_time 0.03569 s, readback_time 0.025244 s |
| `1797953275068285711-d82e101f` | 2026-12-22 | 3-1 | `b0f2e761a175` | returned | passed | run_total 35.043 s, requests 22, interrupts 22, mismatches 0, restarts 0, irq_rechecks 0, pass_one 93.887 ms, pass_two 91.676 ms, pass_three 91.672 ms, pass_four 94.049 ms, rate_2040 89.271 MB/s, rate_8192 91.505 MB/s, max_request_2040 11.936 ms, max_request_8192 46.039 ms |
| `1798145343865573917-84e8d5e1` | 2026-12-24 | 3-1 | `1f9c1239e863` | returned | passed | run_total 12.175 s, card_sectors 1.24735e+08, sectors_captured 34, fat32_first 2048, fat32_sectors 262144, linux_first 264192, linux_sectors 1.24471e+08 |
| `1798145672466017732-e8ebb6f9` | 2026-12-24 | 3-1 | `1f9c1239e863` | returned | passed | run_total 12.571 s, card_sectors 1.24735e+08, sectors_captured 497 |
| `1798146672008540211-a4928c86` | 2026-12-24 | 3-1 | `bb516ad5ff1c` | returned | passed | run_total 15.973 s, backup_sectors_verified 497, write_commands 1, written_bytes 512 B, written_us 2694 us, readback_us 537 us |
| `1798146726214018461-04514c66` | 2026-12-24 | 3-1 | `e53d699b76d3` | returned | passed | run_total 27.149 s, format_us 4.9878e+06 us, zeroed_bytes 3.11583e+07 B, au_sectors 16384, busy_timeouts 25, restarts 0 |
| `1798146888299807238-a118d1b7` | 2026-12-24 | 3-1 | `1f9c1239e863` | returned | passed | run_total 12.136 s, sectors_captured 39, free_clusters 3.89133e+06, first_cluster_sector 212992 |
| `1798159414707561924-145b4723` | 2026-12-24 | 3-1 | `039ea1c5cc11` | returned | passed | run_total 22.239 s, file_bytes 65536 B, wear_bytes 87552 B, restarts 0 |
| `1798159456175543012-80bb8844` | 2026-12-24 | 3-1 | `039ea1c5cc11` | returned | passed | run_total 22.021 s, volume_file_bytes 65536 B, verified_bytes 65536 B, mismatches 0, restarts 0 |
| `1798174010171895618-6503cb2e` | 2026-12-24 | 3-1 | `1f9c1239e863` | returned | passed | run_total 12.724 s, captured_sectors 581, clock 50 MHz |
| `1798174297289740643-3fae509c` | 2026-12-24 | 3-1 | `1f9c1239e863` | returned | passed | run_total 22.893 s, captured_sectors 10371, clock 50 MHz |
| `1798174522353952790-ddd00d8e` | 2026-12-24 | 3-1 | `3f64eacbcb91` | returned | passed | run_total 26.511 s, written_sectors 4852, read_sectors 14550, recoveries 0 |
| `1798174578254235932-8fa0ef35` | 2026-12-24 | 3-1 | `3f64eacbcb91` | returned | passed | run_total 26.345 s, written_sectors 5588, read_sectors 16762, recoveries 0 |
| `1798174681091715840-41edf140` | 2026-12-24 | 3-1 | `0a17f8d74332` | returned | passed | run_total 14.865 s, verified_sectors 497, first_stage_sectors 482, write 40.034 ms, readback 24.853 ms, mismatches 0 |
| `1798174724063959306-a9ada7db` | 2026-12-24 | 3-1 | `1d0d71f6d3f7` | watchdog-reset | passed | run_total 127.135 s, os_usb 6.088 s, fault 0 |
<!-- evidence-table:end -->
