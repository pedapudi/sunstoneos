# Memory, DRAM restoration and DMA

**Status** — Dynamic random-access memory (DRAM) restoration, CPU page tables, Direct Memory Access controller 0 (DMA0) and shared input/output memory management unit (IOMMU) ownership are implemented. Both boards pass March C- over 12,224 MiB after a USB boot-ROM (FEL) training restore. Physical DMA evidence covers specific devices, workloads and address ranges.

## DRAM

The vendor first-stage loader (`boot0`) runs full training or restores a board-specific physical-layer (PHY) record. The FEL wrapper applies `boot0`'s post-training interconnect settings and restores the Cortex-A55 cluster (CPU-L) and DynamIQ Shared Unit (DSU) boot clock point. Native Exception Level 3 (EL3) startup restores the memory bus (MBUS) to 600 MHz. Each OS boot checks for address aliasing before mapping upper memory. The unified memory ledger manages the admitted ranges and reserves the top 2 MiB for the decode probe. [Training restore](../designs/dram-training-restore.md) · [MBUS restore](../designs/mbus-restore.md) · [OS map builder](../../platform/a733-smp-cached/memory.c)

The optional microSD card restore verifies record eligibility before changing PHY state. An ineligible record falls back to full training. A failure after restore starts records the cause in real-time clock (RTC) scratch registers for watchdog recovery, and the recovery gate permits one full retrain after an autonomous cold-boot failure. The OS copies the decision from shared SRAM into the boot log and `diag/dram-restore`. Host checks cover record selection, fallbacks and fault preservation. [Card restore runbook](../board-runbooks/card-dram-restore.md) · [Card boot check](../../checks/card-ddr.py)

| Capability | Evidence | Scope |
| --- | --- | --- |
| Full training and explicit-record FEL restore | Board, both ports | 12,288 MiB reported and two 4 KiB pages verified. The chip-ID (SID) default restore on port 3-1 passed twice, with 879 PHY writes and a 34.12 ms quick check. [Training records](../evidence/dram-training-restore.jsonl) |
| Card restore | Board, port 3-3 | Slot A enumerated USB0 in 8.531 s and 8.532 s, compared with 13.355–13.411 s for full training. The OS reported 12,631,146,496 usable bytes and served SSH and HTTP. The tested OS predated SRAM decision reporting. [Card records](../evidence/dram-training-restore.jsonl) |
| CPU scan, page signatures and March C- | Board, both ports | All 12,224 MiB from `0x44000000` to `0x340000000` passed after a FEL restore, excluding the 64 MiB boot and recovery window. March C- took about 61.3 s on each board (`1797792994412880056-756723ab`, `1797793097229627417-209f018f`). [Qualification records](../evidence/memory-qualification.jsonl) |
| CPU read bandwidth and latency | Board, port 3-1 | In development mode, one Cortex-A76 core read at 14.8 GB/s and all eight cores read at 8.25 GB/s aggregate. Cortex-A76 pointer-chase median latency was 152 ns idle and 416 ns under CPU streaming load. [Bandwidth](../designs/dram-bandwidth.md) · [Memory and DMA records](../evidence/memory-dma.jsonl) |
| Memory-bus priority, latency window and DDR trip | Host | Controller hooks have host checks. Physical display latency under combined Neural Processing Unit (NPU) and DMA load remains open. [Controller](../designs/dram-controller.md) · [Bus priority](../designs/dram-bus-priority.md) |

## DMA

Secure EL3 resets and configures DMA0 before Exception Level 1 (EL1) starts. It confirms that the E902 management core is held in reset, sets and verifies Non-secure access on all 16 channels, routes interrupts to the CPU and confirms the controller is quiet. The core-0 owner adopts that state on first use. Channel 0 serves Inter-IC Sound controller 0 (I2S0) audio and channel 1 copies 1 to 4,096 bytes between two reserved pages. Data spans use up to 35 address bits, while linked descriptors must end at or below `0xfffff800`, the end-of-chain marker. [EL3 startup](../../apps/os/dma-open.c) · [DMA0 owner](../../apps/os/dma.c) · [Address widths](../dma-address-width.md)

