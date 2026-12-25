# Design: cacheable EL1 translation-table walks and one table builder

**Status.** Implemented and default-enabled for both cached single-core and
eight-core OS images. Board-qualified on Cortex-A55 core 0 (forced-walk loop)
and Cortex-A76 core 6 (68.458% cycle reduction at top clocks, cluster checksum
controls and 512-frame recognition parity in
[evidence/cpu-table-walks.jsonl](../evidence/cpu-table-walks.jsonl)). The
mutable-ledger USB profile is host-tested with its empty-port board run open
([ledger-nc.md](ledger-nc.md)). Core-0 workload A/B runs, the Non-secure
dirty-line experiment and level-1 1 GiB block reads/writes remain open.

This design assumes familiarity with AArch64 stage-1 page tables, Secure versus
Non-secure physical address spaces and data-cache maintenance by virtual
address (`DC CIVAC`).

## Translation-control consumers

When `TCR_EL1` sets `IRGN0 = ORGN0 = 0b01` (write-back, read/write-allocate
cacheable), hardware translation-table walks that miss the TLB can hit a core's
data cache or the DynamIQ Shared Unit (DSU) L3 cache instead of DRAM. Because a
cacheable walker can also hit a stale cache line covering a table page, every
cached boot runs a pre-write EL3 flush, a per-core Non-secure EL1 flush and a
64-bit table checksum before enabling the MMU.

[include/a733_cpu_coherence.h](../../include/a733_cpu_coherence.h) is the sole
definition of both EL1 values, `A733_CPU_COHERENCE_TCR_CACHED_WALK`
(`0x200803519`) and `A733_CPU_COHERENCE_TCR_UNCACHED_WALK` (`0x200803019`).
`A733_CPU_COHERENCE_TCR` selects the cached value when either
`SUNSTONE_CACHED_SINGLE_CORE` or `SUNSTONE_A733_CACHEABLE_TABLE_WALKS` (default
`1`) is enabled. Every linked image exports its effective value as symbol
`a733_cpu_coherence_tcr`, read in Python via `tools/a733_tcr.py` (`for_image()`,
`CACHED_WALK`, `UNCACHED_WALK`, `SINGLE_CORE`, `EIGHT_CORE`).
`checks/cpu-table-walks.py` scans tracked source and rejects `TCR_EL1` literals
or `mov`/`movk` triples outside that header.

| Consumers | Selection |
| --- | --- |
| `platform/a733/platform.c` | Cached walks for single-core platform |
| `platform/a733/cpu_continue.c`, `checks/a733-cpu-continue.py` | Explicit uncached value for Normal non-cacheable continuation |
| `apps/board-bundles-cpu/main.c` | Both values for core-0 forced-walk A/B |
| `checks/memtest-map-admission.py`, `checks/region-el0.c` | Explicit cached value for mapping fixtures |
| `arch/aarch64/umem_cpu.c` | Descriptor-store cleaning when uncached walks are selected |

## Ownership and data flow

Base cached profiles reserve five 4 KiB table pages at `0x421f0000` (EL3 L1,
L2, L3 and EL1 L1, L2). OS images add one EL1 L3 alias page and two EL1 L2
pages for the application image area, plus the 64-byte checksum line
`a733_cached_el1_table_sum` at the end of `.bss.a733_cached_tables`.

1. **Pre-write EL3 flush (core 0, MMU and caches off).** At the start of
   `a733_cached_memory_prepare()` (`platform/a733-smp-cached/memory.c`), core 0
   runs `a733_cpu_coherence_flush()` (`DC CIVAC`, 10 ms bound) over the EL1
   stack backing (on OS images) and the whole table section (all pages plus the
   checksum line). With the MMU off, EL3 addresses the Secure space, clearing
   any Secure dirty line before descriptors are written.
2. **Single table build.** `a733_cpu_coherence_tables()` and
   `a733_cached_memory_prepare()` write every boot descriptor with Device
   stores, including `SH = 0b10` on level-1 entry 0 (MMIO) in both regimes. As
   its final step, core 0 writes the 64-bit additive sum of all EL1 table pages
   into `a733_cached_el1_table_sum[0]`. Only whole table pages get the EL3
   Normal non-cacheable mapping, while the checksum line keeps the Device
   mapping. `continue.c` issues no `DC CVAC` over the table section
   ([cpu-leftovers.md](cpu-leftovers.md)).
