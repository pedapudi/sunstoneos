# Design — 12 GiB EL1 memory map and two-word DRAM decode probe

**Status** — Implemented, QEMU-verified (`checks/device-memory-capacity.py`, `checks/dram-decode-probe.py`) and booted in integrated OS images on both boards with full-map March C- passing over 12,224 MiB ([memory status](../status/memory-dma.md)). Replacing the address probe with a register-only controller check remains open pending `boot0` register traces ([DRAM bus priority](dram-bus-priority.md)).

This design extends `platform/a733-smp-cached/memory.c` from the lower 126 MiB boot map to 12,174 MiB of DRAM at Exception Level 1 (EL1) when a per-boot decode check passes. See [memory-protection.md](../memory-protection.md) for the complete EL1 permission table and optional `A733_GPU_OUTPUT_EL0_READ_ONLY` view, and [device-memory-capacity.md](../device-memory-capacity.md) for local pool boot preparation and the 2 MiB translation stride.

## Upper EL1 map and decode gate

On core 0 at Exception Level 3 (EL3) with the MMU off, `a733_cached_memory_prepare()` calls `a733_dram_decode_check(dram_map, 2, dram_probe_scratch, 1)` after `a733_cpu_coherence_tables()` and before the table checksum. `dram_map` lists `0x4800_0000`–`0x7900_0000` (392 × 2 MiB blocks) and `0x8000_0000`–`0x3_3fe0_0000` (mapped by 1 GiB blocks in level-1 entries 2–12, reaching `A733_DRAM_MAP_END = 0x3_4000_0000`).

| Table entries | Physical range | Content |
| --- | --- | --- |
| EL1 level-2 64–455 | `0x4800_0000`–`0x7900_0000` | `A733_EL1_DRAM_BLOCK(pa)` (write-back, inner-shareable, EL1 RW, non-global `nG`, execute-never) |
| EL1 level-2 456–511 | `0x7900_0000`–`0x8000_0000` | Invalid (except the OS mutable table and EL1 stack alias at `0x79e0_0000`) |
| EL1 level-1 2–12 | `0x8000_0000`–`0x3_4000_0000` | `A733_EL1_DRAM_BLOCK(pa)` (application image slots split into 2 MiB blocks) |
| EL3 level-1 2–12 | Same | Invalid (EL3 accesses only lower boot memory) |

If `a733_dram_decode_check()` returns `0`, `memory.c` leaves upper entries invalid. Diagnostic images using the weak default still boot in the lower 126 MiB, while OS images with a linked application area at `0x8000_0000` fail preparation. Mapping upper DRAM alone grants no ownership, and consumers still verify remote-writer exclusion before device use.

<a id="the-last-2-mib-block-belongs-to-the-decode-probe"></a>

## Two-word address probe and reserved top 2 MiB block

Because no pinned source documents the A733 DRAM controller (`DRAMC`) or firewall (`SMC0`/`SMC1`) registers, the OS image links `drivers/dram/a733_dram_decode_probe.c` ([include/a733_dram.h](../../include/a733_dram.h)). Its basis is the board memory qualification over `0x4400_0000`–`0x3_4000_0000` (`1793600664425885881-a871e54d` and full March C- runs on both boards).

On every boot, `a733_dram_decode_probe()` runs at EL3 with the MMU off (uncached Device-nGnRnE accesses) and writes only two 64-bit words outside all application ranges.

1. Write `token(scratch_pa)` to `dram_probe_scratch[0]` (one word in EL3 BSS) and verify it reads back after `DSB SY`.
2. Write `~token(top)` to `0x3_3fff_fff8`, the last word of the reserved top 2 MiB block (`A733_DRAM_TOP_BLOCK`, `0x3_3fe0_0000`–`0x3_4000_0000`), issue `DSB SY` and verify both tokens remain intact.
3. Read (without writing) every power-of-two offset partner (`offset ^ bit` for bits 21..33), every gigabyte multiple (`offset + k * 1 GiB`) and the first and last word of each listed range, failing if any read matches `token(scratch_pa)`.

Because the probe never writes inside the listed ranges, pre-loaded bench volumes and application segments remain untouched. `apps/os/large.c` trims `A733_DRAM_TOP_BLOCK` from the usable ledger ranges so application ranges end at `A733_DRAM_APP_END` (`0x3_3fe0_0000`), and `apps/os/admission.c` keeps bench volumes below 4 GiB. `checks/dram-decode-probe.py` tests the probe against seven simulated decode faults and two source mutants.

## EL0 translation helper and synchronization

`aarch64_device_translate_el0()` in `arch/aarch64/device_memory.c` runs at EL1 with the MMU enabled, saves and restores the interrupt mask bits (`DAIF`) and Physical Address Register (`PAR_EL1`), issues `AT S1E0R` or `AT S1E0W` followed by one `ISB` (zero `DSB`), and takes 48 instructions.

Table pages are flushed before writing by `a733_cpu_coherence_flush()`. All writes complete on core 0 before secondary-core release, and every core validates the table checksum before enabling EL1 translation.

## QEMU measurements and sources

QEMU traces and golden table comparisons (`memory-map-12g-qemu` in [memory-map-12g.jsonl](../evidence/memory-map-12g.jsonl)) establish these host figures.

| Metric | Figure |
| --- | --- |
| DRAM mapped at EL1 | 12,174 MiB (check passing) vs 126 MiB (check failing) |
| Translation-table memory | 20,544 bytes (base cached builder) |
| Descriptor stores added at boot | 403 (+2 with `A733_GPU_OUTPUT_EL0_READ_ONLY`) |
| `AT` and `TLBI` added at boot | 0 and 0 (321 `DC` operations unchanged) |
| Instructions in `a733_cached_memory_prepare()` (excluding decode check) | 16,882 |
| `aarch64_device_translate_el0()` | 48 instructions, 1 `AT`, 1 `ISB`, 0 `DSB` |

Sources are `SUNXI_DRAM_BASE = 0x4000_0000` (pinned Arm Trusted Firmware-A `sunxi_mmap.h`), `sun60iw2p1.dtsi` (vendor BL31 reservation `0x4800_0000`–`0x4900_0000`, unused because SunstoneOS omits vendor BL31) and Arm ARM DDI 0487 for stage-1 descriptor and `AT` encodings.

## Open work

1. Trace `boot0`'s `DRAMC` and `SMC0`/`SMC1` writes and verify EL3 reads on both boards so `drivers/dram/a733_dram_decode.c` can replace the address probe.
2. Measure `CPU_CYCLES` around `a733_cached_memory_prepare()` on core 0 (`memory-map-12g-board`) and check whether `0x7900_0000`–`0x8000_0000` holds any `boot0` secure region.
