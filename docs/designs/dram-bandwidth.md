# Sustained DRAM read bandwidth

**Status** — Board-qualified on port 3-1 for sustained read bandwidth by core set, core-count scaling, pointer-chase latency and Network System Interconnect (NSI) register behavior. Implemented as three returning measurement applications (`apps/dram-bandwidth/`, `apps/dram-scaling/`, `apps/dram-nsi/`). CPU memory latency under Neural Processing Unit (NPU) and DMA load remains open. All board records live in [memory-dma.jsonl](../evidence/memory-dma.jsonl) and [dram-bandwidth.jsonl](../evidence/dram-bandwidth.jsonl).

Speech and language models stream weights from DRAM once per audio or text chunk when batch sizes are small, so sustained read throughput bounds inference speed.

## Measurement applications

| Application | Measures |
| --- | --- |
| `apps/dram-bandwidth/` | Median of eight timed passes across five core sets (one Cortex-A55, one Cortex-A76, both A76, six A55, all eight) over a 40 MiB buffer. Each core reads its own rotating 5 MiB slice using 128-byte vector loads without software prefetch, timed on the 24 MHz counter. The host decoder verifies every slice digest. |
| `apps/dram-scaling/` | Fixed 12 ms windows (one warm-up, three timed) per variant. Each core streams a 3 MiB region and reports bytes read and elapsed time to avoid fast-core idle tails. Variants cover core sets, start staggers, chunk sizes, dual streams, page strides, software prefetch and shared-stream barrier rounds. |
| `apps/dram-nsi/` | Runs the scaling variants at Non-secure Exception Level 1 (EL1) alongside NSI register probes (`boot0` routine `0x48f38` target-agent words, CCU and initiator ports), Arm Performance Monitoring Unit (PMU) counters (`L2D_CACHE_REFILL`, `L3D_CACHE_REFILL`, `BUS_ACCESS`, `BUS_ACCESS_RD`, `STALL_BACKEND`, `MEM_ACCESS`) and NSI port 19, 20, 32 and 33 counters. Write mode writes `boot0`'s nine NSI words in order with `DMB SY`, reads them back and reruns the variants. |

## Memory configuration

- **LPDDR5 bus.** Two 16-bit channels (`dram_type` 8, `dram_tpr13` bit 6) form a 32-bit data bus over 12,288 MiB. Parameter set 5 trains P-state 0 at 2,040 MHz ([DRAM fast boot](dram-fast-boot.md)), corresponding by datasheet convention to 4,080 MT/s and 16.32 GB/s peak pin bandwidth (confirmable by reading LPDDR5 mode registers). Parameter set 1 (2,400 MHz, 19.2 GB/s) is unused on this board.
- **Controller and fabric.** `boot0`'s `init_DRAM` configures scheduling, bank/rank interleaving and address mapping, and its routine `0x49050` stores the nine NSI target-agent words in both card and FEL wrapper boots (`boot/a733/ddr-entry.S`). Exception Level 3 (EL3) restores the memory bus (MBUS) to 600 MHz. The DynamIQ Shared Unit (DSU) and L3 cache run at 1,274 MHz and 1,000 mV (vendor top operating point). Prefetchers keep reset values, and [cpu_coherence.c](../../platform/a733/cpu_coherence.c) applies Arm Trusted Firmware-A Cortex-A76 auxiliary settings.
- **Direct CPU channels and PMU access.** The CPU reaches DRAM through direct channels that no NSI counter observes. All 21 NSI initiator ports read mode 0, priority 0, select 1 and unlimited bandwidth after boot (vendor Linux raises Display Engine to priority 2 and IOMMU to 3, see [bus priority](dram-bus-priority.md)). Non-secure EL1 reads and writes NSI registers without aborting, and a watchdog reset restores reset values. Non-secure EL1 PMU access requires `MDCR_EL2.HPMN`, while EL0 traps ([CPU PMU](../cpu-pmu.md)).

## Qualified figures

Measured on port 3-1 in development DRAM mode at CPU-L 1,794 MHz, CPU-B 2,002 MHz, DSU 1,274 MHz, MBUS 600 MHz, buffer base `0x44000000` and DDR temperature 40–45 °C.

