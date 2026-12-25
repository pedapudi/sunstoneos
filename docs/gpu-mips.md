# GPU firmware memory and boot configuration

The native MIPS preparation module (`drivers/gpu/pvr_mips.c`, `include/pvr_mips.h`) stages the pinned PowerVR firmware binary into caller-supplied buffers, builds the firmware processor's 16 KiB page table, writes the 64-byte boot-data block, and emits the ordered MIPS wrapper register plan. It is **implemented and board-demonstrated** as part of every OS GPU boot ([GPU status](status/gpu.md)).

Readers should be familiar with page tables and device drivers. Inside the A733 PowerVR BXM-4-64 GPU, an embedded MIPS processor executes the [pinned firmware](gpu.md) and schedules hardware data masters. Its 32-bit MIPS virtual address space is separate from [GPU workload virtual memory](gpu-vm.md), which translates addresses for shaders, vertex/fragment data, and compute buffers.

## Preparation validates ownership before changing memory

`pvr_mips_prepare()` accepts the raw firmware image, three `struct pvr_mips_buffer` descriptors (ordered as code, data, and the four-page MIPS page table), an optional array of up to 64 `struct pvr_mips_object` descriptors for shared queues and firmware structures, and a `struct pvr_mips_boot` output plan. Each buffer supplies a CPU virtual address together with an explicit array of 4 KiB physical page addresses, allowing contiguous CPU mappings over discontiguous physical pages without requiring an allocator or filesystem.

Before modifying any output byte, `drivers/gpu/pvr_mips.c` revalidates the firmware container, decodes its feature-parameter stream, requires a 36-bit physical bus, checks the hardware erratum BRN 63553 flag (which requires remapping physical address zero through the MIPS wrapper), and verifies the architectural addresses and sizes of the boot, exception, and stack sections. It also checks exact buffer sizes, CPU-buffer disjointness, virtual-address non-overlap, physical-page uniqueness, alignment, and address width, excluding page zero and the wrapper-intercepted physical range `0x1fc00000..0x1fc03fff`. Invalid input returns `0` with all output buffers untouched. Callers must keep inputs stable and outputs exclusively owned until return.

Because this offline builder inspects only pointers and page lists, the platform (`platform/a733/gpu_reserved.c`, `platform/a733/gpu_memory.c`) must separately verify RAM ownership, physical-to-CPU correspondence, reserved heap bounds, and absence of hidden aliases.

## The page table covers complete firmware allocations

The firmware MIPS heap spans 16 MiB starting at `0xc0000000`. Its 4,096 little-endian 32-bit entries map 4 KiB pages across four page-table pages (`PVR_MIPS_TABLE_BYTES = 16384`). Unmapped entries stay zero.

- The complete `100 KiB` code allocation maps starting at `0xc0000000`.
- The complete `20 KiB` data allocation maps starting at the firmware layout's private-data address (`0xc0032000`), covering pages that also carry boot or stack aliases so the full reference address space is present.
- Code and data use uncached mappings (`PVR_MIPS_UNCACHED = 2`). Up to 64 additional firmware objects (`PVR_MIPS_MAX_OBJECTS`) may request uncached or write-through (`PVR_MIPS_WRITE_THROUGH = 1`) mappings.

All MIPS page-table entries grant read, write, and execute permissions matching the reference firmware object policy. Per-context GPU workload page tables isolate applications, while the MIPS table grants firmware access to its own objects. Live edits to the MIPS page table after boot are handled separately by the firmware object heap (`drivers/gpu/pvr_fw_heap.c`), which cleans modified table cache lines and runs a full GPU memory management unit (MMU) flush before use.

## Boot data and wrapper writes use the same physical allocations

Preparation stages the ELF `PT_LOAD` segments into the code and data buffers, populates all 4,096 page-table entries, and writes the 64-byte `RGXMIPSFW_BOOT_DATA` structure into the boot-data page. That structure records the stack physical page, GPU register base, four page-table physical page addresses, page size, page count, and zeroed reserved words while leaving all other staged bytes untouched.

The returned `struct pvr_mips_boot` holds 11 ordered register writes (`PVR_MIPS_WRITES`) with their access widths, configuring microMIPS boot mode, the register window, the three boot/exception remaps (`0xBFC00000`, `0xBFC01000`, `0x9FC02000`), the BRN 63553 address-zero remap, idle control, and debug control. `pvr_mips_prepare()` performs no memory-mapped I/O (MMIO). In the OS, [gpu-reserved.md](gpu-reserved.md), [gpu-fw-state.md](gpu-fw-state.md), [gpu-start.md](gpu-start.md), and [gpu-service.md](gpu-service.md) publish these buffers and execute the 11 writes during GPU startup.

## Footprint and retained host evidence

The standalone MIPS preparation host test suite (covering discontiguous physical pages above 4 GiB, the highest 36-bit page, both cache policies, unaligned CPU buffers, 61 atomic refusal cases, and byte-for-byte comparison of staged ELF data, 16 KiB page tables, and all 11 wrapper writes against the pinned driver) was retired from the active suite, and its recorded outputs remain in [gpu-mips.jsonl](evidence/gpu-mips.jsonl). The live OS image executes `pvr_mips_prepare()` on every GPU `OPEN` across host emulator models (`gpu-service-model`, `gpu-memory-model`) and physical board runs ([GPU status](status/gpu.md)).

In the standalone Clang 21 AArch64 build (`-mstrict-align -ffreestanding`), `pvr_mips.c` compiled to `4,607` bytes of text and read-only data, zero writable static data, and a `1,488`-byte stack frame before nested firmware-staging calls.
