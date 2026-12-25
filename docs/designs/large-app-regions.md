# Design — large application regions in upper memory

**Status** — Current OS images allocate application memory at runtime through the unified memory ledger (`kernel/umem/umem.c`, `apps/os/large.c`, `apps/os/memory.c`) while running application tasks at Exception Level 1 (EL1) in the kernel's identity tables ([application memory layout](application-memory-layout.md), [status](../status/large-regions.md)). The Exception Level 0 (EL0) declared-region design (`kernel/appmem/app_region.c`) below remains implemented and host-checked (`checks/app-region.py`) and is the basis of the earlier EL0 isolation runs under [Qualified figures](#qualified-figures).

Installed DRAM spans 12 GiB (`0x4000_0000`–`0x3_4000_0000`). The current OS ledger manages decoded ranges from `0x4800_0000` to `0x3_3fe0_0000` (reserving the top 2 MiB for the decode probe), while the EL0 design below targets the 11 GiB interval from `0x8000_0000` upward.

## Current EL1 runtime path vs EL0 declared-region design

In the integrated OS image, `ss_memory_acquire` allocates zeroed 4 KiB pages (or 2 MiB blocks for GPU access) from `kernel/umem/umem.c`, Newlib's heap grows from the same ledger, and applications load inputs with `ss_file_read`. Write-back GPU output is mapped read-only to the CPU (`umem_policy_protect`), while ordinary extents keep the kernel's read-write EL1 mapping. `apps/large-region-test/main.c` exercises 1 GiB acquisition, `/input/read-test` loading and bandwidth passes, and `apps/memory-acquire/main.c` times acquire, zeroing and release on Cortex-A55 and Cortex-A76 cores.

Sharing a live Camera Serial Interface (CSI) frame ring directly with the 2D graphics accelerator (G2D) or Graphics Processing Unit (GPU) queues remains open. Camera rings return plane addresses inside a held ring allocation lacking GPU access flags, while G2D validates allocation bases and GPU queues require GPU access flags (`apps/os/camera.c`, `apps/os/g2d.c`, `apps/os/large.c`).

## EL0 declared-region isolation (`kernel/appmem/app_region.c`)

The EL0 design isolates multiple applications in hardware using per-application `TTBR0_EL1` root tables tagged with Address Space Identifiers (ASIDs, selected by `TCR_EL1.A1 = 0` over a 39-bit input range with a 4 KiB granule).

1. **Ownership.** `app_region_ledger_init()` accepts only ranges verified by `a733_dram_decode_check()`, so a failed decode check yields `APP_REGION_NO_SPACE`. `app_region_acquire()` rounds sizes up to 2 MiB, places regions >= 1 GiB on 1 GiB boundaries when free (using 1 GiB blocks for full slots and 2 MiB blocks for partial slots, costing at most 12 KiB of tables per region) and otherwise picks the smallest fitting gap.
2. **Per-application tables.** `app_space_build()` copies the kernel's level-1 table (keeping slots 0 and 1 identical) and grants EL0 read (`AP[2:1] = 0b11`) or read-write (`0b01`) only on the application's owned spans in slots 2–12. All other upper DRAM stays EL1-only, so cross-application or out-of-bounds EL0 accesses fault. Because stage-1 encodings cannot pair EL1 write with EL0 read-only, the OS loads read-only regions while the kernel table (ASID 0) is active.
3. **Non-global (`nG`) entries.** Every upper-memory descriptor sets `nG` (`A733_EL1_DRAM_BLOCK`) so kernel TLB fills carry ASID 0. Global kernel entries would override application mappings or trigger TLB conflict aborts (Arm ARM D8). With `nG` set, context switches need no TLB flush. `portTASK_SWITCH_HOOK` writes `TTBR0_EL1` and executes `ISB` only when the incoming task's space differs.
4. **Runtime updates.** Adding or releasing a region after start requires break-before-make (`write invalid`, `DSB ISH`, `TLBI ASIDE1IS`, `DSB ISH`, `write entry`, `DSB ISH`, `ISB`). Static boot-time regions skip this.
5. **Cache and planned device grants.** Regions use Normal write-back inner-shareable execute-never mappings (MAIR index 1). No DMA master sees a region by default. A planned grant API (`app_region_device_grant` / `app_region_device_revoke`) checks ownership, address width and direction conflicts before DMA access, and remains unimplemented.

