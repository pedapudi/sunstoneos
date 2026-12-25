# A733 system IOMMU — fixed device mappings and shared ownership

**Status** — Implemented and host-tested (`checks/a733-iommu-owner.py`, `checks/os-iommu-mutex.py`). Board runs qualify G2D master 10 (including IOVA reuse and physical addresses above 4 GiB), video decoder masters 6 and 7 and deinterlacer master 9 ([IOMMU records](evidence/iommu.jsonl), [G2D records](evidence/g2d.jsonl), [video records](evidence/video.jsonl)).

The [IOMMU owner](../drivers/iommu/a733_iommu_owner.c) is the sole programmer of the A733 system input/output memory management unit (IOMMU). An IOMMU translates device virtual addresses (IOVAs) issued by media and camera peripherals into physical DRAM addresses and enforces read and write permissions, isolating devices to explicitly mapped pages.

## Two banks serve ten physical masters

Two 64 KiB register banks start at `0x03900000` and `0x03910000` (128 KiB total). Each bank holds one page-directory base and a shared second-level translation lookaside buffer (TLB), while each master has a private first-level micro-TLB and bypass control. Following Linux, the OS installs one shared page directory in both banks and keeps no per-master address spaces.

| Global ID | Bank | Local ID | Master | Micro-TLB offset from `0x03900000` |
| --- | --- | --- | --- | --- |
| 0 | 0 | 0 | USB0/USB1 | `0x00400` |
| 1 | 0 | 1 | CSI camera input (including VIPP) | `0x00600` |
| 2 | 0 | 2 | ISP | `0x00800` |
| 3 | 0 | 3 | Video encoder | `0x00a00` |
| 6 | 1 | 0 | Video decoder 0 | `0x10400` |
| 7 | 1 | 1 | Video decoder 1 | `0x10600` |
| 8 | 1 | 2 | Display engine 0 | `0x10800` |
| 9 | 1 | 3 | Deinterlacer | `0x10a00` |
| 10 | 1 | 4 | G2D | `0x10c00` |
| 11 | 1 | 5 | E-paper engine | `0x10e00` |

IDs 4 and 5 are absent and must never receive register accesses, giving a real-master mask of `0x0fcf`. The device tree lists Shared Peripheral Interrupts (SPIs) 170 and 171, version `0x16`, prefetch `0x3007f` and range-invalidation mode 1. A733 User Manual V1.00 (printed page 406) confirms the two banks and 16 GiB address spaces. Its reference to "MMU-600" differs from the chip's Allwinner IOMMU v2 register interface used here.

The Clock Control Unit (CCU) provides separate IOMMU0 (`+0x058c`) and IOMMU1 (`+0x05b4`) gate and reset registers. Accessing any master's micro registers also requires that master's own power domain and clocks to be active. Although Display Engine 0, the deinterlacer, G2D and e-paper share one display power domain, powering that domain alone does not authorize accessing all four micro-register blocks. The USB master has no power-domain entry in the device tree.

## Page-table geometry and address limits

The [public interface](../include/a733_iommu.h) accepts disjoint 4 KiB-aligned `a733_iommu_span` entries specifying IOVA, physical address, byte length and device permissions (`A733_IOMMU_READ`, `A733_IOMMU_WRITE`).

The two-level [Allwinner v2 page table](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/iommu/sunxi-iommu-pgtable.c) uses a 16 KiB directory (4,096 32-bit entries, indexed by IOVA bits 33:22) and one 4 KiB leaf table per touched 4 MiB window (1,024 entries, indexed by IOVA bits 21:12). Directory entries hold the leaf table address and valid bit 0. Leaf entries hold the page address, valid bit 1, read bit 2 and write bit 3. Both formats pack physical address bits 33:32 into entry bits 9:8.

Each span must satisfy `0x1000 <= iova` and `iova + bytes <= A733_IOMMU_IOVA_LIMIT` (4 GiB), and `0x40000000 <= physical` and `physical + bytes <= A733_IOMMU_PHYSICAL_LIMIT` (2^34, 16 GiB). Linux's high-DRAM alias above 16 GiB is unverified and refused ([DMA address widths](dma-address-width.md)).

## Cache invalidation does not prove drain

Global flushes write `3` to each bank's flush register (`+0x30`) and `1` to accessible micro-TLB flush registers (`+0x18`), wait 10 µs (11 µs in code for clock rounding) and clear the global request without a hardware completion bit. Range invalidations for the TLB (`+0x44`/`+0x48`/`+0x54`, shifted by 12) and page-walk cache (`+0x68`/`+0x70`/`+0x6c`, shifted by 22) use the same fixed delay. Because neither flush nor master reset (`+0x10`) proves that in-flight bus transactions have retired, every caller must stop and drain its master before unmapping a span, and must perform payload CPU cache maintenance separately from page-table publication.

