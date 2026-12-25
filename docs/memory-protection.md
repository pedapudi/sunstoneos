# EL1 memory map and protection

**Status** — Implemented and verified by `checks/kernel-xn.py` and `checks/device-memory-capacity.py` with the DRAM decode check both passing and failing. The application image area is board-qualified for card boots and ledger-backed allocations ([application memory layout](designs/application-memory-layout.md#application-image-area)).

The cached table builder ([platform/a733-smp-cached/memory.c](../platform/a733-smp-cached/memory.c)) installs AArch64 stage-1 translation tables at Exception Level 1 (EL1) for the integrated OS image and cached diagnostic images.

## Trust domain and active protections

In the OS image, both OS services and application tasks run at EL1 in one shared translation table (`board_application_task_privileged` in `apps/os/start.c`), keeping `TTBR0_EL1` unchanged across task switches. Application code can call FreeRTOS directly and shares the kernel's trust domain. The [application tag](../include/os_space.h) identifies application tasks for core placement and shutdown ([service placement](designs/service-placement.md)).

Even within one trust domain, the page tables enforce three hardware protections.

- **Write XOR Execute.** Text is read-only and executable, read-only data is read-only and execute-never, and all writable data, BSS, stacks, heaps and ledger extents are execute-never at both EL1 and Exception Level 0 (EL0). `checks/kernel-xn.py` walks every built OS image's tables under Unicorn and verifies that no physical page is both writable and executable.
- **Guarded stacks.** Every OS-allocated task stack (`os_guarded_task_stack`, `os_large_application_stacks` in `apps/os/large.c`) and each per-core EL1 exception stack (`a733_cached_table_alias_l3`) sits directly above an unmapped 4 KiB guard page so stack overflows fault cleanly.
- **Read-only CPU view of write-back GPU output.** Write-back memory written by the GPU is mapped read-only to the CPU (`umem_policy_protect` in `kernel/umem/umem_policy.c`) so an evicted dirty CPU cache line cannot overwrite GPU output. Permission-only updates skip break-before-make (Arm ARM D8.16.1) and broadcast `TLBI VAAE1IS` per 2 MiB block. GPU completion uses `DC CIVAC` (which requires only read permission, whereas `DC IVAC` requires write permission). Non-cacheable buffers hold no CPU cache lines and remain writable by both CPU and GPU.

## Complete EL1 memory map

In the table below, **WB** means Normal write-back write-allocate inner-shareable (Memory Attribute Indirection Register, `MAIR` index 1, `0xff`), **NC** means Normal non-cacheable (`MAIR` index 2, `0x44`), and **XN** means unprivileged and privileged execute-never (`UXN` and `PXN` set). When the DRAM decode check passes, EL1 maps 910 MiB below `0x8000_0000` (114 MiB invalid) plus eleven 1 GiB upper slots (12,174 MiB total).

| Physical range | Use | EL1 descriptor | EL0 access |
| --- | --- | --- | --- |
| `0x0`–`0x4000_0000` | Memory-mapped I/O (MMIO) | 1 GiB block, Device-nGnRnE, XN | none |
| `0x4000_0000`–`0x4100_0000` | `boot0` and launcher | 2 MiB blocks, WB, XN | read-write |
| `0x4100_0000`–`T` | OS text (`T = 0x4120_0000`, or first 2 MiB boundary after linked text) | 2 MiB blocks, WB, read-only | read-only, executable |
| `T`–`T + 0x20_0000` | OS read-only data and boot record (`.os_boot`) | One 2 MiB block, WB, read-only, XN | read-only |
| `T + 0x20_0000`–`0x4200_0000` | Data, BSS, stacks, linked heap and optional local pools | 2 MiB blocks, WB, XN (NC at `0x41c0_0000`–`0x41e0_0000` if linked) | read-write |
| `0x4200_0000`–`0x4220_0000` | Secure monitor and boot translation tables | Invalid | none |
| `0x4220_0000`–`0x4800_0000` | Boot assets and legacy fixed reservations | 2 MiB blocks, WB, XN | read-write |
| `0x4800_0000`–`0x7900_0000` | Ledger-managed DRAM (when decode check passes) | 392 × 2 MiB blocks, WB, XN (`A733_EL1_DRAM_BLOCK`) | none |
| `0x7900_0000`–`0x8000_0000` | Unowned gap (except OS mutable table and EL1 stack alias at `0x79e0_0000`) | Invalid (L3 WB alias at `0x79e0_0000` in OS images) | none |
| Application span from `0x8000_0000` | Linked application text, read-only data, data and BSS | 2 MiB blocks, WB (permissions below) | permissions below |
| Remaining upper DRAM to `0x3_4000_0000` | Ledger-managed DRAM (top 2 MiB reserved for decode probe) | 1 GiB blocks split into 2 MiB blocks by the ledger, WB, XN | none |

Virtual aliases above physical DRAM map guarded stacks and the FreeRTOS shared heap (`apps/os/large.c`, [application memory layout](designs/application-memory-layout.md)). Standalone images that link optional local pools place the write-back pool below `0x41f0_0000` (or `0x41c0_0000` if the 2 MiB uncached block at `0x41c0_0000`–`0x41e0_0000` is linked) and verify them at boot with one translation per 2 MiB block ([device memory pools](device-memory-capacity.md)).

## Read-only data block in OS images

The OS link patch ([apps/os/link.patch](../apps/os/link.patch)) places `.text` in whole 2 MiB blocks starting at `0x4100_0000`, followed by one dedicated 2 MiB read-only execute-never block (`__os_rodata_block`, access-permission bits `AP[2:1] = 0b11`, `UXN`, `PXN`) holding `.rodata`, exception tables, build identity and the boot record (`.os_boot`), followed by writable RAM (`__os_ram_block`). Keeping text, read-only data and RAM on 2 MiB boundaries preserves 63 valid level-2 block entries and zero level-3 tables across the lowest 128 MiB of DRAM. Exception Level 3 (EL3) writes `.os_boot` with translation off. `tools/check-a733-smp.py` requires the read-only block to start at or below `0x41a0_0000` so the build identity stays below `0x41bf_ffe0`.

## Application image blocks

Linked application objects live in `libsunstone-app.a` starting at `0x8000_0000` (below 4 GiB for FEL and card stage-2 loaders) and end on a 2 MiB boundary. Text and read-only data use the `APP` region while writable data and BSS use `APP_RAM` so an empty `.app_data` does not pad the read-only segment.

| Linked span | Access |
| --- | --- |
| Text (`.app_text`) | Read-only and executable |
| Read-only data (`.app_rodata`, `.app_task_init_array`) | Read-only and execute-never |
| Data and BSS (`.app_data`, `.app_bss`) | Read-write and execute-never |

`area_tables()` in `memory.c` splits the occupied 1 GiB level-1 slots (up to two slots in `a733_cached_el1_area_l2`) into 2 MiB blocks with these permissions, includes those tables in the per-core table checksum, and lets the ledger reserve the application span for the kernel before admitting allocations.

## DRAM decode gate and optional GPU output view

Because write-back blocks can receive speculative reads as soon as they are mapped, `a733_cached_memory_prepare()` calls `a733_dram_decode_check(dram_map, 2, dram_probe_scratch, 1)` on core 0 at EL3 before writing entries for `0x4800_0000`–`0x7900_0000` and `0x8000_0000`–`0x3_3fe0_0000` ([12 GiB EL1 map](designs/memory-map-12g.md)). The OS links the two-word address probe in `drivers/dram/a733_dram_decode_probe.c`. If the check returns `0`, upper entries remain invalid (stopping boot if an application span requires them, while diagnostic images using the weak default retain the lower map).

When compiled with `A733_GPU_OUTPUT_EL0_READ_ONLY`, the table builder also marks level-2 entries 54 and 55 (`0x46c0_0000`–`0x4700_0000`) read-only and execute-never at both EL0 and EL1 (since AArch64 stage-1 permissions cannot combine EL1 write with EL0 read-only). `aarch64_device_translate_el0()` in `arch/aarch64/device_memory.c` checks EL0 permissions with address-translation instructions (`AT S1E0R` and `AT S1E0W`).

## Checks and limitations

- **`checks/kernel-xn.py`** emulates each OS image's `a733_cached_memory_prepare()` under Unicorn, walks all EL1 tables and verifies six mutations (writable text, execute-never text, executable `.rodata` at EL1 and EL0, `.os_boot` in text, and 4 KiB page splitting of `.rodata`).
- **`checks/device-memory-capacity.py`** compares all 1,024 EL1 level-1 and level-2 descriptors against the expected map with the decode check passing and failing, verifies block descriptors for pool regions and rejects unexpected writes to cached tables outside `memory.c`.
- **What the map does not isolate.** Application code runs at EL1 with full kernel privileges, kernel data retains EL0 write permission (unused since no OS task runs at EL0), admitted NPU models remain writable and `SCTLR_EL1.WXN` is unset (enforced statically by `checks/kernel-xn.py`).