## Card loader for EL0 regions

The EL1 card loader reads either a FAT32 file (`drivers/storage/fat32_rw.c`) or a raw card extent outside partitions and boot areas, requiring a nonzero SHA-256 digest. It double-buffers 128 KiB reads into bounce buffers (overlapping the next card command with CPU copy and ARMv8 SHA-256 hashing in `drivers/storage/storage_digest_ce.S`), keeping CPU copy overhead under 3% of card read time. Although the SD0 internal DMA controller (IDMAC) has since passed board tests above 4 GiB ([DMA address widths](../dma-address-width.md)), the 23.25 s read time in the 512 MiB test below was bounded by the 50 MHz 4-bit high-speed bus (the bounce copy took 0.154 s).

## Host check (`checks/app-region.py`)

`checks/app-region.py` compiles `kernel/appmem/app_region.c` under sanitizers and walks generated tables with an independent stage-1 translation and TLB model. It verifies EL0 isolation across spaces, read-only write faults, exact 1 GiB / 2 MiB block counts, ledger refusals, undersized table-arena rollback, non-global ASID behavior (including reproducing global-entry conflicts) and a mutation that makes read-only regions writable.

## Qualified figures

Board runs of the EL0 region probes and reference storage/memory tests on port 3-1 are listed below. Current EL1 runtime figures live in [status/large-regions.md](../status/large-regions.md).

| Run | Figure | Record (file) |
| --- | --- | --- |
| Memory qualification scan and page signature (`0x4400_0000`–`0x3_4000_0000`) | Zero aliases or beacons, scan 0.555 s, signature 0.975 s | `1793600664425885881-a871e54d` (memory-dma) |
| EL0 probe at 494 MHz (1 GiB, three spaces) | Isolation faults as designed, L2 TLB refills 3 (1 GiB blocks) vs 513 (2 MiB blocks), 3.79 B/cycle | `1793603354809199340-a4ed0f70` (memory-dma) |
| SD read (160 × 128 KiB, profile 2) | 21.9 MB/s per request, 19.7 MB/s sustained | `1793602100319385552-a0551753` (storage) |
| FAT32 volume check | 1,907,437 × 32 KiB clusters, 14,912 FAT sectors, matching FSInfo | `1793602559946667231-3a060254` (storage) |
| 512 MiB file load (50 MHz high-speed mode) | 24.386 s (22.0 MB/s, read 23.253 s, copy 0.154 s, hash 0.979 s), digest matched | `1793633314510847134-f446c660` (memory-dma) |
| Task switch and read bandwidth | 4.40 µs round trip (same space) vs 4.36 µs (`TTBR0_EL1` switch), 12.79 GB/s (40 MiB) and 12.66 GB/s (1 GiB) on one A76 | `1793632829779717086-f7d0d1cf` (memory-dma) |
| 6 GiB region on one A76 core | 12.66 GB/s read, 12.16 GB/s write, 5.84 GB/s copy, 805,306,368 words verified with zero mismatches | `1793637177478128324-7b885910` (memory-dma) |
| 6 GiB EL0 isolation faults | L2 translation fault below, L1 permission fault above and from untagged task | `1793638861895715015-a7176fec`, `1793638933466934204-4dc4152d`, `1793638990638144080-9a9aad2d` (memory-dma) |

## Sources, scope and open work

Table encodings follow Arm ARM DDI 0487, block placement follows Trusted Firmware-A `lib/xlat_tables_v2/xlat_tables_core.c` (adding the 1 GiB preference), and per-space ASID switching follows Linux arm64 (`arch/arm64/mm/context.c`). Demand paging, cross-application sharing and device grants stay out of scope for the EL0 design. Open work is qualifying the current EL1 `large-region-test` file-read path and media-owner buffer holds on hardware, plus scheduler-hook, teardown and ASID-reuse qualification if EL0 isolation is re-enabled.
