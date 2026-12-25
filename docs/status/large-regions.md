# Large application regions

**Status** — Runtime allocation, heap growth and device-specific buffer admission are implemented. The OS application runs at Exception Level 1 (EL1) in the kernel's identity translation tables. Separate Exception Level 0 (EL0) address spaces and Address Space Identifier (ASID) switching were exercised in earlier images. [Application region design](../designs/large-app-regions.md) · [Application memory layout](../designs/application-memory-layout.md)

## Application allocation

`ss_memory_acquire` zeroes a contiguous extent from the unified memory ledger on the calling task. Sizes round up to 4 KiB pages, or to 2 MiB blocks when a GPU access flag is requested. The ledger manages decoded ranges from `0x48000000` to `0x33fe00000` (inside 12 GiB of installed DRAM), less reservations for the application image, any bench volume and the decode probe's top 2 MiB block. The ledger allocates its own metadata pages from free memory at runtime. [OS memory API](../../apps/os/memory.c) · [OS ledger](../../apps/os/large.c) · [Allocator](../../kernel/umem/umem.c)

Applications load inputs from the volume with `ss_file_read` and return extents with `ss_memory_release`. A GPU queue holds its lease in the ledger until context teardown. Write-back GPU output is mapped read-only to the CPU so an evicted CPU cache line cannot overwrite GPU output. Ordinary application extents keep the kernel's read-write identity mapping. Device-held application buffers are released by their owning device class. [Application guide](../application-guide.md#inputs-and-outputs-are-files-on-the-volume)

<a id="unified-memory-what-the-board-runs-showed"></a>

## Qualification

| Capability | Evidence | Scope |
| --- | --- | --- |
| Runtime allocation and release | Board, port 3-3 | Four CPU-only acquisitions of 256 MiB and 1 GiB on Cortex-A55 and Cortex-A76 cores zeroed memory at 5.36–5.38 GB/s after clock readiness. The Cortex-A76 core released 1 GiB in 33.5 µs (`1796770395348150736-41848b50`). [Application records](../evidence/application.jsonl) |
| Application GPU lease | Board, port 3-3 | A queue job used runtime-allocated input and output buffers, produced the expected result and returned (`1796770423023818110-f825f920`). [Application records](../evidence/application.jsonl) |
| Ledger-backed owners and shared heap | Board, port 3-1 | Guarded stacks and the ledger backed GPU lifecycle tests, SSH, MicroPython and SysInfo, and the GPU virtual-memory (VM) allocation returned to the ledger. A Neural Processing Unit (NPU) encoder workload completed 768 exact jobs at 6, 10 and 12 GiB placements, reading back lists below 4 GiB for the USB boot ROM (FEL). [Memory layout records](../evidence/application-memory-layout.jsonl) · [Region records](../evidence/large-regions.jsonl) |
| Runtime allocator failure and reuse | Host and emulator | QEMU checks cover acquire, release, heap growth and admitted blocks in both DRAM slots. [OS boot checks](../../checks/qemu-os-boot.py) |
| File load and large-region bandwidth | Board, earlier OS image on port 3-1 | A 512 MiB FAT32 file loaded in 24.386 s with a matching digest. A separate 6 GiB run measured 12.66 GB/s read, 12.16 GB/s write and 5.84 GB/s copy, checking 805,306,368 words with zero mismatches. [Memory and DMA records](../evidence/memory-dma.jsonl) |
| EL0 isolation and address-space switching | Board, earlier images on port 3-1 | A 1 GiB probe exercised three EL0 spaces, and 6 GiB tests observed the expected access faults. A separate OS image measured 4.36 µs per round trip with a `TTBR0_EL1` write and 4.40 µs within one space. [Memory and DMA records](../evidence/memory-dma.jsonl) |

## Open work

1. Run the current `large-region-test` image on a board with a known input and verify its fold and clean return. Exercise SD0 file-read refusals on the current storage path.
2. Qualify GPU, G2D, deinterlacer, encoder and display buffer holds on hardware by testing release refusal while active and release after teardown. A failed shutdown must retain access protection.
3. Qualify permission and cache-attribute changes under concurrent cross-core use. Reintroducing separate EL0 spaces would also require qualifying the task-switch hook, table teardown and ASID reuse.

## Evidence

Inspect formatted tables from the evidence logs with `tools/evidence.py table SUBSYSTEM`.

[Memory and DMA](../evidence/memory-dma.jsonl) ·
[Storage](../evidence/storage.jsonl) ·
[Large regions](../evidence/large-regions.jsonl)
