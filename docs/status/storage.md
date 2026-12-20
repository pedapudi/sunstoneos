# Storage and autonomous card boot

**Status: implemented.**

Native SD identification, bounded reads, backup-first updates (retired 2026-12-13), slot loading, cold entry, descriptor-DMA reads, the FAT32 write service and UHS-I SDR104 reads have software evidence. Reads, bounded writes and SDR104 reads on the 62.5 GB and 32 GB cards are board-qualified within the scope below. Neither board has populated eMMC or UFS (host-tested only); the failed UFS probe stays disabled.

**Board-qualified scope:** Both ports passed exact SDR104 reads at 150 and 200 MHz with 1.8 V signalling. The scratch
card on port 3-3 passed exact FAT32 write and read-back at both clocks. Port 3-1 passed bounded CMD25 writes at 50 MHz
and 3.3 V, including a 512 MiB file with append, interruption recovery and read-back. Returning PIO and DMA reads
restored controller state, clocks, pins and saved RAM. Autonomous power-up on port 3-3 boots the flagged slot and
publishes a result on return to FEL ([card boot, stage 4](../designs/card-boot.md#stage-4-autonomous-power-on)).
The card write rules in section 4 of [the goal](../goal.md) require a host backup and an approved target range.

The registered return owner finishes the issued transfer and refuses new
requests. Read-only state, an untouched write session or a completed consistent
filesystem transaction can reach DONE after native close. The owner records a
write-session ID and unsafe phase independently of application memory. Phases
`0x921` through `0x92c` immediately publish FAULT, retain resources and prevent
terminal release; return issues no further metadata write, retry or recovery
transaction ([owner audit](../designs/failure-return-audit.md)).

Failure after reading and hashing 512 MiB is board-qualified on port 3-3: the
expected application record survives, no secondary owner fault is recorded, and
the image returns to FEL without watchdog reset. This scope includes overlap
with loader close, but excludes interrupted writes and transport recovery
([failure-return record](../evidence/failure-return.jsonl)).

| Capability | Status | Key figure | Evidence and design |
| --- | --- | --- | --- |
| PIO reads, 50 MHz, four-bit, 3.3 V | qualified on the board | 21.4 to 21.9 MB/s per request | [SD card reference](../sd-card.md); `1793602100319385552-a0551753` |
| Descriptor-DMA read, 64 KiB, sixteen descriptors | qualified on the board | transfer 3,332 us; CRCs match PIO | [SD card reference](../sd-card.md); `sd-dma.jsonl` `sd-dma-chain-read` |
| SD Status (ACMD13), FAT32 mount | qualified on the board | allocation unit 4 MiB (8,192 sectors) in 519 us; 457 sectors backed up | `1793612289390889939-c86b87e7`, `1793602559946667231-3a060254` |
| FAT32 write service, CMD25 DMA writes | qualified on the board | 14.7 MB/s flushed; flush p50 256 ms, p99 803 ms; recovery after a cut writes 1,536 bytes | [SD card reference](../sd-card.md); `storage-write-qualification` |
| Re-entry of a card at 1.8 V, SDR25 | qualified on the board | 21.4 MB/s per request | [SD card reference](../sd-card.md); `1793649661736969334-9742cb48` |
| UHS-I SDR104 at 150 MHz, read only | qualified on the board | 47.6 MB/s per request, 27.4 MB/s sustained; window 16 to 63, delay 40 | [SD card reference](../sd-card.md); `1793650532228649180-1fb49397` |
| Registered failure return after a read | qualified on the board | 512 MiB verified; no watchdog reset or secondary owner fault | [failure-return record](../evidence/failure-return.jsonl) |
| Session-start resolution algorithm | host-tested | 256 cut sessions all usable | [SD card reference](../sd-card.md) |
| FAT32 read cursor | host-tested | 511 links for 256 KiB, against 67,667 | `storage.jsonl` `storage-fat32-read-cursor` |
| UHS-I SDR104 and SDR50 reads in the OS owner, port 3-3 | qualified on the board | 440,401,920-byte file read back at 46.8 MB/s, 0 mismatches | [SD card reference](../sd-card.md); `1793689311355151182-d43861f7` |
| Writes at 1.8 V on scratch card 3-3, SDR104 at 150 MHz | qualified on the board | 512 MiB in 42 s, 13.2 MB/s flushed (card-bound), 0 restarts, 0 mismatches on read-back at 46.5 MB/s | [SD card reference](../sd-card.md); `1793692393910115727-f58db0e9`, `1793692075400545011-09988217` |
| Scratch-card admission (`SSBW0004`) and mode 9 reformat | qualified on the board | format of 15,286,272 bytes | [SD card reference](../sd-card.md) |
| SD owner created at OS start; one open's result for several waiting tasks | qualified on the board | mode 6 read-only open from a cold card, SDR104 at 150 MHz, warm-gate return, no watchdog reset | [SD card reference](../sd-card.md#11-measured-performance-and-limits); `1796717516668170210-162af04e` |
| A bound per SD request kind on the main task's wait | open, ACMD13, region and close qualified on the board; read, write and enable bounds host-tested | on 2026-12-08 the run's session bound (1.42 s, removed 2026-12-13) cut the open short of its 47.4 s bound; now only a stop's deadline caps a request | [request bounds](../sd-card.md#2-layers-and-ownership); `1796717516668170210-162af04e` |
| SDK file API (`sunstone_fs.h`) on the card, port 3-3 | qualified on the board | create, append, fsync, close, reopen, SHA-256 read-back, rename, replace and unlink across two mount cycles; 224 MiB read back, 0 mismatches; 12.2 to 12.3 MB/s at 64 KiB and 1 MiB requests with the closing fsync; p99 call latency 5 us at 64 KiB and 987 ms at 1 MiB (one flush) | [file API qualification](../sd-card.md#12-how-to-test-a-change); `1796805694700392104-10a0eb03` |
| Write-behind in the file API (SD owner writes one unit while the caller fills the buffer) | qualified on the board | 12.46 and 12.45 MB/s at 64 KiB and 1 MiB requests, 100 percent of the card's 12.46 MB/s in 4 MiB runs; a producer paced at 8 MB/s sees a maximum call of 1.7 ms (16 MiB buffer) | [file API on the card](../sd-card.md#11-measured-performance-and-limits); `1796807181694947465-2b33dc47` |
| Power loss during file API writes (run end, watchdog reset) | qualified on the board, two cuts | the volume mounts with recovery; every fsynced byte intact and every byte the stream; the unsynced tail absent; one cut freed 4 clusters between a chain and its directory entry | [interrupted writes](../sd-card.md#10-the-fat32-layer); `1796807437582117648-bbe6394c`, `1796807608969171821-563dcda0` |
| DDR50, GPT, multiple volumes | open | | |
| Card slot plans, install, update and rollback | host-tested | A slot holds only the image (`tools/card-boot.py`); its inputs are files on the card's FAT32 partition (`apps/os/card.py files`) | [Boot slots](../boot-slots.md#install-update-and-rollback) |
| Bench microSD boot-area writer (`apps/sd-boot-write-probe`) | qualified on the board (port 3-3) | 8 backed-up writes (helpers, record A, header-last first stage `16:482`) across two builds, 0 mismatches, sector 0 intact, FAT32 mounts | [Card DRAM restore runbook](../board-runbooks/card-dram-restore.md); `1797798466874671417-8249fcea`, `1797798526215196210-c4feff35`, `1797800411330158132-96ddf06c` |
| Autonomous card boot on power-up, port 3-3 | qualified on the board | GP2 `0x0c0240b1`, LAST `0x01115000`, FAULT 0, result word FAR `0x7d1c0955` at the first contact after the owner's power cycle; port 3-1 passed the same boot-once run and awaits its power cycle | [Card boot design](../designs/card-boot.md#stage-4-autonomous-power-on); `card-boot-stage4-power-up-3-3` |

## Open work

1. Autonomous card boot is qualified on port 3-3 for a stop-on-finish image ([card boot](../designs/card-boot.md)). Port 3-1's power cycle, BOOT-input renewal for images that do not stop, reset retirement and installation interruption recovery remain unqualified ([card boot](../designs/card-boot.md)).
2. Extend the linked SD models to cover more combinations of bus mode and operation. The linked-image SD models ran on the standalone SD read image (`checks/storage-read-service.py`, `-sd-modes.py`, `-dma.py`), which was deleted on 2026-12-13 with the board session; the same models on an OS image with the storage service are open. `checks/sd-return-native.py` uses the returning image. The SD path is described in [the SD card reference](../sd-card.md).
3. Measure sustained throughput on broader extents and cards, and qualify card replacement, removal and recovery, and voltage timing.
4. Implement SDR50 and DDR50; add GPT, multiple volumes and clients.
5. Qualify registered failure return during filesystem writes, including each retained unsafe phase. Existing write qualification also needs more interruption points, other cards, directories other than `/sunstone-test/` and concurrent writers.
6. Closed: the application runs at EL1 in the kernel's table, one trust domain with the OS, so no mapping of kernel and driver data is planned against it ([memory protection](../memory-protection.md#in-the-os-image-the-application-and-the-os-are-one-trust-domain)). The service still re-hashes its blob copy on every use.
7. Try the busy-clear interrupt (`THLD.BCIG`, `RINTSTS` bits 17 and 13) in place of the DAT0 busy timer, and compare the flush-latency distribution and the owner task's CPU time.
8. Images that link the SD core without `SUNXI_MMC_READ_ONLY` (the earlier driver probes) are write-capable to the runner and need a rebuild with that definition, or a coordinator approval record, before they run again.
9. Switch the application's verify to `fwr_read_cursor` and run it on the board.
10. Let several tasks write one volume: a queue of requests in the SD owner in place of its single application mailbox, and a priority-inheriting lock per mounted volume in `sunstone_fs.c`. Until then one task per volume writes ([limits](../sd-card.md#11-measured-performance-and-limits)).
11. Qualify the write and enable bounds of item 12 on the board. Run `1796717516668170210-162af04e` (mode 6, read-only) qualified the owner created at OS start and the open, ACMD13, region and close bounds; mode 6 issues no write, so the write piece and the write enable have run only on the host. A write mode on the scratch card, such as mode 0 after mode 9, exercises them. Its prediction states the card's starting state: after a power-off the card answers at 3.3 V and switches once to 1.8 V, and after an earlier open in the same power cycle it still signals 1.8 V and the open reopens it.
12. Run the owner's lock-free handoffs (`post`, `finish`, `publish_ready`) under a pthread harness with ThreadSanitizer. The owner bounds each request using the card timeout, admitted transfer size and recovery ladder. A stop's deadline, when a stop runs, bounds the whole request (`sd_deadline` in `apps/os/large_sd.c`). `checks/event-sd.py` exercises the main task's supervision before and after the request bound. [Request bounds](../sd-card.md#2-layers-and-ownership)
13. `checks/gate-slots.py:case_board_hold` failed one gate with `WAITED 0.85` against its minimum of 0.9 s: the waiting process starts its clock after its interpreter has started, while the parent's 1 s hold starts at the spawn, so a loaded host shortens the measured wait. Start the clock before the spawn, or compare against the hold's own release time.

## Evidence

Board results are records in [`docs/evidence/storage.jsonl`](../evidence/storage.jsonl); add one with `tools/evidence.py add`. Design records are in [sd-uhs](../evidence/sd-uhs.jsonl), [sd-uhs-recovery](../evidence/sd-uhs-recovery.jsonl), [sd-dma](../evidence/sd-dma.jsonl), [storage-write](../evidence/storage-write.jsonl), [mmc-multiblock-write](../evidence/mmc-multiblock-write.jsonl), [region-test-file-write](../evidence/region-test-file-write.jsonl) and [spi-native-dma](../evidence/spi-native-dma.jsonl).

<!-- evidence-table:begin -->
112 records in `docs/evidence/storage.jsonl`; run `tools/evidence.py sync` to regenerate this table.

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
<!-- evidence-table:end -->