3. **Per-core Non-secure EL1 check (MMU and caches off).** Before writing
   translation registers, `a733_cpu_coherence_enable_el1()` (or
   `a733_cpu_coherence_check_el1()` in patched single-core `platform_init()`)
   runs `DC CIVAC` over the EL1 table pages in the Non-secure space, executes
   `DSB SY`, reads every page back with Device `LDP` loads and verifies the
   sum against `a733_cached_el1_table_sum[0]`. A mismatch or malformed root
   entry 1 refuses with `SCTLR_EL1.M` still clear. `platform/a733/platform.c`
   also flushes its own `level1` and `level2` pages before the first write and
   after the last write.
4. **Runtime access.** Non-OS tables stay immutable. OS images modify EL1
   descriptors only through the EL1-only write-back alias at `0x79e00000`
   ([ledger-nc.md](ledger-nc.md), [memory-protection.md](../memory-protection.md))
   under the ledger lock after all cores finish boot. EL3 never writes tables
   at runtime.

### Application tables and mutable mappings

Application admission (`apps/os/large.c`, `kernel/appmem/app_region.c`) builds
inactive address spaces in write-back memory, allocates a never-reused Address
Space Identifier (ASID) and completes `DSB ISH` (cached walks) or `DC CIVAC`
plus `DSB SY` (uncached walks) before publishing `os_space_active`. Live
cache-policy conversion (`kernel/umem/umem_policy.c`, verified by
`checks/umem-policy.py`) completes descriptor stores with `DSB ISH`, broadcasts
`TLBI VAAE1IS` and completes `DSB ISH` and `ISB`, publishing split child pages
before breaking parent blocks.

| Table writer | Publication contract |
| --- | --- |
| `platform/a733-smp-cached/memory.c`, `platform/a733/cpu_coherence.c` | Cold EL3 Device stores followed by `DSB SY` in `continue.c` |
| `platform/a733/platform.c`, `include/a733_memory_boot.h` | Cold EL1 stores with pre- and post-write `DC CIVAC` and `DSB SY` |
| `platform/a733/cpu_continue.c` | Standalone Normal non-cacheable profile, cold stores plus `DSB SY` |
| `apps/sd-backup-probe/region.c` | Inactive cacheable tables with `DSB ISH` and local `TLBI` |
| `boot/a733/stage2/loader.c` | Payload stores only, no CPU translation-table writes |

The EL3 walk stays non-cacheable (`A733_CPU_COHERENCE_TCR_EL3 = 0x80823019`).
For a flush with the MMU off to clear a stale line in another core's cache,
`DC CIVAC` must broadcast across the Outer Shareable domain (Arm ARM rule for
Device accesses, unpinned).

## EL1 stage-1 blocks above the boot image

When `a733_dram_decode_check()` returns `1` inside `memory.c`, the builder maps
upper DRAM at EL1 with `A733_EL1_DRAM_BLOCK` (2 MiB blocks across
`0x48000000`–`0x79000000` and 1 GiB blocks from `0x80000000` to
`A733_DRAM_APP_END`). Because mapped write-back blocks attract speculative
reads, the check runs at EL3 on every boot. The default weak symbol returns `0`.
OS images link `drivers/dram/a733_dram_decode_probe.c`
([memory-map-12g.md](memory-map-12g.md)), which writes two reserved token locations and
reads candidate aliases. It cannot prove the application can write every
block or that the firewall permits each access. The location of boot0's 120 MiB
secure region is not recorded in this repository.

## Qualified figures

Host counts come from `checks/cpu-table-walks.py` (run with
`--image BUILD/sunstone-a733-os.elf --output OUT`) and
`checks/a733-cpu-coherence.py`. Board walk figures come from
[evidence/cpu-table-walks.jsonl](../evidence/cpu-table-walks.jsonl). On the
current OS image (five EL1 table pages plus EL1 stack flush),
`checks/cpu-table-walks.py` counts 5,423 `enable_el1` instructions, 4,609 EL3
`DC CIVAC` lines (513 table lines plus 4,096 stack lines), 320 EL1 `DC CIVAC`
lines per core, 1,280 `LDP` loads per core, 0 table `DC CVAC` lines in
`continue.c` and 32,832 table-section bytes.