| Quantity | Value | Record |
| --- | --- | --- |
| Pin bandwidth ceiling | 16.32 GB/s | [dram-bandwidth.jsonl](../evidence/dram-bandwidth.jsonl) `dram-bandwidth-reference-comparison` |
| One A55 core | 5.5 GB/s (34% of pin) | [memory-dma.jsonl](../evidence/memory-dma.jsonl) `1793600409082394041-436818e2` |
| One A76 core | 14.8 GB/s (91% of pin) | `1793600409082394041-436818e2` |
| Two A76 cores | 14.1 GB/s (86% of pin) | `1793600409082394041-436818e2` |
| Two, four, six A55 cores | 10.0, 10.8, 9.1 GB/s | `1793600409082394041-436818e2` |
| Four A55 and two A76 cores | 9.4 GB/s | `1793600409082394041-436818e2` |
| All eight cores | 8.25 GB/s (51% of pin) | `1793600409082394041-436818e2` |
| Pass-based first run (one A76, all eight) | 12.69, 8.44 GB/s | `1793597424798692951-6741863a` |
| Writing the nine NSI target-agent words | Eight-core total shifts 0.3% | `1793601453701366920-e6b42159` |
| Refill-to-consumed bytes (A55, 1 and 8 cores) | 1.00 | `1793601713672636837-caad23bd` |
| A55 backend stall fraction (1 and 8 cores) | 0.40, 0.89 | `1793601713672636837-caad23bd` |
| Idle A76 pointer chase (median, p99.99) | 152 ns, 639 ns | `1793604009006779744-6a685222` |
| Loaded A76 pointer chase (median, p99.99) | 416 ns, 1,662 ns | `1793604009213366498-b525353f` |
| Control loop (16 dependent loads, idle vs streaming) | 2.3 µs vs 7.4 µs (max 10.6 µs, zero misses) | `1793604009213366498-b525353f` |
| Weight-streaming encoder layer (24.1 MB, 8 cores, 1 row) | 3.07 ms | `dram-bandwidth-weight-streaming` |

## What limits aggregate throughput

- **Multi-stream contention.** Aggregate read bandwidth drops from 14.8 GB/s on one A76 core to 8.25 GB/s across eight independent cores, while per-core tuning (staggers, 4 KiB chunks, dual streams, software prefetch) shifts six- and eight-core totals by at most 8%.
- **Prefetch efficiency and strides.** Refill traffic matches consumed bytes (1.00×) for sequential reads, while 4 KiB page strides add 25% wasted traffic and cut one A76 core from 14.7 to 6.7 GB/s.
- **Row-buffer and bank locality.** Synchronizing cores onto neighbouring 16 KiB chunks of one stream improves throughput by 22% (six A55 cores) to 28% (eight cores) over distant regions with the same barrier cost. Combined with rising backend stalls (0.40 to 0.89) and loaded latency (152 to 416 ns), the evidence points to lost DRAM row-buffer and bank locality under concurrent independent streams. Proving this directly requires undocumented DRAM controller counters.
- **Application implications.** Maximum streaming bandwidth comes from one or two A76 cores. Multi-core weight streaming benefits from reading adjacent matrix tiles together using lighter synchronization than a 16 KiB barrier. Matrix products stay memory-bound below ~8 activation rows (~10 GB/s effective) and become compute-bound by 14 rows.

## Quality-of-service settings

Vendor `sunxi-nsi.c` exposes per-initiator Quality-of-Service (QoS) controls at `0x02020000 + 0x200 * n`. The boot path leaves inherited values unchanged.

| Setting | Register | Vendor use |
| --- | --- | --- |
| Port priority | `+0x14` bits 3:0 (two 2-bit fields, 0–3) | DE 2, IOMMU 3 |
| High-priority read class | `+0x0c` bit 16 | `boot0` sets bit 0 at `+0x0c` on ISP and CSI ports |
| Absolute bandwidth limit | `+0x28` and `+0x2c` (`nsi_port_set_abs_bwlen`) | Unused in device tree |
| Port mode and I/O select | `+0x10` bits 1:0, `+0x18` bit 0 | Mode 0, select 1 for DE and IOMMU (undocumented) |
| Target-agent words | `+0x14` (ports 29–33), `+0x6c` (ports 34–35) | `boot0` values (undocumented) |

Raising CPU port priority changes loaded chase latency by under 5% when all competitors are CPU cores. Default priorities remain unchanged until NPU and DMA contention is measured (`dram-bandwidth-qos-knobs`).

## Limitations and open work

Pass-based timings understate A76 sets by 14–19% because 5 MiB passes last only 0.4 ms, so rely on the fixed-window figures. The first board image ran 32 of the 52 variants in `apps/dram-scaling/result.h` (software prefetch and shared-stream modes arrived later). Core 0 A55 chase latency reached 2.6 µs p99.99 (9 µs max) idle and 16.6 µs p99.99 (32 µs max) loaded, likely reflecting core-0 OS interrupts.

1. Measure CPU memory latency under concurrent NPU and DMA0 traffic with raised CPU port priorities (`1793603527003752888-c6eca39d`, `1793603527212274330-dcf070c1`, `dram-bandwidth-qos-knobs`).
2. Separate core-0 A55 latency tails from OS tick and interrupt handlers.
3. Read LPDDR5 mode registers or controller timings to confirm the 4,080 MT/s pin rate.