## The OS-image owner shares one directory among its masters

The owner (`drivers/iommu/a733_iommu_owner.c`) serializes attach, map, unmap, scan and detach under a mutex across one OS lifetime. Table pages come from the unified allocator as non-cacheable memory, and callers may attach a master only while its power domain and clocks are active.

- **First attach.** The owner leases `A733_CLOCK_IOMMU_SYS` and checks both banks' enable, interrupt and walk status words plus the micro status and bypass words of the attached masters and USB master 0. Any enabled bank or nonzero status refuses the attach without register writes and releases the lease. Otherwise the owner allocates the 16 KiB directory, writes the initial spans and programs both banks in `sunxi_iommu_hw_init` order (directory base, prefetch, range-invalidation modes, interrupts disabled, bypass 0 for attached masters and 1 for USB, global flush, auto-gating and bank enable), reading back every write except flush pulses.
- **Prefetch and USB bypass.** Bank 0 writes prefetch `0x30079` (clearing CSI bit 1 and ISP bit 2 to match the recorded ISP profile) and bank 1 writes `0x3007f` (the value verified with G2D), then rereads bank 0 so an aliased single-register board fails immediately. Later attaches leave prefetch unchanged, so camera and G2D attach in either order. USB stays in bypass because USB DMA runs throughout boot, and untouched masters are never accessed.
- **Later attach and map.** The owner writes new leaf entries (allocating 4 KiB leaf tables on demand), invalidates the TLB (from the first page to eight pages past the span end) and page-walk cache in both banks, and flushes the recipient masters' micro-TLBs while drained. Attach then clears interrupt enable and bypass on the new masters without touching bank-global base or enable registers. Marking the masters attached before their first micro write lets detach restore bypass if a micro write fails.
- **Unmap.** The owner clears leaf entries first (preventing speculative walks from recaching cleared entries), publishes tables, runs bank range invalidation and flushes the drained masters' micro-TLBs. Second-level tables stay allocated until the last detach. Retiring a decoder mapping preserves its guarded aperture so a larger prefix can remap at the same IOVA.
- **Detach.** The owner scans each detached master for faults before writing bypass to 1. If `require_clean` is set (as for the camera), any recorded fault since attach aborts detach and retains the mappings. When peers remain attached, the OS unmaps only the detached master's spans. On the last detach, the owner flushes the remaining active masters and USB (skipping earlier masters that may already be powered off), disables both banks, frees all tables and returns the clock lease. If a bank fails to read back disabled, the owner retains the tables and clock lease.
- **Faults.** Device interrupts stay masked. `a733_iommu_owner_scan()` reads both banks' status, L1 and L2 walk fault words and each reporting master's micro fault address and data before clearing shared bank status (`+0x84`), micro alarms (`+0x34`) and pulsing the reporting masters' reset bits (`+0x10`). Faults stay recorded until that master's next successful attach. Any hardware error, unowned fault source or table allocation failure latches `A733_IOMMU_OWNER_FAULT` (recording step, offset and readback) and blocks further attaches.

## Host checks and sources

- [checks/a733-iommu-owner.py](../checks/a733-iommu-owner.py) runs a register and page-walk model covering G2D and decoder co-attachment, 1,000 alternating 64 MiB G2D remaps, decoder aperture growth, concurrent bank faults, readback mismatches, attach order, prefetch aliasing and two mutants (installing a second directory and omitting micro-TLB flushes).
- [checks/os-iommu-mutex.py](../checks/os-iommu-mutex.py) pauses initialization in the linked image to verify that concurrent callers receive distinct IOVAs.

All Linux anchors refer to revision `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f` in [the board kernel repository](https://github.com/orangepi-xunlong/linux-orangepi/tree/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/iommu), cached under `~/.cache/sunstoneos/sources/iommu/`.

| Source | Basis |
| --- | --- |
| `sunxi-iommu-v2.c:40–155, 460–546, 634–769, 1246–1408` | Registers, two banks, bypass/reset, flush, directory setup, range invalidation and fault clearing |
| `sunxi-iommu-pgtable.h:109–151`, `sunxi-iommu-pgtable.c:25–68, 114–173, 193–235` | 34-bit geometry, directory allocation and leaf entry encoding |
| `arch/arm64/boot/dts/allwinner/sun60iw2p1.dtsi:418–518` | Master IDs, absent slots 4–5, clocks, resets and IRQs |
| A733 User Manual V1.00, printed pages 97–100, 406 (`a733-user-manual-1.00`, SHA-256 `cdd77e5779d3c69d41b5f237f3db3db51c67fdf0f3aca9a2eedc77d9420f248d`) | Clock/reset registers and two-bank topology |

Historical results of removed checks remain in [iommu.jsonl](evidence/iommu.jsonl). Inspect evidence tables with `tools/evidence.py table iommu`.
