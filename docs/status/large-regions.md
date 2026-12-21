# Large application regions

**Status** — Runtime allocation, heap growth and device-specific buffer
admission are implemented. The OS application runs at EL1 using the kernel's
identity mappings. Separate EL0 address spaces and ASID switching were
exercised in earlier images. [Application region design](../designs/large-app-regions.md)

## Application allocation

`ss_memory_acquire` zeroes an extent from the memory ledger on the calling
task. The allocation rounds to 4 KiB pages, or to 2 MiB blocks for GPU
access. The ledger takes its ranges from the boot map, starting at
`0x48000000` and ending below `0x340000000`. The map contains 12 GiB of
installed DRAM. The usable extent size depends on the boot decode check and
the space left after reservations, including the application image, the bench
volume and the probe's top 2 MiB. The ledger grows its metadata at runtime.
[OS memory API](../../apps/os/memory.c) · [OS ledger](../../apps/os/large.c) ·
[Allocator](../../kernel/umem/umem.c)

Applications can load inputs from the volume with `ss_file_read` and return
an extent with `ss_memory_release`. A GPU queue holds its lease in the ledger
until context teardown. Write-back GPU output is read-only in the CPU
mapping so an evicted CPU line cannot overwrite device output. Ordinary
application extents retain the kernel's read-write identity mapping after
release. Device-owned application buffers are released by their class.
[Application guide](../application-guide.md#inputs-and-outputs-are-files-on-the-volume) ·
[OS memory API](../../apps/os/memory.c) · [OS ledger](../../apps/os/large.c)

<a id="unified-memory-what-the-board-runs-showed"></a>

## Qualification

| Capability | Evidence | Scope |
| --- | --- | --- |
| Runtime allocation and release | Board, port 3-3 | Four CPU-only acquisitions of 256 MiB and 1 GiB on A55 and A76 ran at 5.36–5.38 GB/s for zeroing after clock readiness. The A76 released 1 GiB in 33.5 µs (`1796770395348150736-41848b50`). [Application records](../evidence/application.jsonl) |
| Application GPU lease | Board, port 3-3 | A queue job used input and output allocated at runtime, produced the expected result and returned (`1796770423023818110-f825f920`). [Application records](../evidence/application.jsonl) |
| Ledger-backed owners and shared heap | Board, port 3-1 | Guarded stacks and the ledger backed GPU lifecycle tests, SSH, MicroPython and SysInfo. The VM allocation returned to the ledger. An NPU encoder workload also completed 768 exact jobs for placements at 6, 10 and 12 GiB, with list readback at 12 GiB using a list page below 4 GiB for FEL. [Memory layout records](../evidence/application-memory-layout.jsonl) · [Region records](../evidence/large-regions.jsonl) |
| Runtime allocator failure and reuse | Host and emulator | QEMU exercises acquire and release, heap growth and the distinction between admitted blocks in the first DRAM slot and the upper map. [OS boot checks](../../checks/qemu-os-boot.py) |
| File load and large-region bandwidth | Board, earlier OS image on port 3-1 | A 512 MiB FAT32 file loaded into a region in 24.386 s with a matching digest. A separate 6 GiB run measured 12.66 GB/s read, 12.16 GB/s write and 5.84 GB/s copy and checked 805,306,368 words with zero mismatches. [Memory and DMA records](../evidence/memory-dma.jsonl) |
| EL0 isolation and address-space switching | Board, earlier images on port 3-1 | The 1 GiB probe exercised three EL0 spaces. The 6 GiB tests observed the expected access faults. A separate OS image measured 4.36 µs per round trip with a TTBR0 write and 4.40 µs in one space. These results describe the EL0 design. [Memory and DMA records](../evidence/memory-dma.jsonl) |

## Open work

1. Run the current `large-region-test` image on a board with a known input
   and verify its fold and clean return. Exercise SD0 file-read refusals on
   the current storage path. The deterministic failure cases use emulation.
2. Verify that mapped application buffers remain owned until a device drains
   or retires. The GPU records a ledger lease. Media paths that construct
   IOMMU spans from application addresses need equivalent lifetime protection
   through completion and fault recovery.
3. Qualify permission and cache-attribute changes under representative
   cross-core use. Separate EL0 spaces would also require a qualified
   task-switch hook, table teardown and ASID reuse. Those mechanisms belong
   to the EL0 design and are outside the current EL1 runtime path.

## Evidence

[Memory and DMA](../evidence/memory-dma.jsonl) ·
[Storage](../evidence/storage.jsonl) ·
[Large regions](../evidence/large-regions.jsonl)

<!-- evidence-table:begin -->
6 records in `docs/evidence/large-regions.jsonl`; run `tools/evidence.py sync` to regenerate this table.

| Entry or record | Date | Port | Image | Outcome | Verdict | Measurements |
| --- | --- | --- | --- | --- | --- | --- |
| `large-regions-host-qemu` |  |  | `` | not-run | passed | task_switch_qemu_same_space 289.16 ticks, task_switch_qemu_ttbr0_write 289.34 ticks, hook_instructions_no_space 6 instructions, hook_instructions_space 20 instructions |
| `large-regions-table-read-defect` |  |  | `` | returned | failed |  |
| `1793752782443510918-71e48d74` | 2026-11-04 | 3-1 | `2b7e0a643f3e` | returned | passed | run_total 96.072 s, jobs 768, open_time 285.2 ms, published_pool_bytes 3.35544e+07 B, guard_differing_words 0, return_walk_core0 466 ms, return_walk_core6 372 ms |
| `1793752905870906415-8ee3b298` | 2026-11-04 | 3-1 | `2b7e0a643f3e` | returned | passed | run_total 96.108 s, jobs 768, open_time 284.2 ms, published_pool_bytes 3.35544e+07 B, guard_differing_words 0, return_walk_core0 462 ms, return_walk_core6 371 ms |
| `1793753010853111400-91014eb3` | 2026-11-04 | 3-1 | `2b7e0a643f3e` | returned | inconclusive | run_total 95.812 s, jobs 768, return_walk_core0 227 ms, return_walk_core6 185 ms |
| `1793758036160485351-c9fae9df` | 2026-11-04 | 3-1 | `5d157656719f` | returned | passed | run_total 103.864 s, jobs 768, open_time 285.3 ms, published_pool_bytes 3.35544e+07 B, sweep_core0 0.127 ms, sweep_a55_secondary 0.018 ms, sweep_a76 2.494 ms, range_walk_checks 1.5 ms |
<!-- evidence-table:end -->