The owner cleans source data and descriptors before submission, invalidates destination lines after completion and confirms quiet channels at retirement. If retirement cannot prove a drain, the owner retains prepared buffers and clock leases. Current OS stops reset through the watchdog, so the EL3 restore helper is exercised only by a host fixture. Host checks exercise the combined owner and EL3 startup against modeled registers. [DMA and audio owner check](../../checks/dma-audio-owner.py) · [Startup check](../../checks/os-dma-open.py) · [Owner evidence](../evidence/dma-owner-events.jsonl)

The OS IOMMU owner serializes attach, map, unmap and detach against one shared page directory. Device virtual addresses stay below 4 GiB and backing physical addresses stay below 16 GiB. Each device service supplies spans and permissions, performs payload cache maintenance and drains its master before unmapping. USB stays in bypass. Backing allocations must outlive the hardware operation and any retained access. [IOMMU](../iommu.md) · [DMA](../dma.md)

| Capability | Evidence | Scope |
| --- | --- | --- |
| DMA0 I2S0 capture and retirement | Board, port 3-3 | Internal cyclic loopback covers cancel, drain, reopen and a held capture copy across overrun. A separate returning image captured 8,192 zero samples from biased I2S0 and restored pin, interrupt, clock and Secure DMA state. [Audio records](../evidence/audio.jsonl) |
| High physical addresses | Board, port 3-1 | A ledger-backed workload completed 22,932 DMA0 copies with zero mismatches at data address `0x300600000`, alongside concurrent GPU and NPU work (`1797229136034569685-8c043b82`). 2D graphics accelerator (G2D) translation and SD read staging also passed at selected high addresses. [Unified memory records](../evidence/unified-memory.jsonl) |
| IOMMU remap and retirement | Board | G2D master 10 reused device addresses over alternating physical buffers with exact output and clean fault scans. Returning media fixtures cover video decoder (VE0) masters 6 and 7 and deinterlacer (DI301) master 9. [IOMMU records](../evidence/iommu.jsonl) · [Video](video.md) |
| DMA0 RAM copies | Board, port 3-3 | Main and a worker each completed 4,096- and 1,025-byte copies by interrupt. A worker copied 1,025 bytes from offset 77 to offset 157 with both margins intact (`1797991683794349139-64b8d53c`). A 1,028-byte copy completed during [stereo loopback](../evidence/audio.jsonl) (`1797978113374110375-4289bbcf`). [Memory and DMA records](../evidence/memory-dma.jsonl) |
| DMA1 | Unimplemented | CPUS-domain request routing, DRAM request encoding and controller ownership remain unresolved. [DMA1](../dma.md#dma1-request-routing-remains-unresolved) |

## Open work

1. Verify fault containment during concurrent I2S0 and RAM transfers and test DMA address limits on both boards. The memory qualification probe still refuses its DMA test bits.
2. Confirm the card restore decision in the boot log on hardware, test corrupt-record fallback and forced `card_stop` recovery to FEL, and run March C- after card restore. Temperature-stamped records across the operating range and lower DRAM operating points remain open.
3. Qualify backing-page ownership through device completion and refusal, external-pool mappings, remaining IOMMU masters and faults under concurrent traffic. Measure CPU latency under combined NPU and DMA load. Physical static secondary-core-off ownership for the [probe contract](../board-probe-contract.md) remains open.

## Evidence

Inspect formatted tables from the evidence logs with `tools/evidence.py table SUBSYSTEM`.

[Memory and DMA](../evidence/memory-dma.jsonl) ·
[DRAM fast boot](../evidence/dram-fast-boot.jsonl) ·
[DRAM controller](../evidence/dram-controller.jsonl) ·
[DRAM bus priority](../evidence/dram-bus-priority.jsonl)
