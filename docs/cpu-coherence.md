# Cached CPU startup has separate reset and translation components

The [CPU coherence component](../platform/a733/cpu_coherence.c) and its
[assembly primitives](../platform/a733/cpu_coherence.S)
([include/a733_cpu_coherence.h](../include/a733_cpu_coherence.h)) implement CPU
and DynamIQ Shared Unit (DSU) revision admission, errata workarounds, base
EL3 and EL1 translation tables and cold cache-entry helpers for the Allwinner
A733. Every cached SunstoneOS image executes this path at boot
([cached startup](a733-smp-cached.md), [CPU status](status/cpu.md)).

The A733 pairs six Cortex-A55 cores (`0..5`, physically identified as r2p0,
`MIDR_EL1 = 0x412fd050`) and two Cortex-A76 cores (`6..7`, physically r4p1,
`0x414fd0b1`) inside one DSU with a shared L3 cache and snoop filter ([pinned manual](https://gitlab.com/tina5.0_aiot/product/docs/-/blob/d0dc4d615be00b76e3a0818d0818eff8f69ffa15/A733/Hardware%E7%A1%AC%E4%BB%B6%E7%B1%BB%E6%96%87%E6%A1%A3/%E8%8A%AF%E7%89%87%E6%89%8B%E5%86%8C/A733_User%20Manual_V1.00.pdf),
printed pages 240–241,
[hardware facts](hardware/a733-facts.md#cpu-identity-every-core-read-at-el1)).

## Reset controls follow a bounded revision policy

`a733_cpu_coherence_plan()` accepts four Cortex-A55 revisions (`r0p0`, `r0p1`,
`r1p0`, `r2p0`), seven Cortex-A76 revisions (`r0p0`, `r1p0`, `r2p0`, `r3p0`,
`r3p1`, `r4p0`, `r4p1`) and ten DSU revisions (`r0p0`, `r0p1`, `r1p0`, `r1p1`,
`r2p0`, `r2p1`, `r3p0`, `r3p1`, `r4p0`, `r4p1`). Admission also checks
implementer, architecture, core part, `MPIDR_EL1` Aff1, 4 KiB translation
granule support and at least 40-bit physical addressing (`ID_AA64MMFR0_EL1`
PARange in `2..5`). Unknown revisions or 36-bit physical addressing refuse
before any control register write.

| CPU and condition | Reset actions |
| --- | --- |
| A55 through r0p1 | Set `CPUACTLR_EL1` bits 31 and 49 (errata 768277/798797, 846532/903758) |
| A55 r0p0 without private L2 | Set `CPUECTLR_EL1` bits 26:25 and `CPUACTLR_EL1` bit 24 (erratum 778703) |
| A55 through r1p0 | Install instruction-patch slots 0 and 1 (erratum 1221012) |
| A76 through r1p0 | Set `CPUACTLR_EL1` bit 6 to disable static prediction (erratum 1073348) |
| A76 through r2p0 | Set `CPUACTLR2_EL1` bits 59, 15, 11 and `CPUECTLR_EL1` bits 25:24 (1130799, 1165347, 1207823, 1220197) |
| A76 through r3p0 | Set `CPUACTLR3_EL1` bit 10 and `CPUECTLR_EL1` bit 51 (1257314, 1262888) |
| A76 through r4p0 | Set `CPUACTLR_EL1` bit 13 and `CPUACTLR2_EL1` bit 2 (1262606, 1275112, 1791580, 1868343) |
| Every admitted A76 | Set `CPUACTLR2_EL1` bits 0 and 22 (2356586, 3888013), install patch slots 3–5 (1946160) and clear bit 16 so store-to-load forwarding stays enabled |
| DSU r0p0 | Set `CLUSTERACTLR_EL1` bit 15 (erratum 798953) |
| DSU before r2p0 with ACP | Set `CLUSTERACTLR_EL1` bits 16:15 (erratum 936184) |

Control writes preserve unrelated bits and verify readback. Patch slots belong
to the boot owner for the boot lifetime and follow the published write order
without inventing a readback contract. Core 0 alone writes shared DSU controls
while secondaries stay parked, and each secondary verifies that its DSU
identity and required mask match core 0.

## Ownership precedes every hardware write

Exclude DMA and other writers before cache maintenance. Previous owners
must clean conflicting aliases first. Own every 64-byte line the operation
touches, including partially covered lines at either end.

`a733_cpu_coherence_init()` requires zeroed controller storage, a nonzero
exclusive boot token and an absolute microsecond deadline. All participating
cores must sit at EL3 with little-endian access, EL3 and EL1 MMU and caches
disabled and DAIF masked. Each call to `a733_cpu_coherence_poll()` executes at
most one register access with pre- and post-access checks against the 24 MHz
counter. Any error, readback mismatch, regressing clock or expired deadline
enters `A733_COH_RETAINED` without rollback, and later polls do nothing.
`A733_COH_PREPARED` proves reset controls completed on this core only.

## EL3 and Non-secure EL1 use matching memory attributes

`a733_cpu_coherence_tables()` builds a canonical 4 KiB level-1 and 4 KiB
level-2 identity map inside the monitor reservation (`0x42000000`–`0x42200000`)
for either EL3 or EL1. `platform/a733-smp-cached/memory.c` extends these base
tables with OS read-only data blocks, guarded EL1 stacks, table aliases and
optional upper-DRAM mappings ([memory protection](memory-protection.md)).

| Physical interval (upper endpoint excluded) | Memory type | Access |
| --- | --- | --- |
| `0x00000000`–`0x40000000` | Device-nGnRnE, Outer Shareable field (`SH = 0b10`) | Privileged read/write, execute-never |
| `0x40000000`–`0x48000000` | Normal WBWA, Inner Shareable | Read/write, execute-never (exceptions below) |
| `0x41000000`–`0x41200000` | Normal WBWA, Inner Shareable | Read-only executable code |
| `0x42000000`–`0x42200000` | Normal non-cacheable, Inner Shareable | Privileged read/write, execute-never |

EL3 RAM descriptors set the Non-secure bit so EL3 cache tags match Non-secure
EL1, while EL3 Device mappings remain Secure for distributor and platform
registers. Both regimes use `MAIR = 0x44ff00` and 39-bit virtual addresses,
40-bit physical addresses, Inner Shareable walks and 4 KiB granules.

- `A733_CPU_COHERENCE_TCR_EL3` (`0x80823019`) selects non-cacheable EL3 walks.
- `A733_CPU_COHERENCE_TCR_CACHED_WALK` (`0x200803519`, `IRGN0 = ORGN0 = 0b01`)
  selects WBWA cacheable EL1 walks. This is the default `A733_CPU_COHERENCE_TCR`
  for both cached single-core builds and eight-core OS builds
  (`SUNSTONE_A733_CACHEABLE_TABLE_WALKS = 1`).
- `A733_CPU_COHERENCE_TCR_UNCACHED_WALK` (`0x200803019`) selects non-cacheable
  EL1 walks for explicit overrides and the non-cacheable continuation profile.

[include/a733_cpu_coherence.h](../include/a733_cpu_coherence.h) is the single
definition of both EL1 values, exported as symbol `a733_cpu_coherence_tcr` and
read in Python through `tools/a733_tcr.py`. Full table-walk lifecycle, board
A/B results and consumer rules live in
[designs/cpu-table-walks.md](designs/cpu-table-walks.md) and
[designs/cpu-leftovers.md](designs/cpu-leftovers.md).

## Assembly cache and MMU primitives

All stackless helpers in `platform/a733/cpu_coherence.S` require masked DAIF
and 64-byte data lines (`CTR_EL0.DminLine == 4`), accept an absolute `CNTPCT`
tick deadline and return `1` on success or `-1` on refusal.

- `a733_cpu_coherence_publish(base, bytes, deadline_ticks)` runs at EL3 with
  MMU and caches off over owned DRAM in `[0x40000000, 0x340000000)` (12 GiB).
  It rounds down to 64-byte lines, executes `DC CVAC` per line with deadline
  checks and completes with `DSB SY`.
- `a733_cpu_coherence_flush(base, bytes, deadline_ticks)` runs at EL3 or EL1
  with MMU and caches off over `[0x40000000, 0x48000000)` (128 MiB). It runs
  `DC CIVAC` per line and `DSB SY`, checking the deadline before and after the
  loop. Because the MMU is off, EL3 addresses the Secure physical space and EL1
  addresses the Non-secure space.
- `a733_cpu_coherence_check_el1(ttbr, deadline_ticks)` runs at EL1 with MMU and
  caches off. It flushes the Non-secure aliases of the EL1 table pages, reads
  them back with Device loads and compares their 64-bit additive sum with
  `a733_cached_el1_table_sum` (stored last by core 0 during preparation). Any
  mismatch or malformed root entry 1 refuses before any translation register
  write.
- `a733_cpu_coherence_enable_el1(ttbr, deadline_ticks)` runs the table check
  above, invalidates the local instruction cache (`IC IALLU`), installs `MAIR`,
  `TCR`, `TTBR0` and zero `TTBR1`, executes duplicated local `TLBI VMALLE1`
  (Cortex-A76 erratum 1286807), enables `SCTLR_EL1` M, C and I and verifies
  readback. Both EL1 primitives sit in `.text.a733_cpu_coherence_el1` so
  images linking `cpu_coherence.S` for publication alone drop them under
  `--gc-sections`.
- `a733_cpu_coherence_enable_el3(ttbr, deadline_ticks)` performs the matching
  cold EL3 transition with duplicated `TLBI ALLE3`.

A deadline cannot interrupt a hung cache instruction or bus transaction, so
hardware watchdog recovery remains mandatory.

## EL1 table walks read descriptors through the data caches

The CPU reads translation tables to map virtual addresses to physical
addresses. A stale cache line can therefore redirect a later access even
if the descriptor in DRAM is correct. The [table builder](designs/cpu-table-walks.md)
documents which core publishes the tables and how later changes reach all
cores. Secure and Non-secure mappings can have separate cache lines for
the same physical address. See the [publication rules](a733-multicore-reference-audit.md#publication-must-cover-the-executable-physical-address-space).

### Board measurement before the profile is adopted

The [measurements](designs/cpu-table-walks.md#qualified-figures) compare
cacheable and noncacheable walks. A forced walk loop isolates the cost of
reading descriptors. Application timings also include other memory traffic.

## Exception and power hooks remain integration requirements

`a733_cpu_coherence_plan()` returns obligation flags (`requirements`) that
callers must satisfy separately.

- `A733_CPU_COHERENCE_AT` (A55 1530923, A76 1165522) requires EL3 exception
  entry to save and block lower-level table walks and restore `TCR_EL1` last
  ([cached startup](a733-smp-cached.md#exception-paths-preserve-the-cache-transition)).
- `A733_CPU_COHERENCE_POWER_DSB` (A76 2743102) requires a completion `DSB` in
  the CPU power-down path.
- `A733_CPU_COHERENCE_TLBI` requires duplicated invalidations and applicable
  CVE-2025-10263 handling for any future live shared TLB invalidations.
- Speculative-execution mitigations are omitted under the single
  trusted-application model ([security status](status/security.md)).

## Reference sources and host verification

Reset actions and table helpers derive from Trusted Firmware-A revision
`0892ad4db8f8f4c95775cc7d0505b6c12dda1f9e` (cached archive SHA-256
`c60838d0f422a919b4cfce0357234b91e6dbefcfc532946d32983ed381123f62`).

| Source | Implementation basis |
| --- | --- |
| [cortex_a55.S](https://github.com/ARM-software/arm-trusted-firmware/blob/0892ad4db8f8f4c95775cc7d0505b6c12dda1f9e/lib/cpus/aarch64/cortex_a55.S) | Cortex-A55 revision checks and reset actions |
| [cortex_a76.S](https://github.com/ARM-software/arm-trusted-firmware/blob/0892ad4db8f8f4c95775cc7d0505b6c12dda1f9e/lib/cpus/aarch64/cortex_a76.S) | Cortex-A76 revision checks, patch slots and obligations |
| [dsu_macros.S](https://github.com/ARM-software/arm-trusted-firmware/blob/0892ad4db8f8f4c95775cc7d0505b6c12dda1f9e/include/lib/cpus/aarch64/dsu_macros.S) | DSU revision and accelerator-port conditions |
| [xlat_tables_core.c](https://github.com/ARM-software/arm-trusted-firmware/blob/0892ad4db8f8f4c95775cc7d0505b6c12dda1f9e/lib/xlat_tables_v2/xlat_tables_core.c) | EL3 access bits, physical security state and memory attributes |
| [xlat_tables_arch.c](https://github.com/ARM-software/arm-trusted-firmware/blob/0892ad4db8f8f4c95775cc7d0505b6c12dda1f9e/lib/xlat_tables_v2/aarch64/xlat_tables_arch.c) | Execute-never fields, TCR and completion ordering |
| [el3_common_macros.S](https://github.com/ARM-software/arm-trusted-firmware/blob/0892ad4db8f8f4c95775cc7d0505b6c12dda1f9e/include/arch/aarch64/el3_common_macros.S) | Speculative-translation entry and restore ordering |

Run the sanitizer, TF-A reset-body comparison and 41-case Unicorn primitive
suite on the host.

```sh
~/.cache/sunstoneos/venv/bin/python checks/a733-cpu-coherence.py \
  --evidence ~/.cache/sunstoneos/evidence/cpu-coherence-check
```

For linked-image table-walk, checksum and publication checks, run
`checks/cpu-table-walks.py --output OUT --image BUILD/sunstone-a733-os.elf`
([designs/cpu-table-walks.md](designs/cpu-table-walks.md)). Both host checks
model system registers and cache maintenance without simulating physical cache
tags or interconnect ordering.
