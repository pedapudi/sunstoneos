# Frozen GPU startup and code publication

This historical audit records the cache-publication analysis for the frozen
single-core GPU bring-up image `gpu-single-core-supervised-v2` (ELF SHA-256
`5bd80e10e2bf7f13dfeede7cbe1bb7a915937d3842c2195c5fe09cdbf8d19938`), whose
archived sources and generated platform live under
`~/.cache/sunstoneos/evidence/gpu-single-core-20261018/`.

That frozen image does not suffer from the Secure-only `DC CVAC` (Data Cache
Clean by Virtual Address to Point of Coherency) gap observed in the separate
multicore CPU helper. Its startup code is sound under the cold, exclusively
owned upload contract where no dirty cache lines remain from a prior execution,
and it does not attempt to sanitize an arbitrary warm cache state.

## Exact path

When the A733 boot ROM receives an image over USB FEL (the Allwinner USB
recovery protocol) using cache-disabled Programmed I/O (PIO), the CPU jumps
into a small 32-bit Arm (`A32`) launcher in on-chip SRAM before switching to
64-bit Arm (`A64`) at Exception Level 3 (`EL3`) and then dropping to Non-Secure
`EL1`. Each stage has a distinct cache-visibility boundary.

| Boundary | Frozen implementation and implication |
| --- | --- |
| Upload | `snapshot/sources/tools/check-a733-smp.py:235` uploads and reads back sealed bytes. Matching readback verifies DRAM contents as seen by cache-disabled ROM I/O without proving cache cleanliness. |
| First SRAM execution | `provider-valid-fixture/bundle/launch.S` checks A32 Supervisor (`SVC`) mode on the primary core with the Memory Management Unit (MMU), instruction cache (I-cache), and data cache (D-cache) disabled and little-endian byte order selected before programming the Reset Vector Base Address Register (`RVBAR`). It runs before the A64 image's cache maintenance. |
| First A64 execution | `snapshot/sources/apps/storage-read-single-core/start.S` checks `EL3` primary-core entry with MMU, I-cache, and D-cache disabled, sets up stack and exception vectors, calls `invalidate_data_cache`, and executes `IC IALLU; DSB SY; ISB` to invalidate the instruction cache. Those instructions must already be visible in RAM before the core fetches them. |
| Data-cache sweep | `snapshot/sources/arch/aarch64/cache.S` reads `CLIDR.LoC` (Level of Coherency), visits each data or unified cache level using `CCSIDR` geometry (including `CCIDX`), and executes `DC ISW` (Data Cache Invalidate by Set/Way) across every set and way. Because `EL3` runs in Secure state, set/way operations affect both Secure and Non-Secure cache lines. |
| Monitor admission | `snapshot/sources/apps/storage-read-single-core/monitor.c` copies and seals the session, rechecks that secondary CPUs are off, constructs the EL1 page-table graph and snapshots, and sets `SCR_EL3 = 0x505` for Non-Secure A64 EL1 while keeping EL3 caches disabled. |
| EL1 adoption | `snapshot/sources/arch/aarch64/start.S` clears BSS and calls the runtime. `native/build/gpu-single-core/platform.c:69` loads the prepared EL1 table root, `MAIR_EL1`, and `TCR_EL1`, invalidates EL1 Translation Lookaside Buffers (TLBs), and enables the MMU and caches (`M`, `C`, and `I` bits in `SCTLR_EL1`). No code upload or self-modification occurs between EL3 and EL1. |

Both the SRAM launcher at `0x52000` and the Secure A64 prefix at `0x41000000`
through the cache helper must already be visible in memory before the core
fetches them. Required pre-upload cleanup therefore covers the launcher,
request, report, and stack SRAM ranges as well as the image, contract, and
page-table DRAM ranges. Cache-disabled ROM PIO uploads and readbacks must run
after that cleanup with no intervening cached writer. Adding extra cache
maintenance later in EL1 cannot fix a stale first instruction fetch.

## Cache coverage and dirty data

Arm's TrustZone guide (version 1.0, sections 3.4–3.5) distinguishes Secure and
Non-Secure physical cache tags and specifies that Secure set/way operations
affect both tags, while saying nothing about an external system cache outside
the CPU cluster. The Cortex-A55 Technical Reference Manual
(`100442_0200_00_en`, sections A6.2.1–A6.2.4) warns that on Cortex-A55 `DC ISW`
performs a clean-and-invalidate even when caches are disabled. Any stale dirty
cache line left over from an earlier execution could therefore be written back
over a fresh FEL upload during the post-upload `DC ISW` sweep. Clearing `SCTLR`
cache bits and matching a FEL readback alone do not rule out stale dirty lines.

The A733 User Manual (V1.00, section 5.1.1 and figure 5-1) and Datasheet
(V0.93, section 3.1) describe private L1 and L2 caches plus a 1 MiB DynamIQ
Shared Unit (DSU) shared L3 cache. The Cortex-A55 TRM (B1.16 and B2.24)
documents `CLIDR.LoC` and `Ctype3` reporting that L3 cache, so the set/way loop
covers the DSU L3. Those manuals identify no separate CPU system cache outside
the DSU.

The pinned Linux v6.17 AArch64 boot contract
(`Documentation/arch/arm64/booting.rst`, "Caches, MMUs") requires publishing
images to the Point of Coherency (PoC) with no stale instruction entries and
notes that system caches can require by-virtual-address maintenance. That rule
sets a coverage requirement without implying that an undocumented A733 cache
exists.

## Second-board evidence and decision

The completed 20-register Power Management Integrated Circuit (PMIC) probe on
port `3-3` returned from USB device `003:093` to `003:101` and executed the
newly added EL1 read of register `0x15`. Its frozen `platform/a733/monitor.S`
executes a Secure whole-cache clean-and-invalidate (`DC CISW`) plus
`IC IALLU; DSB SY; ISB` before resetting to the boot ROM, and its entry runs
the same set/way and instruction-cache sequence before entering EL1. That run
provides positive evidence for reaching the cache-cleaning return path on that
board (`~/.cache/sunstoneos/evidence/gpu-supply-probe-20261018/`).

The coordinator could reuse that clean return as the immediately preceding
cache cleanup only when it verified continuous sole-primary, cache-disabled
ROM PIO ownership with no subsequent cached writers. Under that contract, the
GPU upload sits in DRAM, first fetch executes with caches disabled, and the
Secure sweep clears clean inherited lines before cached EL1 entry.

When that pre-upload contract cannot be guaranteed, the documented software
alternative is a pre-upload SRAM preparation routine that cleans and
invalidates the complete owned upload, page-table, and launcher SRAM ranges
through both Secure and Non-Secure physical aliases to PoC, invalidates the
instruction cache, and completes barriers before the FEL upload begins. That
routine must execute outside the DRAM prefix being overwritten and must use
the Non-Secure alias technique because MMU-off EL3 by-VA maintenance targets
only Secure addresses. That historical fallback was documented as an option
and never needed to be implemented for the frozen image.
