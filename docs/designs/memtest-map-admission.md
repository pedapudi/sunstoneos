# Admit the complete memory-test map before writing RAM

Status is **host-tested for map-admission fault injection**, while full 12,224 MiB March C- scans passed on both boards after FEL restore ([memory and DMA status](../status/memory-dma.md), `1797792994412880056-756723ab`, `1797793097229627417-209f018f`). Before writing outside the protected 64 MiB boot and recovery window ([memory qualification](memory-qualification.md)), admission validates every translation-table descriptor covering the 12,224 MiB tested range.

## Admission invariants

The memory test runs in a 39-bit virtual address space with 4 KiB translation granules, identity-mapped 1 GiB and 2 MiB blocks, and enabled MMU and caches. Admission verifies once per invocation that every tested block is privileged read/write, Normal Write-Back, and Inner Shareable (executable permission is allowed because the lowest 128 MiB uses executable blocks).

All table reads stay inside the protected 64 MiB window. Any out-of-window table pointer, unsupported descriptor type, or invalid attribute aborts admission before writing tested memory and returns a checksummed refusal record without acquiring external resources. Before dereferencing a table page, the reader verifies its identity translation and memory attributes using the AArch64 `AT` instruction (reusing the check across consecutive entries on the same page), while keeping the three architectural write-translation probes. Each relevant level-1 and level-2 descriptor is read once, skipping verified blocks with zero cache maintenance, allocation, copying, or MMIO.

Cache-geometry admission queries `CCSIDR_EL1` only for data or unified cache levels declared present in `CLIDR_EL1` because selecting an absent level returns an architecturally unspecified value.

## Host-modeled figures and checks

Host and Unicorn instruction-emulation metrics are recorded in [`docs/evidence/memtest-map-admission.jsonl`](../evidence/memtest-map-admission.jsonl) (record `memtest-map-admission-host`).

| Metric | Value |
| --- | --- |
| Production map table reads | 12 level-1 and 480 level-2 reads |
| Table-page read translations | 3 (root, child, root) |
| Cache-geometry reads (3-level model) | 3 (2,392,064 bytes total cache) |
| Leaf corruptions rejected by [`checks/memtest-map-admission.py`](../../checks/memtest-map-admission.py) | 7,856 (16 bits across 491 leaves including blocks above 4 GiB, `nG` permitted) |
| Native fault cases refused before first write | 8 (output alias, EL0 access, read-only, missing Access Flag, Device memory, unprotected child table, disabled walks, CPU alias of a table page) |
| Reduced-map fixture | 2 table-page read translations, 3 write translations |

Host checks corrupt every tested descriptor independently and confirm atomic refusal before any write, alongside planner, ELF-layout, remote-writer, and round-trip checks. Physical permission-fault handling, temperature-range sweeps, and DMA visibility remain open on hardware.
