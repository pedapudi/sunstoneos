# Memory, DRAM restoration and DMA

**Status** — DRAM restoration, CPU mappings, DMA0 and shared IOMMU ownership
are implemented. Both boards pass March C- over 12,224 MiB after a FEL training
restore. Physical DMA evidence covers specific devices, workloads and ranges.

## DRAM

Boot0 performs full training or restores a board-specific PHY record. The FEL
wrapper applies boot0's post-training interconnect settings and restores the
CPU-L and DSU boot clock point. Native EL3 restores MBUS to 600 MHz. Each OS
boot checks for address aliasing before mapping upper memory. The application
ledger uses the mappings admitted by that check and reserves the top 2 MiB
for the probe. [Training restore](../designs/dram-training-restore.md) ·
[MBUS restore](../designs/mbus-restore.md) ·
[OS map builder](../../platform/a733-smp-cached/memory.c)

The optional card restore checks record eligibility before changing the PHY.
A declined record takes the full-training path. A failure after restore starts
records the cause for watchdog recovery. The recovery gate supports one full
retrain after an autonomous cold-boot failure. The OS reads the decision from
SRAM into the boot log and `diag/dram-restore`. Host checks exercise these
paths, including record selection and fault preservation.
[Card restore runbook](../board-runbooks/card-dram-restore.md) ·
[Card boot check](../../checks/card-ddr.py)

| Capability | Evidence | Scope |
| --- | --- | --- |
| Full training and explicit-record FEL restore | Board, both ports | 12,288 MiB reported and two 4 KiB pages compared. The SID-selected restore on port 3-1 passed twice, with 879 PHY writes and a 34.12 ms quick check. [Training records](../evidence/dram-training-restore.jsonl) |
| Card restore | Board, port 3-3 | Slot A enumerated USB0 in 8.531 and 8.532 s, compared with 13.355–13.411 s for full training. The OS reported 12,631,146,496 usable bytes and served SSH and HTTP. The tested OS did not read the SRAM decision. [Card records](../evidence/dram-training-restore.jsonl) |
| CPU scan, page signatures and March C- | Board, both ports | All 12,224 MiB from `0x44000000` up to `0x340000000` passed after a FEL restore. The probe excludes the 64 MiB boot and recovery window. March C- took about 61.3 s on each board. `1797792994412880056-756723ab`, `1797793097229627417-209f018f`. [Qualification records](../evidence/memory-qualification.jsonl) |
| CPU read bandwidth and latency | Board, port 3-1 | In development mode, one A76 read at 14.8 GB/s and eight cores at 8.25 GB/s aggregate. A76 pointer-chase median latency was 152 ns idle and 416 ns under CPU streaming load. [Bandwidth](../designs/dram-bandwidth.md) · [Memory and DMA records](../evidence/memory-dma.jsonl) |
| Memory-bus priority, latency window and DDR trip | Host | The controller hooks have focused checks. Physical latency under combined NPU and DMA load remains open. [Controller](../designs/dram-controller.md) · [Bus priority](../designs/dram-bus-priority.md) |

## DMA

Secure EL3 resets and configures DMA0 before EL1 starts. It checks that E902
is held, writes and verifies all channel security bits for Non-secure access,
routes interrupts to the CPU and checks the controller is quiet. The core-0
owner adopts that state on first use. Channel 0 serves I2S0 and channel 1
copies 1 to 4,096 bytes between two reserved pages. Data spans use up to 35 address
bits. Linked descriptors must end at or below `0xfffff800`, the
end-of-chain marker. [EL3 startup](../../apps/os/dma-open.c) ·
[DMA0 owner](../../apps/os/dma.c) · [Address widths](../dma-address-width.md)

The owner cleans input and descriptors before submission, invalidates output
for CPU use after completion and verifies quiet channels at retirement.
Prepared buffers remain under the owner when retirement cannot establish a
drain. Current reboot uses the watchdog after shutdown. The EL3 restore
helper is exercised by a host fixture, with no call from that reboot path.
Host checks exercise the combined owner and EL3 startup against
modeled registers. Earlier FreeRTOS emulator records cover waits and service
retirement with modeled DMA completion.
[DMA and audio owner check](../../checks/dma-audio-owner.py) ·
[Startup check](../../checks/os-dma-open.py) ·
[Owner evidence](../evidence/dma-owner-events.jsonl)

The OS IOMMU owner serializes attach, map and detach against a shared page
directory. Device virtual addresses are below 4 GiB and backing physical
addresses are below 16 GiB. A device service supplies spans and permissions,
performs payload cache maintenance and drains its master before removal.
USB stays in bypass. A mapping reserves an I/O address range. The backing
allocation also needs a lifetime covering the operation and any retained
hardware access. [IOMMU](../iommu.md) · [DMA memory](../dma-memory.md)

| Capability | Evidence | Scope |
| --- | --- | --- |
| DMA0 I2S0 capture and retirement | Board, port 3-3 | Internal cyclic loopback covers cancel, drain, reopen and a held capture copy across overrun. A separate returning OS image captured 8,192 zero samples from biased I2S0 and restored pin, interrupt, clock and Secure DMA state. [Audio records](../evidence/audio.jsonl) |
| High physical addresses | Board, port 3-1 | A ledger-backed workload completed 22,932 DMA0 copies with zero mismatches at data address `0x300600000`, with concurrent GPU and NPU work and normal return. G2D translation and SD read staging also passed at selected high addresses. This evidence applies to those images and placements. `1797229136034569685-8c043b82`. [Unified memory records](../evidence/unified-memory.jsonl) |
| IOMMU remap and retirement | Board | G2D master 10 reused I/O addresses over alternating physical buffers with correct output and clean scans. Returning media fixtures cover VE0 masters 6 and 7 and DI301 master 9. [IOMMU records](../evidence/iommu.jsonl) · [Video](video.md) |
| DMA0 RAM copies | Board, port 3-3 | Main and a separate worker each completed 4,096- and 1,025-byte copies by interrupt. A worker also copied 1,025 bytes from offset 77 to offset 157 with both margins intact (`1797991683794349139-64b8d53c`). A 1,028-byte copy also completed during [stereo loopback](../evidence/audio.jsonl) (`1797978113374110375-4289bbcf`). [Memory and DMA records](../evidence/memory-dma.jsonl) |
| DMA1 | Unimplemented | CPUS request routing, DRAM request encoding and controller ownership remain unresolved. [DMA1](../dma.md#dma1-request-routing-remains-unresolved) |

## Open work

1. Verify fault containment during concurrent I2S0 and RAM transfers and the DMA
   address limits with placements on both boards. The memory probe currently
   refuses its DMA test bits.
2. Confirm the card restore decision in the boot log, exercise corrupt-record
   fallback and forced `card_stop` recovery to FEL, and run March C- after
   card restore. Temperature-stamped records across the operating range and
   lower DRAM operating points still need board evidence.
3. Qualify backing-page ownership through device completion and refusal,
   external-pool mappings, additional IOMMU masters and faults under concurrent
   traffic. Measure CPU latency under combined NPU and DMA load. Physical
   static secondary-OFF ownership for the [probe contract](../board-probe-contract.md)
   remains open.

## Evidence

[Memory and DMA](../evidence/memory-dma.jsonl) ·
[DRAM fast boot](../evidence/dram-fast-boot.jsonl) ·
[DRAM controller](../evidence/dram-controller.jsonl) ·
[DRAM bus priority](../evidence/dram-bus-priority.jsonl)