| Figure | Budget | Result | Evidence |
| --- | --- | --- | --- |
| Cold descriptor writes outside builder | 0 | 0 | `cpu-table-walks-host-budgets` |
| Base-profile `enable_el1` instructions | at most 2,500 | 2,233 | same |
| Base-profile table maintenance per boot (8-core, 1-core) | 1,344 and 448 | 1,345 and 449 (includes checksum line) | same |
| Base-profile table readback per core | 512 `LDP` | 512 `LDP` | same |
| Core-0 forced-walk loop (A55, 494 MHz), cycles/iter uncached vs cached | cached no slower | 693.1 vs 436.1 (spread under 0.2%) | `cpu-table-walks-board-core0-loop` |
| Core-6 forced-walk loop (A76, 2,002 MHz), uncached cycles/iter | control | 1,206.625 median (1.5605% spread) | `1794465341494995923-e29c2535` |
| Core-6 forced-walk loop (A76, 2,002 MHz), cached cycles/iter | lower beyond spread | 380.5918 median (0.1422% spread, 68.458% fewer cycles) | `1794466032800309049-ed5f20e8` |
| Core-6 measured `DTLB_WALK` per 1,024-iter block | observation | 1,023–1,024 uncached vs 1,816 cached | both core-6 records |
| Cached checksum control (A55 core 2 and A76 core 6, 1 MiB) | matching Adler-32 | `4092261806` and 3,966,372 retired instructions on each core | `1794468296830890805-eb36b7b1`, `1794468438892869334-94049e0b` |
| Cached 512-frame recognition at top points | parity within 5% of 422.783 ms | 422.803 ms compute, 93.714 ms load, 1,035,361,229 main-core retired instructions | `1794468700863089730-cc6e7da7` |

Both core-6 walk runs recorded 1,024 instruction walks per block, matching load
digests and normal ROM return. The higher cached `DTLB_WALK` count on A76
may reflect speculative and prefetch walks completing faster on cache hits
(Cortex-A76 TRM A5.1.1, A6.5, B2.32, C2.1). The retired `apps/table-walks/`
diagnostic and `SUNSTONE_A733_TABLE_WALKS` build option used to collect those
core-6 records were removed on 2026-12-13 after admitting cached walks as the
default.

## Retired instructions in returning application records

Building with `SUNSTONE_PMU_RESULT=ON`, `SUNSTONE_IRQ_COUNT=ON` and
`SUNSTONE_PMU_ACCOUNT=ON` assigns PMU counters 3, 4 and 5 to `DTLB_WALK`,
`INST_RETIRED` and `CHAIN` (64-bit retired-instruction count), read at EL0 with
a bounded carry loop. `runtime/pmu_result.c` prepends a 48-byte PMU prefix
(core, cycles, retired instructions, 32-bit `DTLB_WALK` delta, counter ticks)
within `os_application_result_capacity`, wrapped by `tools/pmu-result.py` and
checked by `checks/pmu-result.py`. `hello-compute` selects A55 core 2 or A76
core 6 via `SUNSTONE_HELLO_CLUSTER=a55|a76`.

## Sources and unproven items

- **Trusted Firmware-A `0892ad4d`** (`xlat_tables_arch.c` `setup_mmu_cfg()`,
  `xlat_tables_core.c`) sets WBWA Inner Shareable walks for cacheable tables
  and treats Device memory as Outer Shareable regardless of `SH`. Archive hash
  is in [cpu-coherence.md](../cpu-coherence.md).
- **Cortex-A55 TRM `100442_0200_00`** (sections A5.5.1, A5.2.2, A6.2.4, C2.4)
  specifies cacheable walks require write-back `IRGN`/`ORGN` and enabled cache.
- **Cortex-A76 TRM `100798_0401_00_en` r4p1** (sections A5.5.1, A5.1.1, A6.5,
  B2.32, C2.1, pinned in [cpu-table-walks-sources.json](../cpu-table-walks-sources.json))
  confirms write-back table-walk cache lookup, speculative prefetching and
  approximate PMU event counts.
- **Unproven.** Arm ARM rules for MMU-off Secure/Non-secure spaces and
  cross-core broadcast of MMU-off cache maintenance remain unpinned, and the
  presence of an A733 system cache beyond the DSU is unknown.
- **Omitted.** Cacheable EL3 walks, single-core table flushing on core 0 only,
  contiguous-bit hints on `dma32` blocks (revisit if `DTLB_WALK` exceeds 1% of
  `CPU_CYCLES`) and migrating single-core `platform_init()` onto `enable_el1`.

## Open work

1. **Non-secure dirty-line experiment** (`cpu-table-walks-dirty-line-experiment`,
   [cold-entry.md](../cold-entry.md)). A failure would move the Non-secure
   flush before the first write.
2. **Core-0 workload A/B** (`cpu-table-walks-core0-workload-ab`) during a GPU
   frame, NPU inference and speech recognition, also deciding the contiguous
   hint.
3. **Upper DRAM block access** (`cpu-table-walks-stage2-block-access`), performing
   one read and one write per 1 GiB block above `0x80000000` with decode check
   passing.
4. Decide whether interleaved single-image A/B blocks replace two-commit images
   ([board-bundles-next.md](board-bundles-next.md)).
