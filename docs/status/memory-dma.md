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

<!-- evidence-table:begin -->
31 records in `docs/evidence/memory-dma.jsonl`; run `tools/evidence.py sync` to regenerate this table.

| Entry or record | Date | Port | Image | Outcome | Verdict | Measurements |
| --- | --- | --- | --- | --- | --- | --- |
| `1793597424798692951-6741863a` | 2026-11-02 | 3-1 | `4e4f51b1ed5f` | returned | failed | run_total 19.252 s, read_one_a55 5.36 GB/s, read_one_a76 12.69 GB/s, read_two_a76 11.37 GB/s, read_six_a55 9.03 GB/s, read_eight 8.44 GB/s |
| `1793600409082394041-436818e2` | 2026-11-02 | 3-1 | `d7d1b5e761f6` | result-mismatch | failed | run_total 19.902 s, sum_one_a55 5.5 GB/s, sum_two_a55 10.05 GB/s, sum_four_a55 10.77 GB/s, sum_six_a55 9.06 GB/s, sum_one_a76 14.83 GB/s, sum_two_a76 14.02 GB/s, sum_four_a55_two_a76 9.36 GB/s, sum_eight 8.24 GB/s, sum_six_a55_stagger_4096 9.06 GB/s, sum_two_a76_stagger_4096 13.82 GB/s, sum_eight_stagger_4096 8.24 GB/s, sum_six_a55_stagger_65536 9.01 GB/s, sum_two_a76_stagger_65536 13.36 GB/s, sum_eight_stagger_65536 8.23 GB/s, sum_six_a55_stagger_262144 9.06 GB/s, sum_two_a76_stagger_262144 12.87 GB/s, sum_eight_stagger_262144 8.25 GB/s, sum_one_a55_mode1 5.28 GB/s, sum_one_a76_mode1 14.7 GB/s, sum_six_a55_mode1 9.05 GB/s, sum_two_a76_mode1 13.28 GB/s, sum_eight_mode1 8.22 GB/s, sum_one_a55_mode2 4.2 GB/s, sum_one_a76_mode2 12.54 GB/s, sum_six_a55_mode2 8.64 GB/s, sum_two_a76_mode2 13.44 GB/s, sum_eight_mode2 7.91 GB/s, sum_one_a55_mode3 2.19 GB/s, sum_one_a76_mode3 6.73 GB/s, sum_six_a55_mode3 5.76 GB/s, sum_two_a76_mode3 8.53 GB/s, sum_eight_mode3 5.74 GB/s |
| `1793600534434449836-8f1652a3` | 2026-11-02 | 3-1 | `1a8e6ff37cc0` | returned | failed | run_total 20.572 s, sum_one_a55 5.46 GB/s, sum_two_a55 10.02 GB/s, sum_four_a55 10.76 GB/s, sum_six_a55 9.07 GB/s, sum_one_a76 14.81 GB/s, sum_two_a76 14.15 GB/s, sum_four_a55_two_a76 9.34 GB/s, sum_eight 8.27 GB/s, sum_one_a55_swprefetch 4.19 GB/s, sum_two_a55_swprefetch 6.62 GB/s, sum_four_a55_swprefetch 9.53 GB/s, sum_six_a55_swprefetch 8.36 GB/s, sum_one_a76_swprefetch 13.8 GB/s, sum_two_a76_swprefetch 13.75 GB/s, sum_four_a55_two_a76_swprefetch 8.93 GB/s, sum_eight_swprefetch 7.94 GB/s |
| `1793600624723356256-fb710c2d` | 2026-11-02 | 3-1 | `5c6bbac1b12b` | returned | failed | run_total 21.112 s, sum_one_a55 5.49 GB/s, sum_two_a55 10.01 GB/s, sum_four_a55 10.82 GB/s, sum_six_a55 9.07 GB/s, sum_one_a76 14.86 GB/s, sum_two_a76 14.08 GB/s, sum_four_a55_two_a76 9.36 GB/s, sum_eight 8.25 GB/s, sum_one_a55_mode5 5.17 GB/s, sum_two_a55_mode5 4.8 GB/s, sum_four_a55_mode5 7.32 GB/s, sum_six_a55_mode5 7.22 GB/s, sum_one_a76_mode5 12.45 GB/s, sum_two_a76_mode5 11.75 GB/s, sum_four_a55_two_a76_mode5 8.38 GB/s, sum_eight_mode5 7.45 GB/s, sum_four_a55_mode6 6.88 GB/s, sum_six_a55_mode6 5.93 GB/s, sum_two_a76_mode6 11.3 GB/s, sum_eight_mode6 5.84 GB/s |
| `1793600664425885881-a871e54d` | 2026-11-02 | 3-1 | `e271e3b62bb8` | result-mismatch | passed | run_total 12.065 s, scan_pages 6.25869e+06, signature_pages 3.12934e+06, scan_time 0.555 s, signature_time 0.975 s, address_failed 0, mismatches 0 |
| `1793601413670925677-13bb2fa0` | 2026-11-02 | 3-1 | `aa92cd354db2` | returned | passed | run_total 18.779 s, word_202446c 199173, word_202466c 199173, word_2023a14 0, word_2023c14 0, word_2023e14 0, word_2024014 0, word_2024214 0, word_202200c 0, word_202220c 0 |
| `1793601453701366920-e6b42159` | 2026-11-02 | 3-1 | `cb5f5507a6f2` | result-mismatch | failed | run_total 19.957 s, sum_one_a55_before 5.47 GB/s, sum_two_a55_before 9.88 GB/s, sum_four_a55_before 10.82 GB/s, sum_six_a55_before 9.02 GB/s, sum_one_a76_before 14.84 GB/s, sum_two_a76_before 13.33 GB/s, sum_four_a55_two_a76_before 9.36 GB/s, sum_eight_before 8.24 GB/s, sum_one_a55_after 5.46 GB/s, sum_two_a55_after 9.9 GB/s, sum_four_a55_after 10.75 GB/s, sum_six_a55_after 9.06 GB/s, sum_one_a76_after 14.82 GB/s, sum_two_a76_after 13.99 GB/s, sum_four_a55_two_a76_after 9.4 GB/s, sum_eight_after 8.27 GB/s |
| `1793601532141189570-bb534f24` | 2026-11-02 | 3-1 | `3dcc955f1e96` | returned | failed | run_total 20.106 s, sum_one_a55_before 5.49 GB/s, sum_two_a55_before 9.98 GB/s, sum_four_a55_before 10.95 GB/s, sum_six_a55_before 9.07 GB/s, sum_one_a76_before 14.84 GB/s, sum_two_a76_before 14.16 GB/s, sum_four_a55_two_a76_before 9.39 GB/s, sum_eight_before 8.24 GB/s, sum_one_a55_after 5.5 GB/s, sum_two_a55_after 9.96 GB/s, sum_four_a55_after 10.85 GB/s, sum_six_a55_after 9.03 GB/s, sum_one_a76_after 14.82 GB/s, sum_two_a76_after 14.14 GB/s, sum_four_a55_two_a76_after 9.36 GB/s, sum_eight_after 8.26 GB/s |
| `1793601581524930927-ca5ca9c7` | 2026-11-02 | 3-1 | `ccab62e48743` | returned | failed | run_total 20.118 s, sum_one_a55_before 5.5 GB/s, sum_two_a55_before 9.95 GB/s, sum_four_a55_before 10.84 GB/s, sum_six_a55_before 9.07 GB/s, sum_one_a76_before 14.84 GB/s, sum_two_a76_before 14.11 GB/s, sum_four_a55_two_a76_before 9.37 GB/s, sum_eight_before 8.23 GB/s, sum_one_a55_after 5.51 GB/s, sum_one_a76_after 14.82 GB/s, sum_eight_after 8.25 GB/s |
| `1793601713672636837-caad23bd` | 2026-11-02 | 3-1 | `9b1160dc1361` | returned | passed | run_total 19.352 s, sum_one_a55 5.5 GB/s, sum_two_a55 9.89 GB/s, sum_four_a55 10.68 GB/s, sum_six_a55 8.97 GB/s, sum_one_a76 14.83 GB/s, sum_two_a76 14.18 GB/s, sum_four_a55_two_a76 9.35 GB/s, sum_eight 8.26 GB/s, a55_l2_refill_to_consumed_eight 1.006, a55_stall_fraction_eight 0.897, a55_l2_refill_to_consumed_one_a55 1.002, a55_stall_fraction_one_a55 0.398 |
| `1793601793681778248-4e7e5868` | 2026-11-02 | 3-1 | `20c13110294c` | returned | passed | run_total 19.83 s, port2_priority 0, port6_priority 0, port18_priority 0, port19_priority 0, port20_priority 0 |
| `1793603309777289754-ca40363d` | 2026-11-02 | 3-1 | `20c13110294c` | returned | passed | run_total 18.468 s, word_202446c 264709, word_202466c 264709, word_2023a14 63, word_2023c14 127, word_2023e14 15, word_2024014 241, word_2024214 241, word_202200c 1, word_202220c 1 |
| `1793603320437612290-e5eca66b` | 2026-11-02 | 3-1 | `e271e3b62bb8` | result-mismatch | passed | run_total 11.996 s, scan_ticks 1.33193e+07, signature_ticks 2.33955e+07, address_failed 0, mismatch_count 0 |
| `1793603354809199340-a4ed0f70` | 2026-11-02 | 3-1 | `1b2b6e8734ca` | returned | failed | run_total 15.295 s, region_bytes 1.07374e+09 B, read_control_40mib 1.87 GB/s, read_gib_blocks 1.87 GB/s, read_mib2_blocks 1.87 GB/s, cpu_clock 494 MHz, l1d_tlb_refill_gib_blocks 262314, l2d_tlb_refill_gib_blocks 3, l2d_tlb_refill_mib2_blocks 513, dtlb_walk_gib_blocks 2, dtlb_walk_mib2_blocks 512, el0_cases_faulted 7, el0_cases_succeeded 6 |
| `1793603526511445173-2ba7f3fb` | 2026-11-02 | 3-1 | `6a8c39e68d53` | result-mismatch | failed | run_total 19.267 s |
| `1793603526749137798-e9bb5100` | 2026-11-02 | 3-1 | `2a26fb331814` | result-mismatch | failed | run_total 18.815 s |
| `1793603527003752888-c6eca39d` | 2026-11-02 | 3-1 | `acd030a1b5a6` | watchdog-reset | failed | run_total 18.828 s |
| `1793603527212274330-dcf070c1` | 2026-11-02 | 3-1 | `a1c426ac14b4` | refused-before-launch | inconclusive | run_total 0.675 s |
| `1793604009006779744-6a685222` | 2026-11-02 | 3-1 | `2fd76e2a81a0` | returned | passed | run_total 25.627 s, a76_p50_ns_s0 152 ns, a76_p9999_ns_s0 639 ns, a76_max_ns_s0 643 ns, a55_p50_ns_s0 136 ns, a55_p9999_ns_s0 2569 ns, a55_max_ns_s0 9271 ns, ctrl_p50_ns_s0 2302 ns, ctrl_p9999_ns_s0 3069 ns, ctrl_max_ns_s0 3042 ns, ctrl_misses_s0 0, a76_p50_ns_s1 152 ns, a76_p9999_ns_s1 639 ns, a76_max_ns_s1 632 ns, a55_p50_ns_s1 136 ns, a55_p9999_ns_s1 2711 ns, a55_max_ns_s1 8843 ns, ctrl_p50_ns_s1 2302 ns, ctrl_p9999_ns_s1 3069 ns, ctrl_max_ns_s1 3011 ns, ctrl_misses_s1 0, a76_p50_ns_s2 152 ns, a76_p9999_ns_s2 639 ns, a76_max_ns_s2 628 ns, a55_p50_ns_s2 136 ns, a55_p9999_ns_s2 2569 ns, a55_max_ns_s2 9438 ns, ctrl_p50_ns_s2 2302 ns, ctrl_p9999_ns_s2 3069 ns, ctrl_max_ns_s2 3015 ns, ctrl_misses_s2 0 |
| `1793604009213366498-b525353f` | 2026-11-02 | 3-1 | `861b2416c428` | returned | passed | run_total 25.796 s, a76_p50_ns_s0 416 ns, a76_p9999_ns_s0 1662 ns, a76_max_ns_s0 2005 ns, a55_p50_ns_s0 392 ns, a55_p9999_ns_s0 16553 ns, a55_max_ns_s0 32424 ns, ctrl_p50_ns_s0 7417 ns, ctrl_p9999_ns_s0 10230 ns, ctrl_max_ns_s0 10571 ns, ctrl_misses_s0 0, a76_p50_ns_s1 416 ns, a76_p9999_ns_s1 1598 ns, a76_max_ns_s1 1965 ns, a55_p50_ns_s1 392 ns, a55_p9999_ns_s1 16553 ns, a55_max_ns_s1 29009 ns, ctrl_p50_ns_s1 7417 ns, ctrl_p9999_ns_s1 10230 ns, ctrl_max_ns_s1 10061 ns, ctrl_misses_s1 0, a76_p50_ns_s2 416 ns, a76_p9999_ns_s2 1598 ns, a76_max_ns_s2 1979 ns, a55_p50_ns_s2 392 ns, a55_p9999_ns_s2 16553 ns, a55_max_ns_s2 30056 ns, ctrl_p50_ns_s2 7417 ns, ctrl_p9999_ns_s2 10230 ns, ctrl_max_ns_s2 10083 ns, ctrl_misses_s2 0, stream_gb_per_s 8.78 GB/s |
| `1793604795633560445-80bc01fb` | 2026-11-02 | 3-1 | `e271e3b62bb8` | result-mismatch | passed | run_total 12 s, scan_ticks 1.33194e+07, signature_ticks 2.33961e+07, address_failed 0, mismatch_count 0 |
| `1793632829779717086-f7d0d1cf` | 2026-11-02 | 3-1 | `44252e038bb7` | returned | passed | run_total 51.578 s, load_time 30.659 s, load_rate 17.51 MB/s, read_window_40mib 12.79 GB/s, read_region_1gib 12.66 GB/s, round_trip_same_space 4.4 us, round_trip_ttbr0_change 4.36 us |
| `1793633314510847134-f446c660` | 2026-11-02 | 3-1 | `20c1435da4b2` | returned | passed | run_total 91.581 s, load_time 24.386 s, load_rate 22.02 MB/s, load_read_phase 23.253 s, load_copy_phase 0.154 s, load_digest_phase 0.979 s, read_window_40mib 12.79 GB/s, read_region_1gib 12.66 GB/s, round_trip_same_space 4.42 us, round_trip_ttbr0_change 4.37 us |
| `1793637177478128324-7b885910` | 2026-11-02 | 3-1 | `676526231d56` | returned | passed | run_total 44.26 s, region_base 0 x80000000, read_window_40mib 12.78 GB/s, read_region_6gib 12.66 GB/s, write_window_40mib 12.51 GB/s, write_region_6gib 12.16 GB/s, copy_window_40mib 5.84 GB/s, copy_region_3gib_to_3gib 5.84 GB/s, integrity_words 8.05306e+08, integrity_mismatches 0, integrity_write_time 2.414 s, integrity_read_time 2.682 s |
| `1793638861895715015-a7176fec` | 2026-11-02 | 3-1 | `1e45c08facb9` | result-mismatch | passed | run_total 63.521 s, fault_status 0 x06, fault_address 0 x7fffffff |
| `1793638933466934204-4dc4152d` | 2026-11-02 | 3-1 | `5f7f9f84fd74` | result-mismatch | passed | run_total 50.985 s, fault_status 0 x0d, fault_address 0 x200000000 |
| `1793638990638144080-9a9aad2d` | 2026-11-02 | 3-1 | `42a609c0698d` | result-mismatch | passed | run_total 18.73 s, fault_status 0 x0d, fault_address 0 x80000000 |
| `1794491111774670751-4e0e6e46` | 2026-11-12 | 3-3 | `a8e2fce081bd` | returned | passed | run_total 22.835 s |
| `1797974350935192502-37147f9f` | 2026-12-22 | 3-3 | `fb89b08299f8` | returned | passed | run_total 20.688 s, copied 5121 bytes, suffix_unchanged 3071 bytes, job_irqs 2, idle_wakes 0, idle_window 1e+06 us, deadline_expiries 0 |
| `1797985590417037461-747d324b` | 2026-12-23 | 3-3 | `2c28eefd9e9f` | returned | passed | run_total 20.436 s, copied 5121 bytes, suffix 3071 bytes, idle 1e+06 µs, idle_wakes 0, job_irqs 2, deadline_expiries 0 |
| `1797991683794349139-64b8d53c` | 2026-12-23 | 3-3 | `bfdc61e7ca6e` | returned | passed | run_total 20.894 s, copied 5121 bytes, prefix 157 bytes, suffix 2914 bytes, idle 1e+06 µs, idle_wakes 0, job_irqs 2, deadline_expiries 0 |
<!-- evidence-table:end -->
